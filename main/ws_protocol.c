/*
 * ws_protocol.c —— 协议解析与生成实现
 *
 * 手写 JSON 解析的边界（务必遵守）：
 *   只处理服务端实际会发的形状——扁平对象、键是短 ASCII、值是字符串/数字/布尔。
 *   遇到嵌套对象会跳过、遇到数组会跳过，不会崩但也不会解析内容。
 *   这不是通用 JSON 库，别拿去解析别处的数据。
 *
 * 为什么值得手写：省掉 cJSON 约 10KB flash 和一份外部依赖，
 * 而这个协议格式完全由我们自己控制（服务端 OutMsg 基类保证了字段名稳定）。
 */
#include "ws_protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "ws_proto";

/* ==================== 微型 JSON 扫描 ==================== */

/* 在 [p, end) 里跳过空白 */
static const char *skip_ws(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
        p++;
    }
    return p;
}

/*
 * 找键 key 对应的值起始位置，返回值指针，找不到返回 NULL。
 * 只做顶层扫描：正确处理字符串里的转义，跳过嵌套结构。
 */
static const char *find_value(const char *json, const char *end, const char *key)
{
    const size_t klen = strlen(key);
    const char  *p = skip_ws(json, end);

    if (p < end && *p == '{') {
        p++;
    }

    while (p < end) {
        p = skip_ws(p, end);

        /* 期待一个键（可能已经是对象结尾） */
        if (p >= end || *p == '}') {
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '"') {
            /* 结构不符预期，放弃（宁可解析失败也不越界乱走） */
            return NULL;
        }

        /* 读键 */
        p++;
        const char *kstart = p;
        while (p < end && *p != '"') {
            if (*p == '\\' && p + 1 < end) {
                p++;    /* 跳过转义字符 */
            }
            p++;
        }
        const size_t this_klen = (size_t)(p - kstart);
        if (p < end) {
            p++;    /* 跳过收尾引号 */
        }

        p = skip_ws(p, end);
        if (p >= end || *p != ':') {
            return NULL;
        }
        p++;
        p = skip_ws(p, end);

        const bool hit = (this_klen == klen) &&
                         (strncmp(kstart, key, klen) == 0);
        if (hit) {
            return p;
        }

        /* 跳过这个值：字符串跳到收尾引号，对象/数组按括号配对跳，其他跳到逗号 */
        if (p < end && *p == '"') {
            p++;
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) {
                    p++;
                }
                p++;
            }
            if (p < end) {
                p++;
            }
        } else if (p < end && (*p == '{' || *p == '[')) {
            const char open = *p;
            const char close = (open == '{') ? '}' : ']';
            int depth = 0;
            while (p < end) {
                if (*p == '"') {
                    p++;
                    while (p < end && *p != '"') {
                        if (*p == '\\' && p + 1 < end) {
                            p++;
                        }
                        p++;
                    }
                } else if (*p == open) {
                    depth++;
                } else if (*p == close) {
                    if (--depth == 0) {
                        p++;
                        break;
                    }
                }
                p++;
            }
        } else {
            while (p < end && *p != ',' && *p != '}') {
                p++;
            }
        }
    }
    return NULL;
}

/* 提取字符串值（处理常见转义），out 保证以 '\0' 结尾 */
static bool get_string(const char *json, const char *end, const char *key,
                       char *out, size_t cap)
{
    const char *v = find_value(json, end, key);
    if (v == NULL || v >= end || *v != '"') {
        return false;
    }
    v++;
    size_t n = 0;
    while (v < end && *v != '"') {
        char c = *v;
        if (c == '\\' && v + 1 < end) {
            v++;
            switch (*v) {
            case 'n':  c = '\n'; break;
            case 't':  c = '\t'; break;
            case 'r':  c = '\r'; break;
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'u':
                /* 服务端文本可能含中文（\uXXXX）。设备字体只有 ASCII，
                 * 这里用 '?' 占位，避免把半个 UTF-8 序列写进缓冲区。
                 * 等以后做中文点阵再改成真正的解码。 */
                c = '?';
                for (int i = 0; i < 4 && v + 1 < end; i++) {
                    v++;
                }
                break;
            default:   c = *v;   break;
            }
        }
        if (n + 1 < cap) {
            out[n++] = c;
        }
        v++;
    }
    out[n] = '\0';
    return true;
}

/* 提取整数值 */
static bool get_int(const char *json, const char *end, const char *key, int *out)
{
    const char *v = find_value(json, end, key);
    if (v == NULL || v >= end) {
        return false;
    }
    char  tmp[16];
    size_t n = 0;
    while (v < end && n + 1 < sizeof(tmp) &&
           ((*v >= '0' && *v <= '9') || *v == '-' || *v == '+')) {
        tmp[n++] = *v++;
    }
    tmp[n] = '\0';
    if (n == 0) {
        return false;
    }
    *out = atoi(tmp);
    return true;
}

/* ==================== 对外：解析 ==================== */

ws_error_t ws_error_from_str(const char *s)
{
    if (s == NULL) return WS_ERR_UNKNOWN;
    if (strcmp(s, "asr_empty") == 0) return WS_ERR_ASR_EMPTY;
    if (strcmp(s, "asr_fail") == 0)  return WS_ERR_ASR_FAIL;
    if (strcmp(s, "mt_fail") == 0)   return WS_ERR_MT_FAIL;
    if (strcmp(s, "tts_fail") == 0)  return WS_ERR_TTS_FAIL;
    if (strcmp(s, "busy") == 0)      return WS_ERR_BUSY;
    if (strcmp(s, "bad_proto") == 0) return WS_ERR_BAD_PROTO;
    if (strcmp(s, "too_long") == 0)  return WS_ERR_TOO_LONG;
    if (strcmp(s, "internal") == 0)  return WS_ERR_INTERNAL;
    return WS_ERR_UNKNOWN;
}

const char *ws_error_hint(ws_error_t code)
{
    switch (code) {
    case WS_ERR_ASR_EMPTY: return "NO SPEECH";
    case WS_ERR_ASR_FAIL:  return "ASR FAILED";
    case WS_ERR_MT_FAIL:   return "TRANSLATE FAILED";
    case WS_ERR_TTS_FAIL:  return "TTS FAILED";
    case WS_ERR_BUSY:      return "BUSY";
    case WS_ERR_BAD_PROTO: return "PROTOCOL ERROR";
    case WS_ERR_TOO_LONG:  return "TOO LONG";
    case WS_ERR_INTERNAL:  return "SERVER ERROR";
    default:               return "UNKNOWN ERROR";
    }
}

esp_err_t ws_parse_event(const char *json, size_t len, ws_event_t *evt)
{
    if (json == NULL || evt == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(evt, 0, sizeof(*evt));
    evt->type = WS_EVT_NONE;
    evt->id   = -1;

    const char *end = json + len;

    char t[16];
    if (!get_string(json, end, "t", t, sizeof(t))) {
        ESP_LOGW(TAG, "message without type field");
        return ESP_ERR_INVALID_ARG;
    }

    /* id 大多数消息都有，先取出来 */
    int id = -1;
    get_int(json, end, "id", &id);

    if (strcmp(t, "hello_ok") == 0) {
        evt->type = WS_EVT_HELLO_OK;
        /* ver 目前不用，但留个校验位，将来协议升级可以在这里拒绝 */
        int ver = 0;
        if (get_int(json, end, "ver", &ver) && ver != WS_PROTO_VERSION) {
            ESP_LOGW(TAG, "server protocol v%d, expected v%d", ver,
                     WS_PROTO_VERSION);
        }
        return ESP_OK;
    }

    if (strcmp(t, "asr") == 0) {
        evt->type = WS_EVT_ASR;
        evt->id   = id;
        get_string(json, end, "text", evt->text, sizeof(evt->text));
        get_string(json, end, "lang", evt->lang, sizeof(evt->lang));
        return ESP_OK;
    }

    if (strcmp(t, "mt") == 0) {
        evt->type = WS_EVT_MT;
        evt->id   = id;
        get_string(json, end, "text", evt->text, sizeof(evt->text));
        /* 服务端用 "from" 作为对外字段名（serialization_alias） */
        get_string(json, end, "from", evt->from, sizeof(evt->from));
        get_string(json, end, "to", evt->to, sizeof(evt->to));
        return ESP_OK;
    }

    if (strcmp(t, "tts_begin") == 0) {
        evt->type = WS_EVT_TTS_BEGIN;
        evt->id   = id;
        get_int(json, end, "bytes", &evt->bytes);
        return ESP_OK;
    }

    if (strcmp(t, "tts_end") == 0) {
        evt->type = WS_EVT_TTS_END;
        evt->id   = id;
        get_int(json, end, "bytes", &evt->bytes);
        return ESP_OK;
    }

    if (strcmp(t, "err") == 0) {
        evt->type = WS_EVT_ERR;
        evt->id   = id;
        char code[24] = "";
        get_string(json, end, "code", code, sizeof(code));
        evt->code = ws_error_from_str(code);
        if (evt->code == WS_ERR_UNKNOWN && code[0] != '\0') {
            /* 保留原始字符串，方便对照服务端版本差异 */
            snprintf(evt->msg, sizeof(evt->msg), "%s", code);
            return ESP_OK;
        }
        get_string(json, end, "msg", evt->msg, sizeof(evt->msg));
        return ESP_OK;
    }

    if (strcmp(t, "pong") == 0) {
        evt->type = WS_EVT_PONG;
        return ESP_OK;
    }

    ESP_LOGW(TAG, "unknown message type: %s", t);
    return ESP_ERR_NOT_FOUND;
}

/* ==================== 对外：生成 ==================== */

/* 统一在这里做长度判断，调用点不用重复写 */
static size_t finish(char *buf, size_t cap, int n)
{
    if (n < 0 || (size_t)n >= cap) {
        return 0;
    }
    return (size_t)n;
}

size_t ws_build_hello(char *buf, size_t cap, const char *device_id)
{
    int n = snprintf(buf, cap,
                     "{\"t\":\"hello\",\"ver\":%d,\"dev\":\"%s\","
                     "\"au\":{\"rate\":%d,\"ch\":%d,\"bits\":16}}",
                     WS_PROTO_VERSION, device_id ? device_id : "esp32",
                     WS_AUDIO_RATE, WS_AUDIO_CHANNELS);
    return finish(buf, cap, n);
}

size_t ws_build_utt_start(char *buf, size_t cap, int id, const char *from,
                          const char *to, const char *voice,
                          const char *mode_str)
{
    const char *m = (mode_str != NULL && mode_str[0] != '\0')
                        ? mode_str : "translate";
    int n;
    /* voice 为空时整个字段省掉，省带宽（服务端 voice 是 Optional） */
    if (voice != NULL && voice[0] != '\0') {
        n = snprintf(buf, cap,
                     "{\"t\":\"utt_start\",\"id\":%d,\"mode\":\"%s\","
                     "\"from\":\"%s\",\"to\":\"%s\",\"voice\":\"%s\"}",
                     id, m, from ? from : "auto", to ? to : "en", voice);
    } else {
        n = snprintf(buf, cap,
                     "{\"t\":\"utt_start\",\"id\":%d,\"mode\":\"%s\","
                     "\"from\":\"%s\",\"to\":\"%s\"}",
                     id, m, from ? from : "auto", to ? to : "en");
    }
    return finish(buf, cap, n);
}

/* ==================== 模式 ==================== */

/* 名字表。顺序必须与 ws_mode_t 的枚举顺序一致。
 * 新增模式时只改这两处：枚举定义（.h）+ 这里的表。 */
static const struct {
    const char *proto;    /* 发给服务端的字符串 */
    const char *label;    /* 屏幕上显示的短名 */
} k_modes[WS_MODE_COUNT] = {
    [WS_MODE_TRANSLATE] = { "translate", "TRANSLATE" },
    [WS_MODE_CHAT]      = { "chat",      "AI CHAT"   },
};

const char *ws_mode_name(ws_mode_t mode)
{
    if ((int)mode < 0 || mode >= WS_MODE_COUNT) {
        return k_modes[WS_MODE_TRANSLATE].proto;
    }
    return k_modes[mode].proto;
}

const char *ws_mode_label(ws_mode_t mode)
{
    if ((int)mode < 0 || mode >= WS_MODE_COUNT) {
        return k_modes[WS_MODE_TRANSLATE].label;
    }
    return k_modes[mode].label;
}

ws_mode_t ws_mode_next(ws_mode_t mode)
{
    int n = ((int)mode + 1) % WS_MODE_COUNT;
    return (ws_mode_t)n;
}

size_t ws_build_utt_end(char *buf, size_t cap, int id)
{
    int n = snprintf(buf, cap, "{\"t\":\"utt_end\",\"id\":%d}", id);
    return finish(buf, cap, n);
}

size_t ws_build_abort(char *buf, size_t cap, int id)
{
    int n = snprintf(buf, cap, "{\"t\":\"abort\",\"id\":%d}", id);
    return finish(buf, cap, n);
}

size_t ws_build_ping(char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "{\"t\":\"ping\"}");
    return finish(buf, cap, n);
}
