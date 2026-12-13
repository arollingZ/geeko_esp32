/*
 * ws_client.h —— 语音网关 WebSocket 客户端
 *
 * 职责：维护一条到服务端的 WebSocket 连接，把设备录到的 PCM 送上去，
 * 把识别/翻译结果和合成音频收回来。
 *
 * 线程模型
 *   内部只有一个任务（ws_client 任务）。所有调用都是"投递命令后立即返回"，
 *   真正的收发在那个任务里做。这样按钮任务、录音任务、UI 任务都不会被
 *   网络阻塞——WiFi 卡住时最多是对话没反应，不应把界面也拖死。
 *
 *   接收用 poll() 带 50ms 超时，所以"要不要发音频"这种判断不会因为
 *   一直阻塞在 recv 上而失灵。
 *
 * 连接策略
 *   开机即尝试连接，失败按 3s / 5s / 10s / 30s 退避重试。断线后自动重连，
 *   不需要用户干预。WiFi 尚未连上时先等着，不发徒劳的 connect。
 *
 * 发送节奏
 *   录音缓冲里攒到 20ms（960 字节）就发一帧，与服务端的帧长约定对齐。
 *   真实速率发送（不猛灌），否则服务端会因为短时间灌进来一大段而判超长。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 连接状态，供 UI 显示 */
typedef enum {
    WS_STATE_DISABLED = 0,   /* 功能未启用 */
    WS_STATE_WAIT_WIFI,      /* 等 WiFi 就绪 */
    WS_STATE_CONNECTING,     /* 正在建立连接/握手 */
    WS_STATE_READY,          /* 已握手，可以对话 */
    WS_STATE_ERROR,          /* 连接失败，正在退避重试 */
} ws_state_t;

/* 一轮对话的进度 */
typedef enum {
    WS_DIALOG_IDLE = 0,
    WS_DIALOG_PENDING,       /* 已松手，等录音任务收尾（含后处理） */
    WS_DIALOG_UPLOADING,     /* 正在发录音 */
    WS_DIALOG_WAITING,       /* 录音发完，等服务端结果 */
} ws_dialog_t;

/**
 * @brief 启动 WS 客户端任务（需先 wifi_mgr_init 且音频已初始化）
 */
esp_err_t ws_client_init(void);

/* 以下投递命令，立即返回 */
esp_err_t ws_client_upload_start(void);
esp_err_t ws_client_upload_stop(void);
esp_err_t ws_client_abort(void);

/* 状态查询（UI 轮询用，无锁读取） */
ws_state_t  ws_client_state(void);
ws_dialog_t ws_client_dialog(void);

/* 最近一次识别原文（ASCII 化后的，供屏幕显示；未收到时为 "--"） */
const char *ws_client_last_asr(void);

/* 最近一次译文（ASCII 化后） */
const char *ws_client_last_mt(void);

/* 最近一条错误提示（已转成给用户看的短句；无错误时返回 NULL） */
const char *ws_client_last_error(void);

/* 清掉错误提示（UI 显示过之后调用） */
void ws_client_clear_error(void);

/* 本机连接的服务端地址，用于开机日志确认配置 */
const char *ws_client_url(void);

#ifdef __cplusplus
}
#endif
