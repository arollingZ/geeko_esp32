/*
 * volume.h —— 音量控制（VOL_UP1 / VOL_DN1 按键）
 *
 * 职责：
 *   1. 维护当前音量档位（dB），并写入 ES8388
 *   2. 持久化到 NVS，掉电后恢复上次档位
 *   3. 轮询两个音量键：短按跳一档，按住连续调节
 *
 * 为什么单独一个任务而不是塞进 button.c：
 *   音量键与 BOOT 的语义完全不同（BOOT 是长按/短按的状态机，
 *   音量键是"即时响应 + 连发"）。混在一起会让那个已经很清楚的
 *   状态机变得难读。分开后各自逻辑独立，共用的是同样的轮询思路。
 *
 * 与音频通路的并发：
 *   ES8388 是 I2C 设备。实测 I2S 时钟运行后 I2C 偶发 timeout，
 *   所以调音量时如果失败，不重试、不报错刷屏，只打一条警告——
 *   用户按键时喇叭可能正在响，这一次没生效比刷满日志更可接受。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化音量模块并启动按键扫描任务。
 *
 * 会从 NVS 读取上次保存的音量并立即应用。功能被
 * APP_ENABLE_VOLUME_KEYS=0 屏蔽时返回 ESP_ERR_NOT_SUPPORTED。
 */
esp_err_t volume_init(void);

/* 当前音量（dB，-60~0）。供 UI 显示用，无锁读取。 */
int volume_get_db(void);

/* 增减一档（正数加、负数减），会被夹到 [VOL_MIN_DB, VOL_MAX_DB] */
void volume_step(int delta_db);

/* 设置到指定值（同样会被夹紧） */
void volume_set_db(int db);

#ifdef __cplusplus
}
#endif
