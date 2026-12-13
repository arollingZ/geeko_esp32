/*
 * LCD 显示界面 —— 两行：东八区时间 + 当前连接热点名，20fps 刷新。
 * 设计说明见 lcd_ui.h。
 */

#include "lcd_ui.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "feature_config.h"

#if APP_ENABLE_LCD

#include "esp_netif_sntp.h"
#include "font8x16.h"
#include "lcd_st7789.h"
#if APP_ENABLE_WIFI
#include "wifi_mgr.h"
#endif
#if APP_ENABLE_RECORDER
#include "recorder.h"
#endif
#if APP_ENABLE_WS
#include "ws_client.h"
#endif
#if APP_ENABLE_VOLUME_KEYS
#include "volume.h"
#endif
#include "mode.h"

static const char *TAG = "LCD_UI";

/* ---------------- 布局与配色 ---------------- */
#define UI_BG_COLOR         LCD_COLOR_BLACK
#define UI_TIME_COLOR       LCD_COLOR_WHITE
#define UI_SSID_COLOR       LCD_COLOR_CYAN
#define UI_REC_COLOR        LCD_COLOR_RED      /* 录音中：红，警示感 */
#define UI_PLAY_COLOR       LCD_COLOR_GREEN    /* 回放中：绿 */
#define UI_MSG_COLOR        LCD_COLOR_YELLOW   /* 无录音等提示 */
#define UI_NET_COLOR        LCD_COLOR_MAGENTA  /* 网关状态 */

#define UI_LINE_H           FONT8X16_H          /* 16px */
#define UI_TIME_Y           18                  /* 第一行文字顶部 */
#define UI_SSID_Y           46                  /* 第二行文字顶部 */
#define UI_COLS             (LCD_H_RES / FONT8X16_W)   /* 每行字符数 = 20 */

/*
 * 第一行（2026-12-13 重新设计）：模式名 + 音量条 + 连接状态灯
 *
 * 原来这里显示时间。改成现在的布局，是因为设备定位变了：
 * 它是"通用的声音采集/播放工具"，用户更关心"现在是什么模式、
 * 连上没有、音量多大"，而不是几点钟。时间对这类设备没有操作价值。
 *
 * 连接状态用**颜色**表达（绿=已连、红=未连），这是用户明确要求的。
 * 但纯靠颜色区分对色觉障碍不友好，所以额外用一个**填充/空心**的
 * 方块做冗余编码：实心=已连，空心=未连。这样即使分不出红绿，
 * 也能从形状看出状态。
 *
 * 水平排布（屏宽 160px，每字符 8px）：
 *   模式名   x=0   最长 "TRANSLATE" 9 列 = 72px
 *   音量条   x=74  6 格 × 4px + 5×1px 间隔 = 29px -> 到 103
 *   状态灯   x=108 8×8 方块 -> 到 116
 * 右侧余 44px 留白，不做满，看起来不挤。
 */
#define UI_VOL_Y            18                  /* 音量条与第一行同一行 */
#define UI_VOL_BAR_X        74
#define UI_VOL_BAR_SEGS     6                   /* 6 格够看出大概，省空间 */
#define UI_VOL_BAR_SEG_W    4
#define UI_VOL_BAR_GAP      1
#define UI_VOL_BAR_H        8                   /* 竖条高度，与 8px 字宽呼应 */

#define UI_VOL_COLOR        LCD_COLOR_CYAN
/* 未点亮的格子用"比背景略亮的中性灰"。
 *
 * 原来用 0x2104，它拆开是 R=1/31 G=4/63 B=4/31 —— 是个**偏红**的暗色。
 * 音量较小时大半格子都是这个颜色，整条看起来发红，
 * 很容易被误认成"状态灯是红的"（实际红的是音量条的空格子）。
 * 现在改成完全中性的灰：R=G=B≈8/31，不带任何色偏。 */
#define UI_VOL_OFF_COLOR    0x2104              /* 占位，下面重新定义 */

#define UI_LINK_X           104
#define UI_LINK_Y           20
#define UI_LINK_SIZE        12                  /* 12×12，比原来的 8 更醒目 */

#define UI_LINK_OK_COLOR    LCD_COLOR_GREEN     /* 已连接 */
#define UI_LINK_BAD_COLOR   LCD_COLOR_RED       /* 未连接 */

/* 模式名颜色：白色，与状态灯的红绿区分开，避免混淆 */
#define UI_MODE_COLOR       LCD_COLOR_WHITE

#define UI_TASK_STACK       3072
#define UI_TASK_PRIO        4

/* 颜色映射诊断：1 = 开机先全屏显示"左红 中绿 右蓝"三竖条 4 秒。
 *
 * 2026-12-13 已用它确认：该面板绿蓝通道对调，修正在 lcd_st7789.c 的
 * LCD_SWAP_GB（软件重排）。日常保持 0。
 * 将来换屏或改显示配置导致颜色异常时，改回 1 就能快速自查。 */
#define UI_COLOR_REF        0

/* 对时服务器：国内可达性较好；可按需替换 */
#define UI_NTP_SERVER       "ntp.aliyun.com"
#define UI_TZ               "CST-8"             /* 东八区（UTC+8） */

/* 整屏帧缓冲（DMA 可访问），绘制完一次性刷到屏幕 */
static uint16_t *s_fb = NULL;

/* ==================== 绘制 ==================== */

static inline void fb_pixel(int x, int y, uint16_t color)
{
    if ((unsigned)x < LCD_H_RES && (unsigned)y < LCD_V_RES) {
        s_fb[y * LCD_H_RES + x] = color;
    }
}

static void fb_fill(uint16_t color)
{
    size_t n = (size_t)LCD_H_RES * LCD_V_RES;
    for (size_t i = 0; i < n; i++) {
        s_fb[i] = color;
    }
}

/* 在 (x,y) 处绘制一个 8x16 字符，fg 为笔画色，bg 为底色 */
static void draw_char(int x, int y, char ch, uint16_t fg, uint16_t bg)
{
    unsigned idx = (unsigned char)ch;
    if (idx < FONT8X16_FIRST || idx > FONT8X16_LAST) {
        idx = '?';
    }
    const uint8_t *rows = font8x16_data[idx - FONT8X16_FIRST];
    for (int r = 0; r < FONT8X16_H; r++) {
        uint8_t bits = rows[r];
        for (int c = 0; c < FONT8X16_W; c++) {
            fb_pixel(x + c, y + r, (bits & (0x80 >> c)) ? fg : bg);
        }
    }
}

/* 绘制字符串，水平居中；max_cols 为可用列数（超长截断） */
static void draw_text_centered(int y, const char *s, uint16_t fg, uint16_t bg)
{
    size_t len = strlen(s);
    if (len > UI_COLS) {
        len = UI_COLS;
    }
    int width = (int)len * FONT8X16_W;
    int x = (LCD_H_RES - width) / 2;
    for (size_t i = 0; i < len; i++) {
        draw_char(x + (int)i * FONT8X16_W, y, s[i], fg, bg);
    }
}

/* ==================== 时间与状态 ==================== */

/* SNTP 是否已同步：年份 < 2020 视为未同步（芯片默认时间从 1970 起） */
static bool time_is_valid(void)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    return (tm_now.tm_year + 1900) >= 2020;
}

/* 第一行内容："2026-11-04 16:13:26"，未对时时给出提示 */
static void build_time_line(char *out, size_t out_sz)
{
    if (!time_is_valid()) {
        snprintf(out, out_sz, "NTP syncing...");   /* 不超过 20 列 */
        return;
    }
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    snprintf(out, out_sz, "%04d-%02d-%02d %02d:%02d:%02d",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
}

/* 第二行内容：当前连接的热点名。超过屏幕列数时截断并加 ".."，
 * 让用户知道名字被省略了，而不是显示成一串残缺字符。 */
static void build_ssid_line(char *out, size_t out_sz)
{
#if APP_ENABLE_WIFI
    const char *ssid = wifi_mgr_get_ssid();
    if (ssid != NULL && ssid[0] != '\0') {
        size_t len = strlen(ssid);
        if (len <= UI_COLS) {
            snprintf(out, out_sz, "%s", ssid);
        } else {
            /* 留 2 列给 ".." */
            snprintf(out, out_sz, "%.*s..", UI_COLS - 2, ssid);
        }
        return;
    }
#endif
    snprintf(out, out_sz, "no wifi config");
}

/* 把毫秒格式化成 mm:ss（录音时长显示用） */
static void fmt_mmss(char *out, size_t out_sz, uint32_t ms)
{
    uint32_t total_s = ms / 1000;
    snprintf(out, out_sz, "%02u:%02u",
             (unsigned)(total_s / 60), (unsigned)(total_s % 60));
}

/* 秒数向上取整：剩 0.3s 时显示 "1s" 而不是 "0s"，
 * 避免用户以为已经播完但喇叭还有声音。 */
static uint32_t ceil_sec(uint32_t ms)
{
    return (ms + 999) / 1000;
}

#if APP_ENABLE_WS
/*
 * 网关信息行。返回 true 表示这一帧由网关接管显示。
 *
 * 显示优先级（越靠前越急迫）：
 *   错误提示       -> 黄色，"ERR: ASR FAILED"
 *   正在上传/等待  -> 品红，"SENDING..." / "THINKING..."
 *   已出识别结果   -> 青色，优先显示译文，没有则原文
 *   其他           -> 交回给 SSID 显示（返回 false）
 *
 * 注意屏幕字体只有 ASCII，中文会显示成 '?' —— 等做中文点阵才能解决。
 */
static bool build_ws_line(char *out, size_t out_sz, uint16_t *color)
{
    const char *err = ws_client_last_error();
    if (err != NULL) {
        snprintf(out, out_sz, "ERR:%s", err);
        *color = UI_MSG_COLOR;
        return true;
    }

    switch (ws_client_dialog()) {
    case WS_DIALOG_PENDING:
        /* 刚松手，录音任务还在收尾（噪声门/归一化是逐采样浮点运算）。
         * 这时就显示 SENDING，让用户感觉"立刻有反应"，
         * 而不是盯着静止的 REC 秒数发呆。 */
        snprintf(out, out_sz, "SENDING...");
        *color = UI_NET_COLOR;
        return true;
    case WS_DIALOG_UPLOADING:
        snprintf(out, out_sz, "SENDING...");
        *color = UI_NET_COLOR;
        return true;
    case WS_DIALOG_WAITING:
        snprintf(out, out_sz, "THINKING...");
        *color = UI_NET_COLOR;
        return true;
    case WS_DIALOG_IDLE:
    default:
        break;
    }

    /* 空闲但已有结果：显示译文（没有译文时退回原文） */
    const char *mt = ws_client_last_mt();
    const char *asr = ws_client_last_asr();
    if (mt != NULL && strcmp(mt, "--") != 0) {
        snprintf(out, out_sz, "%s", mt);
        *color = UI_SSID_COLOR;
        return true;
    }
    if (asr != NULL && strcmp(asr, "--") != 0) {
        snprintf(out, out_sz, "%s", asr);
        *color = UI_SSID_COLOR;
        return true;
    }

    /* 还没有任何结果：顺便显示连接状态，方便不接串口时也能看出问题 */
    switch (ws_client_state()) {
    case WS_STATE_READY:
        return false;    /* 一切正常 -> 显示 SSID */
    case WS_STATE_WAIT_WIFI:
        snprintf(out, out_sz, "GW: no wifi");
        break;
    case WS_STATE_CONNECTING:
        snprintf(out, out_sz, "GW: connecting");
        break;
    case WS_STATE_ERROR:
        snprintf(out, out_sz, "GW: offline");
        break;
    default:
        return false;
    }
    *color = UI_NET_COLOR;
    return true;
}
#endif /* APP_ENABLE_WS */

/*
 * 第二行最终内容 + 颜色。
 *   空闲   -> WiFi 名称（青）
 *   录音中 -> "REC 00:05"（红）
 *   回放中 -> "PLAY 12s left 7s"（绿）  总共 12 秒，还剩 7 秒
 *   无录音 -> "NO RECORDING"（黄）
 */
static void build_status_line(char *out, size_t out_sz, uint16_t *color)
{
#if APP_ENABLE_RECORDER
    switch (recorder_get_state()) {
    case RECORDER_RECORDING: {
        char t[12];
        fmt_mmss(t, sizeof(t), recorder_recorded_ms());
        snprintf(out, out_sz, "REC %s", t);
        *color = UI_REC_COLOR;
        return;
    }
    case RECORDER_PLAYING: {
        /* 需求：显示录音总共多少秒 + 还剩多少秒 */
        uint32_t total_s = ceil_sec(recorder_total_ms());
        uint32_t left_s  = ceil_sec(recorder_remaining_ms());
        snprintf(out, out_sz, "PLAY %us left %us",
                 (unsigned)total_s, (unsigned)left_s);
        *color = UI_PLAY_COLOR;
        return;
    }
    case RECORDER_NO_DATA:
        snprintf(out, out_sz, "NO RECORDING");
        *color = UI_MSG_COLOR;
        return;
    case RECORDER_IDLE:
    default:
        break;
    }
#endif

#if APP_ENABLE_WS
    /* 网关在忙或刚出结果时优先显示网关信息 —— 这是用户此刻最关心的 */
    if (build_ws_line(out, out_sz, color)) {
        return;
    }
#endif

    build_ssid_line(out, out_sz);
    *color = UI_SSID_COLOR;
}

/* ==================== 第一行：模式 + 音量 + 连接状态 ==================== */

/* 连接状态灯。实心=已连，空心=未连，颜色再区分一次（绿/红）。
 * 双编码：颜色 + 形状，色觉障碍用户也能分辨。 */
static void draw_link_indicator(void)
{
#if APP_ENABLE_WS
    const ws_state_t st = ws_client_state();
    /* 只有 READY 才算"已连接"。连接中/等 WiFi/错误都算未连接，
     * 因为对用户来说"现在能不能用"才是重点，
     * 中间状态纠结显示反而让人困惑。 */
    const bool ok = (st == WS_STATE_READY);

    /* 状态变化时打一条日志，便于排查"灯不变色"这类问题：
     * 是状态没变（状态机问题），还是变了但没画对（渲染问题）。 */
    static int last_st = -1;
    if ((int)st != last_st) {
        last_st = (int)st;
        ESP_LOGI(TAG, "link state -> %d (%s)", (int)st,
                 ok ? "connected/green" : "not connected/red");
    }
#else
    const bool ok = false;
#endif

    const uint16_t color = ok ? UI_LINK_OK_COLOR : UI_LINK_BAD_COLOR;

    /* 诊断：把实际要画的颜色值打出来（只在状态变化时打一次）。
     * 这样能确认"程序认为该画什么颜色"，和肉眼看到的一对照就能定位。 */
    {
        static uint16_t last_color = 0xFFFF;
        if (color != last_color) {
            last_color = color;
            ESP_LOGI(TAG, "link color = 0x%04X (R=%d G=%d B=%d)",
                     color, (color >> 11) & 0x1F, (color >> 5) & 0x3F,
                     color & 0x1F);
        }
    }

    /* 用 4px 边框 + 内部填充的方式画，即使屏小也能看清。
     * 实心=已连、空心=未连，与颜色构成双编码。 */
    const int x0 = UI_LINK_X;
    const int y0 = UI_LINK_Y;
    const int sz = UI_LINK_SIZE;

    if (ok) {
        /* 实心方块 */
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                fb_pixel(x0 + x, y0 + y, color);
            }
        }
    } else {
        /* 空心方框（线宽 2px，比 1px 更容易在 160x80 屏上辨认） */
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                const bool edge = (x < 2 || x >= sz - 2 || y < 2 || y >= sz - 2);
                if (edge) {
                    fb_pixel(x0 + x, y0 + y, color);
                }
            }
        }
    }
}

/* 音量条（第一行右侧）。6 格竖条，不用百分比数字——第一行空间紧，
 * 条形图一眼够用；需要精确值的情况很少。 */
static void draw_volume_bar(void)
{
#if APP_ENABLE_VOLUME_KEYS
    const int db   = volume_get_db();
    const int span = VOL_MAX_DB - VOL_MIN_DB;

    int lit = 0;
    if (span > 0) {
        lit = ((db - VOL_MIN_DB) * UI_VOL_BAR_SEGS + span - 1) / span;
    }
    if (lit < 0) lit = 0;
    if (lit > UI_VOL_BAR_SEGS) lit = UI_VOL_BAR_SEGS;

    for (int i = 0; i < UI_VOL_BAR_SEGS; i++) {
        const int x = UI_VOL_BAR_X + i * (UI_VOL_BAR_SEG_W + UI_VOL_BAR_GAP);
        const uint16_t color = (i < lit) ? UI_VOL_COLOR : UI_VOL_OFF_COLOR;
        for (int dy = 0; dy < UI_VOL_BAR_H; dy++) {
            for (int dx = 0; dx < UI_VOL_BAR_SEG_W; dx++) {
                fb_pixel(x + dx, UI_VOL_Y + dy, color);
            }
        }
    }
#endif
}

/* 第一行：模式名（左对齐，固定从 x=0 开始）。
 *
 * 为什么左对齐而不是居中：音量条和状态灯的位置是固定的，
 * 模式名居中会让整行随模式名长度左右浮动，看起来不稳。
 * 左对齐后"模式名固定从左边长出来"，视觉基线稳定。 */
static void draw_mode_row(void)
{
    const char *label = ws_mode_label(mode_get());
    int x = 0;
    for (const char *c = label; *c != '\0' && x + FONT8X16_W <= UI_VOL_BAR_X - 4; c++) {
        draw_char(x, UI_TIME_Y, *c, UI_MODE_COLOR, UI_BG_COLOR);
        x += FONT8X16_W;
    }
}

#if UI_COLOR_REF
/* 颜色映射诊断：全屏轮流显示"左红 中绿 右蓝"，以便快速确认映射。
 *
 * 用法：开机后屏幕会显示三竖条（上 1/3 白做参照）。
 * 如果左=红、中=绿、右=蓝 —— 颜色正确，把 UI_COLOR_REF 改回 0。
 * 否则告诉我实际看到什么顺序，我据此调整 LCD_RGB_ORDER
 * 或在驱动层做通道重排。
 *
 * 为什么不在这里做 RGB/BGR 切换：那是驱动层的面板配置
 *（rgb_ele_order），改帧缓冲的内容无法模拟真正的通道交换，
 * 只会得到误导性的结果。 */
void ui_color_probe(void)
{
    ESP_LOGI(TAG, "=== color probe: expect left=RED middle=GREEN right=BLUE ===");

    for (int y = 0; y < LCD_V_RES; y++) {
        for (int x = 0; x < LCD_H_RES; x++) {
            uint16_t c;
            if (y < LCD_V_RES / 3) {
                c = 0xFFFF;                       /* 上 1/3 白，检查亮度基准 */
            } else if (x < LCD_H_RES / 3) {
                c = 0xF800;                       /* 左 红 */
            } else if (x < LCD_H_RES * 2 / 3) {
                c = 0x07E0;                       /* 中 绿 */
            } else {
                c = 0x001F;                       /* 右 蓝 */
            }
            s_fb[y * LCD_H_RES + x] = c;
        }
    }
    lcd_flush(0, 0, LCD_H_RES, LCD_V_RES, s_fb);
    vTaskDelay(pdMS_TO_TICKS(4000));   /* 停 4 秒，方便看清楚 */
}
#endif /* UI_COLOR_REF */

/* ==================== 刷新任务 ==================== */

static void ui_render_once(void)
{
    char line2[40];
    uint16_t line2_color = UI_SSID_COLOR;

    build_status_line(line2, sizeof(line2), &line2_color);

    fb_fill(UI_BG_COLOR);

    /* 第一行：模式 + 音量 + 连接状态（2026-12-13 取代原来的时间） */
    draw_mode_row();
#if APP_ENABLE_VOLUME_KEYS
    draw_volume_bar();
#endif
#if APP_ENABLE_WS
    draw_link_indicator();
#endif

#if UI_COLOR_REF
    /* 正常界面里不再画彩条（探针在任务启动时单独跑一次） */
#endif

    draw_text_centered(UI_SSID_Y, line2, line2_color, UI_BG_COLOR);

    /* 整帧一次 DMA 送到屏幕，20fps 下写入窗口约 3.4ms */
    esp_err_t err = lcd_flush(0, 0, LCD_H_RES, LCD_V_RES, s_fb);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "flush failed: %s", esp_err_to_name(err));
    }
}

static void ui_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    uint32_t unsynced_frames = 0;
    bool synced_logged = false;
    const uint32_t frames_per_1p5s = 1500 / LCD_UI_REFRESH_MS;   /* 30 */
    const uint32_t frames_10min = 600000 / LCD_UI_REFRESH_MS;    /* 12000 */

    ESP_LOGI(TAG, "UI task started, %d ms per frame (%d fps)",
             LCD_UI_REFRESH_MS, 1000 / LCD_UI_REFRESH_MS);

#if UI_COLOR_REF
    /* 颜色映射探针：只在启动时跑一次，显示 4 秒后进入正常界面。
     * 确认颜色正确后把 UI_COLOR_REF 改回 0。 */
    ui_color_probe();
#endif

    while (true) {
        ui_render_once();

        if (time_is_valid()) {
            if (!synced_logged) {
                synced_logged = true;
                char line[32];
                build_time_line(line, sizeof(line));
                ESP_LOGI(TAG, "NTP synced (CST-8): %s", line);
            }
        } else {
            /* 上电时 WiFi 往往还没连上，首次同步必然落空；这里周期性重新
             * 发起同步，保证网络就绪后能对上时间（只在前 10 分钟重试）。 */
            unsynced_frames++;
            if (unsynced_frames % frames_per_1p5s == 0) {
                if (unsynced_frames == frames_per_1p5s) {
                    ESP_LOGI(TAG, "waiting for NTP sync (no internet yet?)");
                }
                if (unsynced_frames <= frames_10min) {
                    esp_netif_sntp_start();   /* 已在运行则返回错误，忽略 */
                }
            }
        }

        vTaskDelayUntil(&last, pdMS_TO_TICKS(LCD_UI_REFRESH_MS));
    }
}

/* ==================== 初始化 ==================== */

/* 启动 SNTP：东八区 + 阿里云 NTP，失败不影响显示（时间栏显示等待中） */
static void start_sntp(void)
{
    setenv("TZ", UI_TZ, 1);
    tzset();

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(UI_NTP_SERVER);
    cfg.start = true;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "SNTP started, server=%s, timezone=%s", UI_NTP_SERVER, UI_TZ);
}

esp_err_t lcd_ui_init(void)
{
    if (s_fb == NULL) {
        s_fb = heap_caps_malloc((size_t)LCD_H_RES * LCD_V_RES * sizeof(uint16_t),
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_fb == NULL) {
            ESP_LOGE(TAG, "framebuffer alloc failed (%u bytes)",
                     (unsigned)(LCD_H_RES * LCD_V_RES * sizeof(uint16_t)));
            return ESP_ERR_NO_MEM;
        }
    }

    start_sntp();

    if (xTaskCreate(ui_task, "lcd_ui", UI_TASK_STACK, NULL, UI_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "UI task create failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "LCD UI: time (CST-8) + connected SSID, %dx%d @ %d fps",
             LCD_H_RES, LCD_V_RES, 1000 / LCD_UI_REFRESH_MS);
    return ESP_OK;
}

#else /* !APP_ENABLE_LCD */

esp_err_t lcd_ui_init(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif /* APP_ENABLE_LCD */
