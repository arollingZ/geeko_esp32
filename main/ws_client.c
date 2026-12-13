/*
 * ws_client.c —— WebSocket 客户端实现
 *
 * 为什么不引 esp_websocket_client 组件：
 *   那个组件偏重（自带重连/事件系统/线程），而我们的协议极简、
 *   只需要单连接 + 一个收发任务。手写约 500 行，换来：
 *     - 无额外托管组件依赖
 *     - 完全掌控发送节奏（20ms 一帧，与服务端约定对齐）
 *     - 收包用 poll 超时，音频流和 UI 状态互不阻塞
 *
 * 分层：
 *   1. TCP 连接（tcp_connect_timeout）
 *   2. WebSocket 握手（HTTP Upgrade + Sec-WebSocket-Accept 校验）
 *   3. 帧收发（客户端必须 mask，服务端不 mask）
 *
 * 只支持 ws://（明文）。局域网内够用；上公网需要 wss://，
 * 那时得换成 mbedtls + 证书，工作量另算。
 */
#include "ws_client.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "feature_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

#if APP_ENABLE_WS
#include "audio_i2s.h"
#include "sha/sha_core.h"   /* esp_sha()：走硬件 SHA 引擎，比软件实现省 flash */
#include "lwip/sockets.h"
#include "mode.h"
#include "recorder.h"
#include "wifi_mgr.h"
#include "ws_protocol.h"
#endif

static const char *TAG = "ws";

#if !APP_ENABLE_WS

/* 功能屏蔽时保留桩实现，调用方无需改代码 */
esp_err_t ws_client_init(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t ws_client_upload_start(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t ws_client_upload_stop(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t ws_client_abort(void) { return ESP_ERR_NOT_SUPPORTED; }
ws_state_t  ws_client_state(void) { return WS_STATE_DISABLED; }
ws_dialog_t ws_client_dialog(void) { return WS_DIALOG_IDLE; }
const char *ws_client_last_asr(void) { return "--"; }
const char *ws_client_last_mt(void) { return "--"; }
const char *ws_client_last_error(void) { return NULL; }
void ws_client_clear_error(void) {}
const char *ws_client_url(void) { return ""; }

#else /* APP_ENABLE_WS */

/* ==================== 常量 ==================== */

#define WS_TASK_STACK        6144
#define WS_TASK_PRIO         6      /* 高于 UI(4)/按键(3)，低于 WiFi */
#define WS_CONNECT_TIMEOUT_S 8
#define WS_RECV_POLL_MS      50
#define WS_TX_BUF            2048

/* 单帧载荷上限：服务端 tts 帧是 960 字节，留足余量但不无限大 */
#define WS_MAX_FRAME_PAYLOAD 4096

/* 上传时每帧的载荷大小。
 *
 * 960 字节（20ms）是"实时流"的合适粒度，但我们是整段上传，用 960 会
 * 把 2 秒录音拆成 100 多个小帧，每个小帧加 8 字节头就是 100 多个独立
 * TCP 小包 —— 公网上小包泛滥会拖垮 Wi-Fi 的发送队列，表现为上传卡死
 * （实测：15.3s 后处理完，直到 23.6s 才开始发，然后连接被断）。
 *
 * 改成一个 WebSocket 帧塞满 24 个 20ms 块（5760 字节），
 * 帧数降到 1/24，帧头开销从 0.83% 降到 0.14%。
 * 服务端不校验帧长（只按累计字节算超长），所以任意大小都安全。
 */
#define WS_UPLOAD_CHUNK      (WS_FRAME_BYTES * 24)

/* 发送缓冲：录音按 20ms 一块攒满再发 */
#define WS_PCM_CHUNK         960

/* ==================== 状态 ==================== */

typedef enum { CMD_NONE = 0, CMD_UPLOAD_START, CMD_UPLOAD_STOP, CMD_ABORT } ws_cmd_t;

static QueueHandle_t s_q = NULL;
static TaskHandle_t  s_task = NULL;

static volatile ws_state_t  s_state = WS_STATE_DISABLED;
static volatile ws_dialog_t s_dialog = WS_DIALOG_IDLE;

static int  s_sock = -1;
static int  s_utt_id = 0;

/* 音频收发缓冲 */
static uint8_t s_rx[WS_MAX_FRAME_PAYLOAD];

/* 上传缓冲必须放 PSRAM：20 秒 = 480KB，内部 DRAM 只有 512KB 且要留给
 * WiFi 协议栈和 LCD 帧缓冲，直接声明成静态数组会让 .dram0.bss 溢出
 * （实测溢出 764KB）。这里用指针，在 ws_client_init 里 heap_caps_malloc。 */
static int16_t *s_pcm = NULL;
static size_t   s_pcm_capacity = 0;   /* 以样本计 */

/* 显示用的最近结果（ASCII 化后的短文本） */
#define WS_DISP_LEN  40
static char s_last_asr[WS_DISP_LEN + 1] = "--";
static char s_last_mt[WS_DISP_LEN + 1] = "--";
static char s_last_err[32] = "";

/* ==================== 音频播放 ==================== */

/*
 * 服务端下发的是**单声道** s16le，而本工程的 I2S 是立体声
 * （AUDIO_CHANNELS=2，ES8388 按双声道取数）。
 *
 * 直接 audio_write() 灌单声道数据会出大事：I2S 按"L,R,L,R"交错解释，
 * 实际每两个采样才凑成一个正确的帧时间，表现为**播放速度翻倍、音调翻倍**
 * —— 1000Hz 的提示音听起来就是又尖又急的"滴滴"声。
 *
 * 所以这里必须逐帧复制成左右声道，和 recorder.c 的本地回放保持一致。
 */
static void play_mono_pcm(const uint8_t *mono, size_t bytes)
{
    static int16_t stereo[WS_PCM_CHUNK];   /* 480 帧立体声，与 20ms 对齐 */

    const size_t samples = bytes / 2;            /* 单声道采样数 */
    const int16_t *src = (const int16_t *)mono;

    size_t done = 0;
    while (done < samples) {
        size_t frames = samples - done;
        const size_t cap = sizeof(stereo) / sizeof(stereo[0]) / 2;  /* 480 */
        if (frames > cap) {
            frames = cap;
        }
        for (size_t i = 0; i < frames; i++) {
            int16_t v = src[done + i];
            stereo[i * 2]     = v;
            stereo[i * 2 + 1] = v;
        }
        if (audio_write(stereo, frames * AUDIO_FRAME_BYTES) != ESP_OK) {
            /* 写 I2S 失败：这一帧的音频已经丢了。不 return ——
             * 直接退出会让这一整块剩下的音频也丢掉，听起来更糟。
             * 继续尝试后续帧，丢的那一帧听感上是一次极短的咔哒。 */
            ESP_LOGW(TAG, "i2s write failed while playing server audio");
        }
        done += frames;
    }
}

/* ==================== 小工具 ==================== */

/* 把 UTF-8 / 转义后的文本压成 ASCII 单行：非 ASCII 一律变成 '?'，
 * 去掉换行。屏幕字体只有 32~126，中文目前无法显示（点阵未做）。 */
static void ascii_fold(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c >= 0x20 && c < 0x7F) {
            dst[n++] = (char)c;
        } else if (c >= 0x80) {
            /* UTF-8 多字节序列：只占一个 '?' 后跳过后续字节 */
            dst[n++] = '?';
            while ((p[1] & 0xC0) == 0x80 && n + 1 < cap) {
                p++;
            }
        }
    }
    dst[n] = '\0';
    if (n == 0) {
        snprintf(dst, cap, "--");
    }
}

static int64_t now_us(void) { return esp_timer_get_time(); }

/* ==================== TCP / 握手 ==================== */

static int tcp_connect(void)
{
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(APP_WS_PORT);

    /* 直接写 IP 时省掉一次 DNS；万一用户填了域名也能兜住 */
    if (inet_pton(AF_INET, APP_WS_HOST, &addr.sin_addr) != 1) {
        struct addrinfo hints = {0};
        struct addrinfo *res = NULL;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(APP_WS_HOST, NULL, &hints, &res) != 0 || res == NULL) {
            ESP_LOGW(TAG, "cannot resolve %s", APP_WS_HOST);
            return -1;
        }
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        ESP_LOGW(TAG, "socket() failed: errno=%d", errno);
        return -1;
    }

    /* 发送超时给足 8 秒：大块上传时短暂阻塞是正常的。
     *
     * 接收超时**必须短**（50ms）。原因：
     *   主循环是 "取命令 -> 收包 -> 睡一下" 的单线程结构，收包用的
     *   ws_poll_frame() 内部是阻塞 recv()。如果这里设成 8 秒，
     *   一旦没有下行数据，recv() 就会卡满 8 秒，任务回不到循环顶部，
     *   队列里的 CMD_UPLOAD_STOP 取不出来 —— 表现就是"松手后要等 8 秒
     *   才开始上传"，实测日志里后处理 15.3s 结束、上传 23.6s 才开始，
     *   正好是 8.3 秒。
     *
     * 50ms 的代价是空转时每秒唤醒 20 次，对 ESP32 完全不构成负担。 */
    struct timeval tv_snd = {
        .tv_sec  = WS_CONNECT_TIMEOUT_S,
        .tv_usec = 0,
    };
    struct timeval tv_rcv = {
        .tv_sec  = 0,
        .tv_usec = WS_RECV_POLL_MS * 1000,
    };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv_rcv, sizeof(tv_rcv));

    /* 关掉 Nagle：音频是小块高频发送，攒包只会增加延迟 */
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "connect %s:%d failed: errno=%d", APP_WS_HOST,
                 APP_WS_PORT, errno);
        close(sock);
        return -1;
    }
    return sock;
}

/* 发全部字节（处理短写） */
static bool send_all(int sock, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        int n = send(sock, p, len, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                /* 发送缓冲满：让出 CPU 等 WiFi 回收窗口，不要直接判失败。
                 * 大块上传时这种情况会出现，重试即可。 */
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* 收满 len 字节。
 *
 * 与 send_all 对称：短读就继续读，超时（EAGAIN）也重试而不是立刻失败。
 * 原来这里收到 EAGAIN 就返回 false，导致 ws_poll_frame 返回 -1，
 * 主循环判定断线 —— 而实际上只是这个帧还没传完。
 *
 * 返回：1 收满 / 0 还在路上（调用方应先返回等下次再来）/ -1 连接确实断了
 */
static int recv_exact(int sock, void *data, size_t len, int timeout_ms)
{
    uint8_t *p = (uint8_t *)data;
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    while (len > 0) {
        int n = recv(sock, p, len, 0);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            continue;
        }
        if (n == 0) {
            return -1;              /* 对端关闭 */
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            /* 超时：帧还没收全。给一个较宽的容忍窗口，避免把
             * "数据慢"误判成"连接断"。 */
            if (esp_timer_get_time() > deadline) {
                return 0;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        return -1;                  /* 其他错误：真断了 */
    }
    return 1;
}

/* 收满 len 字节 */
static bool recv_all(int sock, void *data, size_t len)
{
    uint8_t *p = (uint8_t *)data;
    while (len > 0) {
        int n = recv(sock, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* 计算 Sec-WebSocket-Accept：base64(SHA1(key + GUID)) */
static bool compute_accept(const char *key, char *out, size_t cap)
{
    static const char *GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char   buf[128];
    int    n = snprintf(buf, sizeof(buf), "%s%s", key, GUID);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return false;
    }

    unsigned char sha[20];
    /* mbedTLS 4.x 已移除 mbedtls/sha1.h（并入 PSA），这里直接用 IDF 的
     * 硬件 SHA 引擎：SHA1 输出 20 字节，正好是 WebSocket 握手需要的。 */
    esp_sha(SHA1, (const unsigned char *)buf, (size_t)n, sha);

    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, cap, &olen, sha, sizeof(sha)) != 0) {
        return false;
    }
    if (olen >= cap) {
        return false;
    }
    out[olen] = '\0';
    return true;
}

static bool ws_handshake(int sock)
{
    /* 握手期间临时把接收超时放宽到 8 秒：服务端可能因冷启动/负载慢一拍，
     * 50ms 的超时会让握手误判失败。握手完成后（ws_set_recv_timeout_ms）
     * 再调回 50ms，恢复主循环的响应速度。 */
    struct timeval tv_slow = { .tv_sec = WS_CONNECT_TIMEOUT_S, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv_slow, sizeof(tv_slow));

    /* 16 字节随机数 -> base64 作为 Sec-WebSocket-Key */
    uint8_t rnd[16];
    for (int i = 0; i < 16; i++) {
        rnd[i] = (uint8_t)(esp_random() & 0xFF);
    }
    char key[32];
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)key, sizeof(key), &olen, rnd,
                              sizeof(rnd)) != 0) {
        return false;
    }
    key[olen] = '\0';

    char req[320];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "\r\n",
                     APP_WS_PATH, APP_WS_HOST, APP_WS_PORT, key);
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        return false;
    }
    if (!send_all(sock, req, (size_t)n)) {
        ESP_LOGW(TAG, "handshake send failed");
        return false;
    }

    /* 读响应头：逐字节读到 \r\n\r\n，避免多读把第一帧一起吞掉 */
    char   resp[512];
    size_t len = 0;
    while (len + 1 < sizeof(resp)) {
        char c;
        if (!recv_all(sock, &c, 1)) {
            ESP_LOGW(TAG, "handshake recv failed at byte %u", (unsigned)len);
            return false;
        }
        resp[len++] = c;
        if (len >= 4 && memcmp(resp + len - 4, "\r\n\r\n", 4) == 0) {
            break;
        }
    }
    resp[len] = '\0';

    if (strstr(resp, "101") == NULL) {
        /* 把响应首行打出来，最常见的是端口写错/服务没起/路径不对 */
        char line[96];
        size_t i = 0;
        while (resp[i] && resp[i] != '\r' && i + 1 < sizeof(line)) {
            line[i] = resp[i];
            i++;
        }
        line[i] = '\0';
        ESP_LOGW(TAG, "handshake rejected: %s", line);
        return false;
    }

    /* 校验 Sec-WebSocket-Accept（弱实现可跳过，但校验能尽早发现别家服务端） */
    char expect[40];
    if (!compute_accept(key, expect, sizeof(expect))) {
        return false;
    }
    char *hdr = strstr(resp, "Sec-WebSocket-Accept:");
    if (hdr == NULL) {
        hdr = strstr(resp, "sec-websocket-accept:");
    }
    if (hdr != NULL && strstr(hdr, expect) == NULL) {
        ESP_LOGW(TAG, "accept mismatch, server is not our gateway?");
        return false;
    }

    ESP_LOGI(TAG, "handshake ok with %s:%d%s", APP_WS_HOST, APP_WS_PORT,
             APP_WS_PATH);
    return true;
}

/* ==================== 帧收发 ==================== */

/* 发送一帧。opcode: 0x1 文本 / 0x2 二进制。客户端必须加 mask。 */
static bool ws_send_frame(int sock, uint8_t opcode, const void *data, size_t len)
{
    uint8_t hdr[8];
    size_t  hlen = 0;

    hdr[hlen++] = (uint8_t)(0x80 | opcode);   /* FIN=1 */

    if (len < 126) {
        hdr[hlen++] = (uint8_t)(0x80 | len);
    } else if (len < 65536) {
        hdr[hlen++] = 0x80 | 126;
        hdr[hlen++] = (uint8_t)(len >> 8);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        return false;   /* 我们的帧最大 WS_UPLOAD_CHUNK，不该走到这里 */
    }

    uint8_t mask[4];
    for (int i = 0; i < 4; i++) {
        mask[i] = (uint8_t)(esp_random() & 0xFF);
    }
    memcpy(&hdr[hlen], mask, 4);
    hlen += 4;

    if (!send_all(sock, hdr, hlen)) {
        return false;
    }

    /* 加掩码后发送。分小块拷贝，避免为一次大帧再申请整块临时内存；
     * 这里拷得再多次也不慢，开销主要是 send() 的次数，而 send() 每块只调一次。 */
    const uint8_t *src = (const uint8_t *)data;
    uint8_t buf[WS_PCM_CHUNK];
    size_t  off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        for (size_t i = 0; i < chunk; i++) {
            buf[i] = (uint8_t)(src[off + i] ^ mask[(off + i) & 3]);
        }
        if (!send_all(sock, buf, chunk)) {
            return false;
        }
        off += chunk;
    }
    return true;
}

static bool ws_send_text(int sock, const char *json, size_t len)
{
    return ws_send_frame(sock, 0x1, json, len);
}

/* 处理一条服务端事件，需要播放音频时返回 true */
static void handle_event(const ws_event_t *evt)
{
    switch (evt->type) {
    case WS_EVT_HELLO_OK:
        ESP_LOGI(TAG, "server ready (session established)");
        s_state = WS_STATE_READY;
        break;

    case WS_EVT_ASR:
        /* 先到的那条，立刻上屏——这是"松手后 1 秒看到反馈"的关键 */
        ascii_fold(s_last_asr, sizeof(s_last_asr), evt->text);
        ESP_LOGI(TAG, "asr[%d]: %s", evt->id, s_last_asr);
        break;

    case WS_EVT_MT:
        ascii_fold(s_last_mt, sizeof(s_last_mt), evt->text);
        ESP_LOGI(TAG, "mt[%d]: %s", evt->id, s_last_mt);
        break;

    case WS_EVT_TTS_BEGIN:
        ESP_LOGI(TAG, "tts begin (id=%d, bytes=%d)", evt->id, evt->bytes);
        /* 放音前打开功放，播完在 tts_end 时关掉，避免录音时收进喇叭声 */
        audio_init();
        audio_spk_enable(true);
        break;

    case WS_EVT_TTS_END:
        ESP_LOGI(TAG, "tts end (id=%d, bytes=%d)", evt->id, evt->bytes);
        audio_spk_enable(false);
        s_dialog = WS_DIALOG_IDLE;
        break;

    case WS_EVT_ERR:
        snprintf(s_last_err, sizeof(s_last_err), "%s", ws_error_hint(evt->code));
        ESP_LOGW(TAG, "server error[%d]: %s (%s)", evt->id,
                 ws_error_hint(evt->code), evt->msg);
        /* 翻译/合成失败时服务端已经给过文本，不算致命；
         * 其余错误这一轮就结束了 */
        if (evt->code != WS_ERR_MT_FAIL && evt->code != WS_ERR_TTS_FAIL) {
            audio_spk_enable(false);
            s_dialog = WS_DIALOG_IDLE;
        }
        break;

    case WS_EVT_PONG:
        break;

    default:
        break;
    }
}

/* 读一帧。返回 1=读到并处理完，0=没数据，-1=连接断开 */
static int ws_poll_frame(int sock)
{
    uint8_t hdr[2];
    int n = recv(sock, hdr, 2, 0);
    if (n == 0) {
        ESP_LOGW(TAG, "peer closed connection");
        return -1;
    }
    if (n < 0) {
        /* 超时也会走到这里；用 errno 区分，EAGAIN/EWOULDBLOCK 是正常的 */
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        ESP_LOGW(TAG, "recv failed: errno=%d", errno);
        return -1;
    }
    if (n < 2) {
        /* 帧头分片到达：补齐剩余字节。这里给 200ms 容忍，
         * 公网抖动时不至于把一个正常帧判成断线。 */
        int rc = recv_exact(sock, hdr + n, (size_t)(2 - n), 200);
        if (rc < 0) {
            return -1;
        }
        if (rc == 0) {
            ESP_LOGW(TAG, "frame header incomplete, treating as dropped");
            return -1;      /* 半截帧头无法恢复，只能重连 */
        }
    }

    const uint8_t opcode = hdr[0] & 0x0F;
    const bool    masked = (hdr[1] & 0x80) != 0;
    uint32_t      len = hdr[1] & 0x7F;

    if (len == 126) {
        uint8_t ext[2];
        int rc = recv_exact(sock, ext, 2, 200);
        if (rc <= 0) {
            return -1;
        }
        len = ((uint32_t)ext[0] << 8) | ext[1];
    } else if (len == 127) {
        /* 我们永远收不到 64KB 以上的帧，直接断开保护内存 */
        ESP_LOGW(TAG, "frame too large for device, dropping connection");
        return -1;
    }

    if (len > WS_MAX_FRAME_PAYLOAD) {
        ESP_LOGW(TAG, "frame %u exceeds buffer, dropping connection",
                 (unsigned)len);
        return -1;
    }

    uint8_t mask[4] = {0};
    if (masked) {
        /* 服务端按协议不应加 mask，但兜住这种情况免得读到脏数据 */
        if (recv_exact(sock, mask, 4, 200) != 1) {
            return -1;
        }
    }

    if (len > 0) {
        /* 帧体给 500ms 容忍：TTS 音频帧 960 字节，公网上偶尔慢一点，
         * 不该因为一个帧没传完就把整条连接判死。 */
        int rc = recv_exact(sock, s_rx, len, 500);
        if (rc < 0) {
            return -1;
        }
        if (rc == 0) {
            ESP_LOGW(TAG, "frame body timed out (%u bytes), dropping", (unsigned)len);
            return -1;      /* 半截帧无法恢复，只能重连 */
        }
        if (masked) {
            for (uint32_t i = 0; i < len; i++) {
                s_rx[i] ^= mask[i & 3];
            }
        }
    }

    switch (opcode) {
    case 0x1: {   /* 文本：协议事件 */
        if (len == 0) {
            break;
        }
        /* 服务端保证是合法 UTF-8 JSON，这里补 '\0' 后解析 */
        if (len < WS_MAX_FRAME_PAYLOAD) {
            s_rx[len] = '\0';
        }
        ws_event_t evt;
        if (ws_parse_event((const char *)s_rx, len, &evt) == ESP_OK) {
            handle_event(&evt);
        }
        break;
    }
    case 0x2:   /* 二进制：PCM 音频（单声道），要转成立体声才能喂 I2S */
        if (len > 0) {
            play_mono_pcm(s_rx, len);
        }
        break;
    case 0x8:   /* close */
        ESP_LOGI(TAG, "server sent close frame");
        return -1;
    case 0x9:   /* ping -> 回 pong */
        ws_send_frame(sock, 0xA, s_rx, len);
        break;
    case 0xA:   /* pong */
        break;
    default:
        break;
    }
    return 1;
}

/* ==================== 会话流程 ==================== */

/* 一轮对话：发 utt_start -> 发音频 -> utt_end -> 等结果 */
static bool run_utterance(int sock, const int16_t *pcm, size_t samples)
{
    char   buf[256];
    /* 把当前模式一起发上去：服务端据此决定做翻译还是聊天。
     * 这是设备端唯一需要为"新模式"做的事——其余全在服务端。 */
    const ws_mode_t mode = mode_get();
    size_t n = ws_build_utt_start(buf, sizeof(buf), s_utt_id, APP_WS_LANG_FROM,
                                  APP_WS_LANG_TO, APP_WS_VOICE,
                                  ws_mode_name(mode));
    if (n == 0 || !ws_send_text(sock, buf, n)) {
        return false;
    }

    const size_t total_bytes = samples * 2;
    const double seconds = (double)samples / WS_AUDIO_RATE;
    ESP_LOGI(TAG, "utt %d mode=%s upload %u bytes (%.2f s)", s_utt_id,
             ws_mode_name(mode), (unsigned)total_bytes, seconds);

    /* 全速上传，不再按 20ms 一帧限速。
     *
     * 原来的写法是 next_us += WS_FRAME_MS，强制用"实时播放"的节奏发送，
     * 说 8 秒就要传 8 秒。但录音已经结束、整段数据都在缓冲里，
     * 完全没有实时的必要 —— 这是之前"松手后要等 10 秒才听见"的主因。
     *
     * 带宽上有没有风险：24000Hz × 2 字节 = 48 KB/s ≈ 384 kbps，
     * 而 Wi-Fi 实际吞吐通常 2~10 Mbps，余量 5~25 倍。整段灌完通常 < 300ms。
     *
     * 唯一要留意的不是总字节数，而是**服务端的接收缓冲**：
     * 灌太快时数据会堆在 TCP 缓冲里，服务端逐帧读走，不会丢；
     * 我们设了 TCP_NODELAY，小包也不会被 Nagle 攒起来。
     *
     * 顺带保留"边发边收"：服务端可能提前回 too_long / abort，
     * 收到就立刻停，不把剩余数据白灌一遍。 */
    const int64_t t_start = now_us();
    size_t off = 0;
    while (off < total_bytes) {
        /* 先看有没有服务端提前发来的消息（too_long 之类），有就中止。
         * 放在循环里而不是每帧之间，是因为现在帧数很少，多查几次成本很低。 */
        int r = ws_poll_frame(sock);
        if (r < 0) {
            return false;
        }

        size_t chunk = total_bytes - off;
        if (chunk > WS_UPLOAD_CHUNK) {
            chunk = WS_UPLOAD_CHUNK;
        }
        if (!ws_send_frame(sock, 0x2, (const uint8_t *)pcm + off, chunk)) {
            ESP_LOGW(TAG, "upload aborted at %u/%u", (unsigned)off,
                     (unsigned)total_bytes);
            return false;
        }
        off += chunk;

        /* 每发完一大块让出一次 CPU 给 WiFi 任务。
         * 纯自旋会把 WiFi 驱动的发送任务饿着，TCP 窗口迟迟得不到回收，
         * 这正是"发送卡住"的另一半原因。1 tick（10ms）对总耗时影响可忽略。 */
        vTaskDelay(1);
    }

    const int64_t took_ms = (now_us() - t_start) / 1000;
    ESP_LOGI(TAG, "upload done in %lld ms (%.1f KB/s, %.1fx realtime)",
             took_ms, took_ms > 0 ? (total_bytes / 1024.0 * 1000.0 / took_ms) : 0.0,
             took_ms > 0 ? (seconds * 1000.0 / took_ms) : 0.0);

    n = ws_build_utt_end(buf, sizeof(buf), s_utt_id);
    if (n == 0 || !ws_send_text(sock, buf, n)) {
        return false;
    }

    s_dialog = WS_DIALOG_WAITING;
    s_utt_id = (s_utt_id + 1) & 0xFFFF;
    return true;
}

/* 等结果：一直收包直到 tts_end / err / 超时
 *
 * 2026-12-13 修：原来的超时是"整轮固定 15 秒"，从开始等结果算起。
 * 聊天模式的回复本来就长（可能十几秒音频），15 秒必然到点，
 * 一到点就 audio_spk_enable(false) 把功放关掉 ——
 * 表现就是"AI 说到一半突然停了"。
 *
 * 改成 **idle 超时**：只要还在持续收到数据就不算超时，
 * 只有连续 APP_WS_RESULT_TIMEOUT_MS 毫秒一个字节都没收到，
 * 才判定服务端失联。
 *
 * 为什么这样更合理：
 *   真正要防的是"服务端卡死/断线"，那种情况一定表现为**长期无数据**；
 *   而"回复很长"表现为**持续有数据但总时长久**，这不该被误杀。
 *   idle 超时同时覆盖了两种情况，且不再与回复长度挂钩。 */
static bool wait_result(int sock)
{
    int64_t last_rx_us = now_us();

    while (s_dialog == WS_DIALOG_WAITING) {
        int r = ws_poll_frame(sock);
        if (r < 0) {
            return false;
        }
        if (r == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            /* 收到任何帧（asr/mt/tts_begin/音频/tts_end 都算）就续期 */
            last_rx_us = now_us();
        }

        const int64_t idle_ms = (now_us() - last_rx_us) / 1000;
        if (idle_ms > APP_WS_RESULT_TIMEOUT_MS) {
            ESP_LOGW(TAG, "no data for %lld ms, giving up (idle timeout)",
                     idle_ms);
            snprintf(s_last_err, sizeof(s_last_err), "TIMEOUT");
            s_dialog = WS_DIALOG_IDLE;
            audio_spk_enable(false);
        }
    }
    return true;
}

/* ==================== 连接生命周期 ==================== */

static bool ensure_connected(int *sock)
{
    if (*sock >= 0) {
        return true;
    }

    const wifi_mgr_state_t ws = wifi_mgr_get_state();
    if (ws != WIFI_MGR_STATE_CONNECTED && ws != WIFI_MGR_STATE_INTERNET_OK) {
        /* WiFi 还没好，先不动。这里不打日志，否则每秒刷屏 */
        s_state = WS_STATE_WAIT_WIFI;
        return false;
    }

    s_state = WS_STATE_CONNECTING;
    int s = tcp_connect();
    if (s < 0) {
        s_state = WS_STATE_ERROR;
        return false;
    }
    if (!ws_handshake(s)) {
        close(s);
        s_state = WS_STATE_ERROR;
        return false;
    }

    /* 发 hello，等 hello_ok */
    char   buf[192];
    size_t n = ws_build_hello(buf, sizeof(buf), APP_WS_DEVICE_ID);
    if (n == 0 || !ws_send_text(s, buf, n)) {
        close(s);
        s_state = WS_STATE_ERROR;
        return false;
    }

    /* 最多等 3 秒收 hello_ok */
    int64_t deadline = now_us() + 3000000LL;
    bool   ok = false;
    while (now_us() < deadline && !ok) {
        int r = ws_poll_frame(s);
        if (r < 0) {
            break;
        }
        if (r == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        ok = (s_state == WS_STATE_READY);
    }
    if (!ok) {
        ESP_LOGW(TAG, "no hello_ok from server");
        close(s);
        s_state = WS_STATE_ERROR;
        return false;
    }

    /* 握手完成，把接收超时收回 50ms。
     * 这是主循环响应性的关键：长超时会让 recv() 卡住，
     * 导致队列里的上传命令取不出来（见 tcp_connect 里的说明）。 */
    struct timeval tv_fast = { .tv_sec = 0,
                               .tv_usec = WS_RECV_POLL_MS * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv_fast, sizeof(tv_fast));

    *sock = s;
    s_utt_id = 1;
    return true;
}

static void drop_connection(int *sock, const char *why)
{
    if (*sock >= 0) {
        ESP_LOGW(TAG, "connection dropped: %s", why);
        close(*sock);
        *sock = -1;
    }
    audio_spk_enable(false);
    s_dialog = WS_DIALOG_IDLE;
    s_state = WS_STATE_ERROR;
}

/* ==================== 任务 ==================== */

static void ws_task(void *arg)
{
    (void)arg;
    int      retry_idx = 0;

    ESP_LOGI(TAG, "ws client up, target ws://%s:%d%s (proto v%d)",
             APP_WS_HOST, APP_WS_PORT, APP_WS_PATH, WS_PROTO_VERSION);

    for (;;) {
        ws_cmd_t cmd;

        /* 1. 保证连接 */
        if (!ensure_connected(&s_sock)) {
            static const int delays[] = {
                APP_WS_RETRY_MS_1, APP_WS_RETRY_MS_2,
                APP_WS_RETRY_MS_3, APP_WS_RETRY_MS_4,
            };
            const int n = (int)(sizeof(delays) / sizeof(delays[0]));
            const int wait_ms = delays[retry_idx];
            retry_idx = (retry_idx + 1) % n;

            if (s_state == WS_STATE_WAIT_WIFI) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                retry_idx = 0;
            } else {
                ESP_LOGW(TAG, "retry in %d ms", wait_ms);
                /* 退避期间如果有待上传的记录，会一直压在队列里 —— 这正是
                 * "松手后很久才出声"的一种可能原因。打出来便于确认。 */
                if (s_dialog != WS_DIALOG_IDLE) {
                    ESP_LOGW(TAG, "pending upload blocked by reconnect backoff");
                }
                vTaskDelay(pdMS_TO_TICKS(wait_ms));
            }
            continue;
        }
        retry_idx = 0;

        /* 2. 处理命令 */
        if (xQueueReceive(s_q, &cmd, 0) == pdTRUE) {
            switch (cmd) {
            case CMD_UPLOAD_START:
                /* 上一轮还没结束时忽略：服务端也会回 busy，
                 * 本地先拦住可以少一次无用的上传 */
                if (s_dialog == WS_DIALOG_IDLE) {
                    ESP_LOGI(TAG, "upload start");
                }
                break;

            case CMD_UPLOAD_STOP: {
                size_t samples = 0;
                ESP_LOGI(TAG, "upload stop cmd received (state=%d)", (int)s_dialog);

                /* 关键：按键回调里 recorder_record_stop() 和
                 * ws_client_upload_stop() 是两个不同任务的队列，
                 * 谁先执行没有保证。如果本任务抢在前面，
                 * recorder_copy_pcm() 会因为录音还在进行中而失败，
                 * 表现就是"松手后迟迟不显示 SENDING"甚至完全不发送。
                 *
                 * 所以这里等一小会儿，直到录音任务真正收尾。
                 * 录音停止后的后处理（噪声门+归一化）是逐采样的浮点运算，
                 * 长录音要几十毫秒，必须给它时间。 */
                const int64_t deadline = now_us() + 2000000LL;  /* 最多等 2s */
                const int64_t t_wait = now_us();
                while (recorder_get_state() == RECORDER_RECORDING &&
                       now_us() < deadline) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
                if (recorder_get_state() == RECORDER_RECORDING) {
                    ESP_LOGW(TAG, "recorder still busy after 2s, upload anyway");
                } else {
                    /* 再等一小会儿让后处理跑完：recorder 状态先变 IDLE、
                     * 后处理随后才结束时，s_len_bytes 已经是终值，
                     * 但数据还没被噪声门处理过。多等 1 个 tick 换取正确性。 */
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                const int64_t waited_ms = (now_us() - t_wait) / 1000;
                ESP_LOGI(TAG, "waited %lld ms for recorder to finish",
                         waited_ms);

                if (s_dialog == WS_DIALOG_IDLE ||
                    s_dialog == WS_DIALOG_PENDING) {
                    if (recorder_copy_pcm(s_pcm, s_pcm_capacity, &samples)) {
                        s_dialog = WS_DIALOG_UPLOADING;
                        if (!run_utterance(s_sock, s_pcm, samples)) {
                            drop_connection(&s_sock, "upload error");
                        } else if (!wait_result(s_sock)) {
                            /* 等结果时断线：可能是服务端重启，重连即可 */
                            drop_connection(&s_sock, "lost while waiting result");
                        }
                    } else {
                        ESP_LOGW(TAG, "no recording to upload");
                        s_dialog = WS_DIALOG_IDLE;
                    }
                } else {
                    ESP_LOGW(TAG, "still busy, ignore stop");
                }
                break;
            }

            case CMD_ABORT: {
                char   buf[64];
                size_t n = ws_build_abort(buf, sizeof(buf), s_utt_id);
                if (n > 0) {
                    ws_send_text(s_sock, buf, n);
                }
                audio_spk_enable(false);
                s_dialog = WS_DIALOG_IDLE;
                ESP_LOGI(TAG, "aborted by user");
                break;
            }

            default:
                break;
            }
        }

        /* 3. 收包：音频流主要在这里进来 */
        int r = ws_poll_frame(s_sock);
        if (r < 0) {
            drop_connection(&s_sock, "recv error");
            continue;
        }

        /* 4. 空转时小睡，别把 CPU 占满 */
        if (r == 0) {
            vTaskDelay(pdMS_TO_TICKS(WS_RECV_POLL_MS / 5));
        }
    }
}

/* ==================== 对外接口 ==================== */

esp_err_t ws_client_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }

    /* 上传缓冲：优先 PSRAM，退回内部 RAM（容量按实际可用降级）。
     * 20 秒需要 480KB，内部 RAM 给不起，所以拿不到 PSRAM 时把上限压到 4 秒。 */
    const size_t want_samples =
        (size_t)WS_AUDIO_RATE * APP_WS_MAX_UPLOAD_S;
    s_pcm = heap_caps_malloc(want_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (s_pcm != NULL) {
        s_pcm_capacity = want_samples;
        ESP_LOGI(TAG, "upload buffer in PSRAM: %u KB (%d s max)",
                 (unsigned)(want_samples * 2 / 1024), APP_WS_MAX_UPLOAD_S);
    } else {
        const size_t fallback = (size_t)WS_AUDIO_RATE * 4;
        s_pcm = heap_caps_malloc(fallback * sizeof(int16_t),
                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_pcm == NULL) {
            ESP_LOGE(TAG, "upload buffer alloc failed");
            return ESP_ERR_NO_MEM;
        }
        s_pcm_capacity = fallback;
        ESP_LOGW(TAG, "PSRAM unavailable -> only %u KB (%d s) upload buffer",
                 (unsigned)(fallback * 2 / 1024), 4);
    }

    s_q = xQueueCreate(4, sizeof(ws_cmd_t));
    if (s_q == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(ws_task, "ws_client", WS_TASK_STACK, NULL, WS_TASK_PRIO,
                    &s_task) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_FAIL;
    }
    s_state = WS_STATE_WAIT_WIFI;
    return ESP_OK;
}

static void post(ws_cmd_t cmd)
{
    if (s_q != NULL) {
        xQueueSend(s_q, &cmd, 0);
    }
}

esp_err_t ws_client_upload_start(void)
{
    if (s_task == NULL) return ESP_ERR_INVALID_STATE;
    post(CMD_UPLOAD_START);
    return ESP_OK;
}

esp_err_t ws_client_upload_stop(void)
{
    if (s_task == NULL) return ESP_ERR_INVALID_STATE;

    /* 立刻把状态置为 PENDING，让 UI 下一帧（50ms 后）就显示 SENDING。
     *
     * 这一步在调用方（按键任务）上下文同步完成，不等后台任务：
     * 否则要等 recorder 收尾 + 后处理跑完，用户会看到松手后界面毫无反应，
     * 几百毫秒后才突然跳到 SENDING。
     *
     * 真正开始上传时后台任务会把 PENDING 改成 UPLOADING，
     * 两者的显示文字可以不同（PENDING 显示 "SENDING..." 更贴切，
     * 因为用户的理解是"松手了，正在处理"）。 */
    if (s_dialog == WS_DIALOG_IDLE) {
        s_dialog = WS_DIALOG_PENDING;
    }
    post(CMD_UPLOAD_STOP);
    return ESP_OK;
}

esp_err_t ws_client_abort(void)
{
    if (s_task == NULL) return ESP_ERR_INVALID_STATE;
    post(CMD_ABORT);
    return ESP_OK;
}

ws_state_t ws_client_state(void) { return s_state; }
ws_dialog_t ws_client_dialog(void) { return s_dialog; }
const char *ws_client_last_asr(void) { return s_last_asr; }
const char *ws_client_last_mt(void) { return s_last_mt; }
const char *ws_client_last_error(void) {
    return s_last_err[0] ? s_last_err : NULL;
}
void ws_client_clear_error(void) { s_last_err[0] = '\0'; }

const char *ws_client_url(void)
{
    static char url[96];
    snprintf(url, sizeof(url), "ws://%s:%d%s", APP_WS_HOST, APP_WS_PORT,
             APP_WS_PATH);
    return url;
}

#endif /* APP_ENABLE_WS */
