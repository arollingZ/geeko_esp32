/*
 * mode.h —— 设备工作模式管理
 *
 * 设备端只负责"采集声音 + 播放声音"，具体做什么处理由服务端按
 * utt_start 里的 mode 字段决定。设备端这边要维护的只有：
 *   1. 当前是哪个模式（本模块）
 *   2. 这个模式叫什么名字（ws_protocol.c 的名字表）
 *
 * 新增一个模式要做的事（全部就这些）：
 *   - ws_protocol.h 的 ws_mode_t 加一项
 *   - ws_protocol.c 的 k_modes[] 加一行显示名与协议名
 *   - 服务端 protocol.py 的 ServiceMode 加一项 + pipeline 注册 handler
 * 设备端其余代码（按键、UI、上传）一行都不用改。
 */
#pragma once

#include "ws_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 当前模式。默认翻译。 */
ws_mode_t mode_get(void);

/* 切到下一个模式（循环），返回切换后的模式。 */
ws_mode_t mode_next(void);

/* 直接设置（越界会被夹到合法范围）。 */
void mode_set(ws_mode_t mode);

#ifdef __cplusplus
}
#endif
