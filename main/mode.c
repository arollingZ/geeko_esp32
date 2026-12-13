/*
 * mode.c —— 当前工作模式的保存与切换
 *
 * 为什么单独一个文件而不是塞进 ws_client.c：
 *   模式是"用户意图"，同时被三个地方读取——UI 显示、按键切换、
 *   上传时填进 utt_start。放在独立模块里，谁都能读，
 *   也不依赖 ws_client 的连接状态。
 */
#include "mode.h"

#include "esp_log.h"

static const char *TAG = "mode";

/* 当前模式。只在按键任务里写、UI 任务里读，
 * 枚举值读写本身是原子的，不需要临界区。 */
static volatile ws_mode_t s_mode = WS_MODE_TRANSLATE;

ws_mode_t mode_get(void)
{
    return s_mode;
}

ws_mode_t mode_next(void)
{
    /* 用 ws_protocol.c 的 ws_mode_next() 而不是自己算，
     * 保证"循环切换"的规则只有一处实现。 */
    s_mode = ws_mode_next(s_mode);
    ESP_LOGI(TAG, "mode -> %s (%s)",
             ws_mode_label(s_mode), ws_mode_name(s_mode));
    return s_mode;
}

void mode_set(ws_mode_t mode)
{
    if ((int)mode < 0 || mode >= WS_MODE_COUNT) {
        return;
    }
    s_mode = mode;
}
