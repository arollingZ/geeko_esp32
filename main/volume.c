/*
 * volume.c —— 音量控制实现
 *
 * 设计要点：
 *
 * 1. 按键是"低有效 + 内部上拉"
 *    板上 VOL_UP1/VOL_DN1 一端接 GPIO、另一端接 GND，按下为低。
 *    ESP32-S3 的内部上拉约 45kΩ，够用，不需要外部电阻。
 *
 * 2. 两阶段响应
 *    按下立刻生效（用户感觉"按了就响"），按住 500ms 后开始连发
 *    （每 200ms 一档），方便从最大值快速调到最小。
 *    这个"先等 500ms 再连发"是键盘/遥控器的通用做法：
 *    否则轻轻一按就会跳好几档。
 *
 * 3. NVS 持久化
 *    每次变化后写 NVS。用单独的 namespace 和 key，不与 WiFi 凭据混。
 *    写入失败不影响本次生效，只是下次开机回到默认值。
 */
#include "volume.h"

#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "feature_config.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "volume";

#if !APP_ENABLE_VOLUME_KEYS

esp_err_t volume_init(void) { return ESP_ERR_NOT_SUPPORTED; }
int  volume_get_db(void) { return 0; }
void volume_step(int delta_db) { (void)delta_db; }
void volume_set_db(int db) { (void)db; }

#else

#include "es8388.h"

#define VOL_NVS_NAMESPACE  "geeko_vol"
#define VOL_NVS_KEY        "level_db"

#define VOL_POLL_MS        10
#define VOL_TASK_STACK     2560
#define VOL_TASK_PRIO      3

/* 当前音量。volatile 是因为 UI 任务会读、音量任务会写，
 * 单字节读写本身就是原子的，不需要临界区。 */
static volatile int s_volume_db = VOL_DEFAULT_DB;
static bool s_inited = false;

/* ==================== 应用音量 ==================== */

static void apply_volume(int db, bool persist)
{
    if (db > VOL_MAX_DB) db = VOL_MAX_DB;
    if (db < VOL_MIN_DB) db = VOL_MIN_DB;

    s_volume_db = db;

    esp_err_t err = es8388_set_volume_db((int8_t)db);
    if (err != ESP_OK) {
        /* I2S 运行期间 I2C 偶发 timeout。不重试、不刷屏——
         * 用户再按一次即可。 */
        ESP_LOGW(TAG, "set volume %d dB failed: %s (i2c busy?)", db,
                 esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "volume %d dB (%.0f%%)", db,
                 (db - VOL_MIN_DB) * 100.0f / (VOL_MAX_DB - VOL_MIN_DB));
    }

    if (!persist) {
        return;
    }

    nvs_handle_t h;
    if (nvs_open(VOL_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, VOL_NVS_KEY, db);
        nvs_commit(h);
        nvs_close(h);
    }
}

int volume_get_db(void) { return s_volume_db; }

void volume_step(int delta_db)
{
    apply_volume(s_volume_db + delta_db, true);
}

void volume_set_db(int db)
{
    apply_volume(db, true);
}

/* ==================== 按键 ==================== */

/* 一个按键的状态机。两个键用同样的结构，只是方向和 GPIO 不同。 */
typedef struct {
    gpio_num_t gpio;
    int        step;          /* +VOL_STEP_DB / -VOL_STEP_DB */
    bool       pressed;       /* 上一次的采样值 */
    TickType_t press_tick;    /* 按下时刻 */
    TickType_t last_repeat;   /* 上次连发的时刻 */
    bool       repeating;     /* 是否已进入连发阶段 */
} vol_key_t;

static void key_poll(vol_key_t *k)
{
    const bool down = (gpio_get_level(k->gpio) == 0);   /* 低有效 */
    const TickType_t now = xTaskGetTickCount();

    if (down && !k->pressed) {
        /* 按下沿：立刻生效 */
        k->pressed     = true;
        k->press_tick  = now;
        k->last_repeat = now;
        k->repeating   = false;
        volume_step(k->step);
        return;
    }

    if (!down) {
        k->pressed   = false;
        k->repeating = false;
        return;
    }

    /* 按住中：先等 VOL_REPEAT_DELAY_MS，之后每 VOL_REPEAT_MS 跳一档 */
    const uint32_t held_ms =
        (uint32_t)((now - k->press_tick) * portTICK_PERIOD_MS);

    if (!k->repeating) {
        if (held_ms >= VOL_REPEAT_DELAY_MS) {
            k->repeating   = true;
            k->last_repeat = now;
            volume_step(k->step);
        }
        return;
    }

    if ((uint32_t)((now - k->last_repeat) * portTICK_PERIOD_MS) >=
        VOL_REPEAT_MS) {
        k->last_repeat = now;
        /* 已到端点就不再重复写：避免按住不放时反复打日志、
         * 也避免无意义地写 NVS。 */
        const int next = s_volume_db + k->step;
        if (next > VOL_MAX_DB || next < VOL_MIN_DB) {
            return;
        }
        volume_step(k->step);
    }
}

static void volume_task(void *arg)
{
    (void)arg;

    vol_key_t up = {
        .gpio = (gpio_num_t)VOL_UP_GPIO,
        .step = VOL_STEP_DB,
    };
    vol_key_t dn = {
        .gpio = (gpio_num_t)VOL_DN_GPIO,
        .step = -VOL_STEP_DB,
    };
    /* 起始状态按"当前未按下"处理。如果上电时正好按着，
     * 第一次轮询会当作按下沿触发一次——对音量键无伤大雅。 */
    up.pressed = dn.pressed = false;

    ESP_LOGI(TAG, "volume keys ready: UP=IO%d DN=IO%d, step %d dB, range %d~%d dB",
             VOL_UP_GPIO, VOL_DN_GPIO, VOL_STEP_DB, VOL_MIN_DB, VOL_MAX_DB);

    while (true) {
        key_poll(&up);
        key_poll(&dn);
        vTaskDelay(pdMS_TO_TICKS(VOL_POLL_MS));
    }
}

/* ==================== 初始化 ==================== */

esp_err_t volume_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    /* 两个键都是输入 + 上拉 */
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << VOL_UP_GPIO) | (1ULL << VOL_DN_GPIO),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "gpio config failed");

    /* 从 NVS 恢复上次音量。没有记录时用默认值。
     *
     * 默认用 -18dB 而不是最大：满音量在小房间里很吵，而且
     * 调试时常会听到削顶。刚烧完新固件第一次开机给个温和的起点，
     * 用户按 + 键就能往上调。
     *
     * 注意：这里调 es8388_set_volume_db() 访问 I2C。如果音频通路
     * 还没初始化，I2C 总线可能还没起来，会失败——这没关系，
     * audio_init() 之后会重新应用一次。 */
    int db = VOL_DEFAULT_DB;
    nvs_handle_t h;
    if (nvs_open(VOL_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = VOL_DEFAULT_DB;
        if (nvs_get_i32(h, VOL_NVS_KEY, &v) == ESP_OK) {
            db = (int)v;
        }
        nvs_close(h);
    }
    if (db > VOL_MAX_DB) db = VOL_MAX_DB;
    if (db < VOL_MIN_DB) db = VOL_MIN_DB;

    /* 修掉历史遗留的"过低"记录。
     *
     * 背景：2026-12-12 的第一版音量实现同时下调数字和模拟两级音量，
     * 实际衰减是标称值的 ~1.5 倍，用户在 -60dB 档位听到的是 -90dB
     * （等于完全静音）。改完映射后，NVS 里可能还存着那个 -60。
     * 如果直接沿用，用户会以为"新固件还是没声音"。
     *
     * 这里不强擦 NVS（那样会连 WiFi 凭据一起丢），而是把过低的旧值
     * 抬到听感合理的下限：只要存的值低于 VOL_MIN_AUDIBLE_DB，
     * 就当作"上次是被旧算法压垮的"，重置成默认音量。
     *
     * -40dB 这个阈值的依据：低于它的音量在正常房间环境里已经很难听清，
     * 不像是用户有意调节的结果，更像是旧 bug 的产物。 */
    if (db < VOL_MIN_AUDIBLE_DB) {
        ESP_LOGW(TAG, "stored volume %d dB looks bogus (old mapping bug), "
                 "resetting to default %d dB", db, VOL_DEFAULT_DB);
        db = VOL_DEFAULT_DB;
    }

    ESP_LOGI(TAG, "restored volume %d dB from NVS", db);
    apply_volume(db, false);   /* 不重复写回 NVS */

    if (xTaskCreate(volume_task, "volume", VOL_TASK_STACK, NULL, VOL_TASK_PRIO,
                    NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_FAIL;
    }

    s_inited = true;
    return ESP_OK;
}

#endif /* APP_ENABLE_VOLUME_KEYS */
