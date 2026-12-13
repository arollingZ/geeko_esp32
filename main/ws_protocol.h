/*
 * ws_protocol.h —— 语音网关 WebSocket 协议（设备侧）
 *
 * 与服务端 geeko_server/app/gateway/protocol.py 一一对应，改一边必须改另一边。
 *
 * 帧类型
 *   - 文本帧：UTF-8 JSON，控制与文本结果
 *   - 二进制帧：裸 PCM s16le / 24kHz / 单声道，20ms = 960 字节
 *
 * 为什么用裸 PCM 而不是 Opus/MP3：48 KB/s 在 WiFi 下完全够用，
 * 省掉编解码库能让设备端代码简单很多（服务端负责所有格式转换）。
 *
 * 时序约定（重要）
 *   asr 先到、mt 次之、音频最后。收到 asr 就应该立刻上屏，
 *   这是让用户"松手后约 1 秒看到反馈"的关键。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 音频约定，必须与服务端 SAMPLE_RATE / FRAME_MS 一致 */
#define WS_AUDIO_RATE        24000
#define WS_AUDIO_CHANNELS    1
#define WS_FRAME_MS          20
#define WS_FRAME_BYTES       (WS_AUDIO_RATE * WS_FRAME_MS / 1000 * 2)  /* 960 */

/* 协议版本 */
#define WS_PROTO_VERSION     1

/* 字段长度上限（服务端也按这个截断，超了会被拒） */
#define WS_MAX_TEXT_LEN      512
#define WS_MAX_LANG_LEN      8
#define WS_MAX_VOICE_LEN     32
#define WS_MAX_MODE_LEN      16

/*
 * 服务模式（设备端的工作模式）。
 *
 * 设备端把"要做什么处理"交给服务端决定，自己只负责采集和播放。
 * 这样新增功能时，设备端只需要：
 *   1. 在这个枚举里加一项
 *   2. 在 mode.c 的名字表里加一行显示名
 * 其余（实际处理逻辑）全在服务端，设备端不用改一行代码。
 *
 * 取值字符串必须与服务端 mode 枚举完全一致，改一边就要改另一边。
 */
typedef enum {
    WS_MODE_TRANSLATE = 0,   /* 翻译：识别 -> 翻译 -> 合成 */
    WS_MODE_CHAT,            /* AI 聊天：识别 -> 对话 -> 合成 */
    WS_MODE_COUNT,           /* 哨兵，用于取模式总数 */
} ws_mode_t;

/* 服务端消息类型 */
typedef enum {
    WS_EVT_NONE = 0,
    WS_EVT_HELLO_OK,     /* 握手完成 */
    WS_EVT_ASR,          /* 识别文本（先到，应立刻上屏） */
    WS_EVT_MT,           /* 译文 */
    WS_EVT_TTS_BEGIN,    /* 音频流开始，后面连续来二进制帧 */
    WS_EVT_TTS_END,      /* 音频流结束 */
    WS_EVT_ERR,          /* 服务端错误，带 code */
    WS_EVT_PONG,
} ws_event_type_t;

/* 错误码（与服务端 ErrorCode 一致） */
typedef enum {
    WS_ERR_NONE = 0,
    WS_ERR_ASR_EMPTY,    /* 没听清 */
    WS_ERR_ASR_FAIL,     /* 识别失败 */
    WS_ERR_MT_FAIL,      /* 翻译失败（原文仍有效） */
    WS_ERR_TTS_FAIL,     /* 合成失败（文本仍有效） */
    WS_ERR_BUSY,         /* 上一句还在处理 */
    WS_ERR_BAD_PROTO,    /* 协议错误 */
    WS_ERR_TOO_LONG,     /* 录音超长 */
    WS_ERR_INTERNAL,     /* 其他内部错误 */
    WS_ERR_UNKNOWN,
} ws_error_t;

/* 解析后的一条服务端事件 */
typedef struct {
    ws_event_type_t type;
    int             id;          /* 对应 utt_start 的 id；无关消息为 -1 */
    char            text[WS_MAX_TEXT_LEN + 1];   /* asr / mt 的文本 */
    char            lang[WS_MAX_LANG_LEN + 1];   /* asr 的语言 */
    char            from[WS_MAX_LANG_LEN + 1];   /* mt 的源语言 */
    char            to[WS_MAX_LANG_LEN + 1];     /* mt 的目标语言 */
    ws_error_t      code;        /* WS_EVT_ERR 时的错误码 */
    char            msg[128];    /* 错误描述、原始错误码字符串 */
    int             bytes;       /* tts_begin/tts_end 的字节数 */
} ws_event_t;

/*
 * 解析一条文本帧。
 *
 * 成功返回 ESP_OK 并填充 evt；JSON 不合法或字段缺失返回 ESP_ERR_INVALID_ARG。
 *
 * 为什么不用 cJSON：服务端特意把协议设计成"扁平、只一层嵌套、键名短"，
 * 手写解析比引入 cJSON 省 10KB flash。但只适用于这种受控格式，
 * 不要拿它解析任意 JSON。
 */
esp_err_t ws_parse_event(const char *json, size_t len, ws_event_t *evt);

/* 生成请求帧（写入 buf，返回长度；buf 不够返回 0） */
size_t ws_build_hello(char *buf, size_t cap, const char *device_id);

/*
 * utt_start 带 mode：告诉服务端这一轮要做什么处理。
 * mode_str 取 ws_mode_name() 的返回值。
 */
size_t ws_build_utt_start(char *buf, size_t cap, int id, const char *from,
                          const char *to, const char *voice,
                          const char *mode_str);
size_t ws_build_utt_end(char *buf, size_t cap, int id);
size_t ws_build_abort(char *buf, size_t cap, int id);
size_t ws_build_ping(char *buf, size_t cap);

/* 模式枚举 <-> 协议字符串（"translate" / "chat"） */
const char *ws_mode_name(ws_mode_t mode);
ws_mode_t   ws_mode_next(ws_mode_t mode);

/* 模式枚举 -> 屏幕上显示的短名（ASCII，不超过 8 字符，便于放进第一行） */
const char *ws_mode_label(ws_mode_t mode);

/* 错误码字符串 -> 枚举（未知返回 WS_ERR_UNKNOWN） */
ws_error_t ws_error_from_str(const char *s);

/* 错误码枚举 -> 给用户看的中文提示（ASCII，屏幕字体只有 ASCII） */
const char *ws_error_hint(ws_error_t code);

#ifdef __cplusplus
}
#endif
