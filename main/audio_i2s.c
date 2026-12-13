/*
 * audio_i2s.c —— I2S 音频通路实现
 */
#include "audio_i2s.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "es8388.h"
#include "feature_config.h"

#if APP_ENABLE_VOLUME_KEYS
#include "volume.h"
#endif

static const char *TAG = "audio";

/* 引脚（与 xiaozhi atk-dnesp32s3m-wifi 板一致） */
#define PIN_MCLK    GPIO_NUM_6
#define PIN_BCLK    GPIO_NUM_7
#define PIN_WS      GPIO_NUM_16
#define PIN_DOUT    GPIO_NUM_15   /* ESP32 -> codec，播放数据 */
#define PIN_DIN     GPIO_NUM_17   /* codec -> ESP32，录音数据 */
#define PIN_SPK_EN  GPIO_NUM_42   /* 功放使能 */
#define PIN_PHONE_CK GPIO_NUM_3   /* 耳机检测：按 xiaozhi 板级代码 */
                                  /* 低=无耳机(功放该开)，高=有耳机(功放该关) */

/* 功放使能极性：1 = 低电平使能（active low）
 *
 * 实测依据（两个数据点互相印证）：
 *   第一版固件在 codec 配置失败后中断，GPIO42 停在初始化时的低电平，
 *   此时喇叭发出哒哒声 —— 说明低电平时功放是通的。
 *   后来把 GPIO42 拉高，喇叭完全无声 —— 说明高电平时功放关闭。
 * 所以这块板子是低电平使能。
 *
 * xiaozhi 板级代码在这点上自相矛盾：初始化里写 if(耳机高) 则拉高，
 * 但按键回调里写的是按下(不插耳机)拉高、松开拉低。后者才是对的。
 */
#define SPK_EN_ACTIVE_LOW   1

/* 便于阅读：把"开/关"翻译成实际电平 */
#if SPK_EN_ACTIVE_LOW
#  define SPK_LEVEL_ON   0
#  define SPK_LEVEL_OFF  1
#else
#  define SPK_LEVEL_ON   1
#  define SPK_LEVEL_OFF  0
#endif

/* 写超时：一次最多写 100ms 音频，给 1s 余量足够 */
#define I2S_WRITE_TIMEOUT_MS  1000
/* 单次读超时：20ms 一块，给 200ms 余量 */
#define I2S_READ_TIMEOUT_MS   200

/* 100ms 的样本数，用于分块写（便于中途响应） */
#define CHUNK_FRAMES    (AUDIO_SAMPLE_RATE / 10)
#define CHUNK_BYTES     (CHUNK_FRAMES * AUDIO_FRAME_BYTES)

static i2s_chan_handle_t s_tx = NULL;
static i2s_chan_handle_t s_rx = NULL;
static bool s_inited = false;
static bool s_spk_on = false;

/* 复用的分块缓冲（立体声交织 int16） */
static int16_t s_buf[CHUNK_FRAMES * AUDIO_CHANNELS];

static esp_err_t spk_enable_init(void)
{
    /* 用 INPUT_OUTPUT 而不是纯 OUTPUT：ESP32 在纯输出模式下关闭输入通路，
     * gpio_get_level() 读回恒为 0，会误判成"引脚没拉高"。
     * 改成双向才能真实回读自己驱动的电平。 */
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_SPK_EN),
        .mode         = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "spk_en gpio config failed");
    /* 先保持关闭，等 I2S 和 codec 都配好再打开，避免上电爆音 */
    ESP_RETURN_ON_ERROR(gpio_set_level(PIN_SPK_EN, SPK_LEVEL_OFF), TAG,
                        "spk_en off failed");

    /* 耳机检测脚：只读，用上拉（与 xiaozhi 板级初始化一致） */
    gpio_config_t phone = {
        .pin_bit_mask = (1ULL << PIN_PHONE_CK),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&phone);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "phone detect gpio config failed: %s", esp_err_to_name(err));
    }
    return ESP_OK;
}

esp_err_t audio_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    /* ---- 1. 功放先强制关掉，排在所有事情最前面 ----
     * 上电时 GPIO42 是浮空输入，如果板上有外部上拉，功放可能已经开着。
     * 先驱动成低电平，避免后面任何意外噪声被放大出来。 */
    ESP_RETURN_ON_ERROR(spk_enable_init(), TAG, "spk_en init failed");

    /* ---- 2. 先配 codec，再开 I2S（顺序很关键，两个坑都要躲）----
     *
     * 坑 A（时钟争用）：R8 复位默认 0x80，bit7 MSC=1 = codec 作 I2S 主机。
     *   若此时 ESP32 已在驱动 BCLK/WS，两条线两个驱动源，时钟乱码，
     *   喇叭发出连续哒哒声，同时 codec 状态机错乱、I2C 开始 NAK。
     *   → 复位后立刻写 R8=0x00 强制从机。
     *
     * 坑 B（时钟干扰 I2C）：实测 I2S 时钟一旦跑起来，I2C 写会开始失败
     *   （ESP_ERR_INVALID_RESPONSE），而时钟未启动时连写 30 个寄存器零错误。
     *   → 所有 I2C 操作必须在 i2s_channel_enable() 之前做完。
     *
     * 结论：codec 控制口不依赖 MCLK，把"全部配置（含解除静音、打开输出级）"
     * 都放在开时钟之前完成，是唯一同时满足两个约束的顺序。
     * 开时钟时 DOUT 上是静音数据，所以不会有爆音。 */
    ESP_RETURN_ON_ERROR(es8388_soft_reset(), TAG, "codec soft reset failed");

    /* 复位后立刻改回从机，消除坑 A 的争用窗口 */
    ESP_RETURN_ON_ERROR(es8388_reg_write(0x08, 0x00), TAG,
                        "force slave mode failed");

    ESP_RETURN_ON_ERROR(es8388_config_playback(), TAG, "codec playback cfg failed");

    /* MIC PGA 按 feature_config.h 配（同样必须在 I2S 时钟启动前做完）。
     * 增益过高会把麦克风自噪声和 WiFi/电源噪声一起放大，是"回放杂音大"
     * 的首要嫌疑，所以这里把它从数字上可控。 */
    ESP_RETURN_ON_ERROR(es8388_set_mic_pga(REC_ADC_PGA_DB), TAG,
                        "mic pga cfg failed");

    /* 重新应用用户保存的音量。
     *
     * 必须放在这里而不是仅在 volume_init() 里做：es8388_config_playback()
     * 会把 0x1A/0x1B/0x2E~0x31 硬写回 0dB（见上面的寄存器表），
     * 等于把用户调过的音量重置成最大。所以在 codec 配好之后、
     * I2S 时钟启动之前（I2C 唯一可靠的窗口）再写一次。
     *
     * 功能关闭时 volume_get_db() 返回 0（=最大），效果与原来一致。 */
#if APP_ENABLE_VOLUME_KEYS
    {
        const int vol_db = volume_get_db();
        if (es8388_set_volume_db((int8_t)vol_db) == ESP_OK) {
            ESP_LOGI(TAG, "restored user volume: %d dB", vol_db);
        } else {
            ESP_LOGW(TAG, "restore volume %d dB failed", vol_db);
        }
    }
#endif

    /* 在这里 dump：此时 I2S 时钟还没启动，I2C 稳定；等到时钟跑起来
     * 再 dump 会大量 timeout，读到的值不可信。 */
    es8388_dump_registers();

    /* ---- 3. I2S：全双工（TX + RX 同一端口，共享 BCLK/WS）----
     * RX 必须存在才能在录音时拿到数据。全双工下驱动会把 RX 通道
     * 强制切成 slave（由 TX 产生的时钟驱动），这是正常行为，
     * 启动时会打印一条 "switched from master to slave" 的 warning。 */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0,
                                                            I2S_ROLE_MASTER);
    /* DMA 缓冲：2026-12-13 从 8x320(106ms) 加到 16x512(341ms)。
     *
     * 历史：
     *   最初 5x240(50ms) -> 2026-11-10 加到 8x320(106ms)，
     *   解决录音时 WiFi beacon 突发导致的"哒哒"声。
     *   2026-12-13 再加到 16x512，解决**服务器音频播放断续**。
     *
     * 为什么播放需要更深的缓冲：
     *   服务端把整段 TTS 音频一次性全速推进 TCP（它不做实时节奏控制），
     *   设备端逐帧 audio_write。写入 20ms 需要等 DMA 腾出空位，
     *   一旦 WiFi 短暂卡顿（几十毫秒）供给就断，而 auto_clear=true
     *   会把"没数据"的地方填成静音，听感上就是一句话中间**顿一下**。
     *   341ms 的缓冲能吸收 Wi-Fi 的重传/漫游短暂抖动。
     *
     * 代价：
     *   - 内部 RAM 占用增加：16*512*4 = 32KB（TX）；RX 同理，共约 64KB。
     *     本工程有 PSRAM，内部 DRAM 余量足够（分区余量 29% 说的是 flash）。
     *   - 播放首包延迟从 106ms 变成约 341ms。对"按下说话→等结果→播报"
     *     这个流程来说完全可接受（前面 ASR+MT+TTS 已经花了 1~2 秒）。
     *   - 本地回放（短按）也会多等 341ms 才出声，仍属于可接受范围。 */
    chan_cfg.dma_desc_num  = 16;
    chan_cfg.dma_frame_num = 512;
    /* 没数据可发时自动补零：时钟一直跑，示波器好量，
     * 也不会因为来不及写而输出上一段的残留波形。 */
    chan_cfg.auto_clear    = true;

    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, &s_rx), TAG,
                        "i2s_new_channel failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = PIN_MCLK,
            .bclk = PIN_BCLK,
            .ws   = PIN_WS,
            .dout = PIN_DOUT,
            .din  = PIN_DIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false,
                              .ws_inv = false },
        },
    };
    /* MCLK 必须是采样率的 256 倍，否则 ES8388 的 DACFsRatio=256 对不上，
     * 表现为音调变快/变慢或干脆没声。 */
    std_cfg.clk_cfg.mclk_multiple = AUDIO_MCLK_MULTIPLE;

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG,
                        "i2s tx init failed");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &std_cfg), TAG,
                        "i2s rx init failed");

    /* ---- 4. 使能 TX：MCLK/BCLK/WS 立刻开始输出 ----
     * 此时 codec 已是从机且已解除静音、输出级已打开，DOUT 上是 0。
     * 所以时钟一起就能正常出声，且不会有爆音。 */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "i2s tx enable failed");

    /* RX 必须显式使能，否则 i2s_channel_read() 会返回 INVALID_STATE。
     * 全双工下 RX 的时钟来自 TX，所以要在 TX 之后使能。 */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "i2s rx enable failed");

    /* 先送几帧静音，确保数据线是确定的低电平，而不是悬空 */
    ESP_RETURN_ON_ERROR(audio_write_silence(80), TAG, "silence failed");

    s_inited = true;
    ESP_LOGI(TAG, "audio up (full duplex): %d Hz / %d bit / %d ch, "
             "codec slave, spk OFF", AUDIO_SAMPLE_RATE, AUDIO_BITS,
             AUDIO_CHANNELS);
    ESP_LOGI(TAG, "phone_ck=%d (%s)", gpio_get_level(PIN_PHONE_CK),
             gpio_get_level(PIN_PHONE_CK) ? "HEADPHONE" : "no headphone");
    audio_log_clocks();
    return ESP_OK;
}

esp_err_t audio_spk_enable(bool on)
{
    if (on == s_spk_on) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(gpio_set_level(PIN_SPK_EN,
                                       on ? SPK_LEVEL_ON : SPK_LEVEL_OFF),
                        TAG, "spk_en set failed");
    s_spk_on = on;
    ESP_LOGI(TAG, "speaker amp %s (IO42=%d)", on ? "ON" : "OFF",
             gpio_get_level(PIN_SPK_EN));
    return ESP_OK;
}

esp_err_t audio_read(void *pcm, size_t want_bytes, size_t *out_read,
                     uint32_t timeout_ms)
{
    if (s_rx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t got = 0;
    esp_err_t err = i2s_channel_read(s_rx, pcm, want_bytes, &got, timeout_ms);
    if (out_read != NULL) {
        *out_read = got;
    }
    /* 超时说明这一块暂时没数据，不算错误：让调用方按 got 处理即可。
     * 录音循环里靠它保持灵活（可以及时响应停止请求）。 */
    if (err == ESP_ERR_TIMEOUT) {
        return ESP_OK;
    }
    return err;
}

esp_err_t audio_write(const void *pcm, size_t bytes)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t *p = (const uint8_t *)pcm;
    size_t left = bytes;
    while (left > 0) {
        size_t n = left > CHUNK_BYTES ? CHUNK_BYTES : left;
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, p, n, &written,
                                          I2S_WRITE_TIMEOUT_MS);
        if (err != ESP_OK) {
            return err;
        }
        if (written == 0) {
            return ESP_FAIL;
        }
        p += written;
        left -= written;
    }
    return ESP_OK;
}

esp_err_t audio_write_silence(uint32_t ms)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    memset(s_buf, 0, sizeof(s_buf));
    uint32_t chunks = (ms + 99) / 100;
    for (uint32_t i = 0; i < chunks; i++) {
        ESP_RETURN_ON_ERROR(audio_write(s_buf, sizeof(s_buf)), TAG,
                            "silence write failed");
    }
    return ESP_OK;
}

esp_err_t audio_play_tone(uint32_t freq_hz, uint32_t ms, float amplitude)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (amplitude > 1.0f) {
        amplitude = 1.0f;
    }
    int16_t peak = (int16_t)(amplitude * 32767.0f);

    /* 相位累加器：跨块连续，避免每块边界出现相位跳变（会听到"咔"声） */
    double phase = 0.0;
    double phase_step = 2.0 * M_PI * (double)freq_hz / (double)AUDIO_SAMPLE_RATE;

    uint32_t total_frames = AUDIO_SAMPLE_RATE / 1000 * ms;
    uint32_t done = 0;
    while (done < total_frames) {
        uint32_t frames = total_frames - done;
        if (frames > CHUNK_FRAMES) {
            frames = CHUNK_FRAMES;
        }
        for (uint32_t i = 0; i < frames; i++) {
            int16_t v = (int16_t)(peak * sin(phase));
            phase += phase_step;
            if (phase >= 2.0 * M_PI) {
                phase -= 2.0 * M_PI;
            }
            s_buf[i * 2]     = v;   /* 左 */
            s_buf[i * 2 + 1] = v;   /* 右 */
        }
        ESP_RETURN_ON_ERROR(audio_write(s_buf, frames * AUDIO_FRAME_BYTES), TAG,
                            "tone write failed");
        done += frames;
    }
    return ESP_OK;
}

void audio_log_clocks(void)
{
    if (s_tx == NULL) {
        return;
    }
    i2s_chan_info_t info = {0};
    if (i2s_channel_get_info(s_tx, &info) != ESP_OK) {
        return;
    }
    ESP_LOGI(TAG, "clocks (driver report): MCLK=%.3f MHz  BCLK=%u Hz  "
             "SCLK=%.3f MHz", info.mclk_hz / 1e6, (unsigned)info.bclk_hz,
             info.sclk_hz / 1e6);
    ESP_LOGI(TAG, "clocks (expected):      MCLK=%.3f MHz  BCLK=%u Hz  "
             "WS=%d Hz", (AUDIO_SAMPLE_RATE * AUDIO_MCLK_MULTIPLE) / 1e6,
             (unsigned)(AUDIO_SAMPLE_RATE * AUDIO_BITS * AUDIO_CHANNELS),
             AUDIO_SAMPLE_RATE);
}
