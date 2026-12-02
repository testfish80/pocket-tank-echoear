/* danmaku.c - 弹幕接入层（EchoEar 移植）
 *
 * 设计见 DESIGN.md。P4 大屏（HOSTED radio）不编本文件。
 *
 * 移植说明：httpd_ws_* / esp_mqtt_client_* / cJSON 的写法来自 IDF 5.4 公开
 * 文档（上游全仓零引用）；以本工程在 ESP-IDF 5.4.1 上的构建为准。
 * MQTT 默认不编译（danmaku.c 里 DANMAKU_MQTT 未定义时 mqtt_start() 是空函数）。
 * 本文件假设 wifi_keep 已把 radio 带起来、且 httpd 由 danmaku_start_server()
 * 在 GOT_IP 后启动；STA 未连时 httpd_start 也能成功（绑 0.0.0.0），
 * 只是没人能连进来——这是可以接受的，见 danmaku_start_server() 注释。
 */
#ifndef CONFIG_POCKET_TANK_RADIO_HOSTED

#include "danmaku.h"
#include "progression.h"
#include "octopus.h"
#include "backgrounds.h"
#include "wifi_keep.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "danmaku";

/* 前置声明：MQTT 段在文件后部定义，cfg_set_mqtt 先用到 */
void danmaku_mqtt_restart(void);

#define DANMAKU_NVS_NS   "danmaku"
#define DANMAKU_TOKEN_MAX 63
#define DANMAKU_MQTT_MAX  127
#define DANMAKU_MQTT_TOPIC "pocket-tank/danmaku"

/* ---- 状态 ---- */
static QueueHandle_t s_q;
static tank_t *s_tank;                 /* 消费的目标 tank（bind 后才消费） */
static bool s_inited, s_server_on;
static httpd_handle_t s_httpd;
static danmaku_stats_t s_st;
static char s_token[DANMAKU_TOKEN_MAX + 1];   /* 内存缓存；空串 = 免鉴权 */
static char s_mqtt[DANMAKU_MQTT_MAX + 1];     /* 内存缓存；空串 = 不启动 */
static TickType_t s_last_startle;      /* 上次惊吓的 tick（节流 10 s 用） */
static TickType_t s_last_trim;         /* 上次修剪的 tick（节流 10 s 用） */
static TickType_t s_last_wipe;         /* 上次擦玻璃的 tick（节流 10 s 用） */
static TickType_t s_last_light;        /* 上次开关灯的 tick（节流 10 s 用） */
static TickType_t s_last_bg;           /* 上次换背景的 tick（节流 10 s 用） */
static TickType_t s_last_octopus;      /* 上次找章鱼的 tick（节流 10 s 用） */
static TickType_t s_last_seahorse;     /* 上次喂海马的 tick（节流 10 s 用） */

/* ---- 限流（§5）：最近 32 用户环形表 + 全局 1 s 固定窗口 ---- */
#define DANMAKU_USERS 32
static struct { char user[32]; TickType_t last; } s_users[DANMAKU_USERS];
static int s_user_at;
static TickType_t s_win_start;
static int s_win_n;

static bool user_limited(const char *user, TickType_t now) {
    for (int i = 0; i < DANMAKU_USERS; i++) {
        if (s_users[i].user[0] && !strcmp(s_users[i].user, user)) {
            if (now - s_users[i].last < pdMS_TO_TICKS(5000)) return true;
            s_users[i].last = now;
            return false;
        }
    }
    /* 新用户：写进环形表下一格（覆盖最旧的） */
    snprintf(s_users[s_user_at].user, sizeof s_users[s_user_at].user, "%s", user);
    s_users[s_user_at].last = now;
    s_user_at = (s_user_at + 1) % DANMAKU_USERS;
    return false;
}
static bool global_limited(TickType_t now) {
    if (now - s_win_start >= pdMS_TO_TICKS(1000)) { s_win_start = now; s_win_n = 0; }
    if (s_win_n >= 5) return true;
    s_win_n++;
    return false;
}

/* ---- NVS 配置 ---- */
static bool cfg_load(void) {
    nvs_handle_t h;
    s_token[0] = 0; s_mqtt[0] = 0;
    if (nvs_open(DANMAKU_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = sizeof s_token; nvs_get_str(h, "token", s_token, &n);
    n = sizeof s_mqtt; nvs_get_str(h, "mqtt", s_mqtt, &n);
    nvs_close(h);
    return true;
}
bool danmaku_token_is_set(void) { return s_token[0] != 0; }
bool danmaku_cfg_get_token(char *out, size_t cap) {
    if (!out || !cap) return false;
    snprintf(out, cap, "%s", s_token);
    return s_token[0] != 0;
}
bool danmaku_cfg_set_token(const char *token) {
    nvs_handle_t h;
    if (nvs_open(DANMAKU_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok;
    if (!token || !token[0]) ok = nvs_erase_key(h, "token") == ESP_OK;
    else ok = nvs_set_str(h, "token", token) == ESP_OK;
    ok = nvs_commit(h) == ESP_OK && ok;
    nvs_close(h);
    if (ok) snprintf(s_token, sizeof s_token, "%s", token ? token : "");
    ESP_LOGI(TAG, "token %s", ok ? (s_token[0] ? "set" : "cleared") : "NOT saved");
    return ok;
}
bool danmaku_cfg_get_mqtt(char *out, size_t cap) {
    if (!out || !cap) return false;
    snprintf(out, cap, "%s", s_mqtt);
    return s_mqtt[0] != 0;
}
bool danmaku_cfg_set_mqtt(const char *broker) {
    nvs_handle_t h;
    if (nvs_open(DANMAKU_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok;
    if (!broker || !broker[0]) ok = nvs_erase_key(h, "mqtt") == ESP_OK;
    else ok = nvs_set_str(h, "mqtt", broker) == ESP_OK;
    ok = nvs_commit(h) == ESP_OK && ok;
    nvs_close(h);
    if (ok) {
        snprintf(s_mqtt, sizeof s_mqtt, "%s", broker ? broker : "");
        danmaku_mqtt_restart();   /* 下一节；改 broker 后立即重连 */
    }
    return ok;
}

/* ---- 入队 ---- */
int danmaku_submit(const char *user, const char *content, danmaku_type_t type, uint16_t count) {
    if (!s_inited || !s_q) return -1;
    if (!content || !content[0]) return -1;
    if (type < DANMAKU_CHAT || type > DANMAKU_MEMBER) return -1;
    s_st.rx++;
    danmaku_msg_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.user, sizeof m.user, "%s", (user && user[0]) ? user : "匿名");
    snprintf(m.content, sizeof m.content, "%s", content);
    m.type = type;
    m.count = count == 0 ? 1 : (count > 10000 ? 10000 : count);
    TickType_t now = xTaskGetTickCount();
    if (user_limited(m.user, now)) { s_st.dropped_user++; return 1; }
    if (global_limited(now)) { s_st.dropped_global++; return 2; }
    /* 0 等待：回调里绝不阻塞；满了立刻失败，调用者按 503 处理 */
    if (xQueueSend(s_q, &m, 0) != pdPASS) {
        s_st.dropped_full++;
        ESP_LOGW(TAG, "queue full, dropping from %s", m.user);
        return 3;
    }
    s_st.queued++;
    return 0;
}

static danmaku_type_t parse_type(const char *s) {
    if (!s) return DANMAKU_CHAT;
    if (!strcmp(s, "gift")) return DANMAKU_GIFT;
    if (!strcmp(s, "like")) return DANMAKU_LIKE;
    if (!strcmp(s, "follow")) return DANMAKU_FOLLOW;
    if (!strcmp(s, "member")) return DANMAKU_MEMBER;
    if (!strcmp(s, "chat")) return DANMAKU_CHAT;
    return (danmaku_type_t)-1;
}
int danmaku_submit_json(const char *json, size_t len) {
    if (!json || !len) return -2;
    char *buf = malloc(len + 1);
    if (!buf) return -2;
    memcpy(buf, json, len); buf[len] = 0;
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return -2;
    const cJSON *ju = cJSON_GetObjectItem(root, "user");
    const cJSON *jc = cJSON_GetObjectItem(root, "content");
    const cJSON *jt = cJSON_GetObjectItem(root, "type");
    const cJSON *jn = cJSON_GetObjectItem(root, "count");
    int rc = -2;
    if (cJSON_IsString(jc) && jc->valuestring[0]) {
        danmaku_type_t t = parse_type(cJSON_IsString(jt) ? jt->valuestring : NULL);
        if ((int)t >= 0) {
            const char *user = cJSON_IsString(ju) ? ju->valuestring : NULL;
            uint16_t count = cJSON_IsNumber(jn) ? (uint16_t)jn->valuedouble : 1;
            rc = danmaku_submit(user, jc->valuestring, t, count);
        }
    }
    cJSON_Delete(root);
    return rc;
}

/* ---- 鉴权（§3.5）：空 token = 免鉴权；否则 Bearer 头或 ?token= ---- */
static bool auth_ok(httpd_req_t *req) {
    if (!s_token[0]) return true;
    char hdr[80];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof hdr) == ESP_OK) {
        if (!strncmp(hdr, "Bearer ", 7) && !strcmp(hdr + 7, s_token)) return true;
    }
    char q[96];
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        char v[72];
        if (httpd_query_key_value(q, "token", v, sizeof v) == ESP_OK && !strcmp(v, s_token)) return true;
    }
    return false;
}

/* ---- HTTP POST /api/danmaku ---- */
static esp_err_t api_post(httpd_req_t *req) {
    if (!auth_ok(req)) { httpd_resp_set_status(req, "401 Unauthorized"); httpd_resp_send(req, "unauthorized", -1); return ESP_OK; }
    if (req->content_len <= 0 || req->content_len > DANMAKU_HTTP_BODY_MAX) {
        httpd_resp_set_status(req, "413 Payload Too Large"); httpd_resp_send(req, "too large", -1); return ESP_OK;
    }
    char *body = malloc((size_t)req->content_len + 1);
    if (!body) { httpd_resp_set_status(req, "503 Service Unavailable"); httpd_resp_send(req, "no memory", -1); return ESP_OK; }
    int got = httpd_req_recv(req, body, req->content_len);
    if (got <= 0) { free(body); httpd_resp_set_status(req, "400 Bad Request"); httpd_resp_send(req, "no body", -1); return ESP_OK; }
    int rc = danmaku_submit_json(body, (size_t)got);
    free(body);
    char out[64];
    switch (rc) {
    case 0:
        snprintf(out, sizeof out, "{\"ok\":true,\"queued\":%lu}", (unsigned long)danmaku_queue_depth());
        httpd_resp_set_type(req, "application/json"); httpd_resp_send(req, out, -1);
        break;
    case 1: case 2:
        httpd_resp_set_status(req, "429 Too Many Requests"); httpd_resp_send(req, "rate limited", -1);
        break;
    case 3:
        httpd_resp_set_status(req, "503 Service Unavailable"); httpd_resp_send(req, "queue full", -1);
        break;
    default:
        httpd_resp_set_status(req, "400 Bad Request"); httpd_resp_send(req, "bad json", -1);
        break;
    }
    return ESP_OK;
}

/* ---- WebSocket /ws/danmaku：握手是 HTTP GET，鉴权走 ?token= ---- */
static esp_err_t ws_handler(httpd_req_t *req) {
    if (req->method == HTTP_GET) {   /* 握手 */
        if (!auth_ok(req)) { httpd_resp_set_status(req, "401 Unauthorized"); httpd_resp_send(req, "unauthorized", -1); return ESP_OK; }
        return ESP_OK;               /* 握手通过后 httpd 层接管，后续帧走下面 */
    }
    httpd_ws_frame_t frame = { .payload = NULL };
    if (httpd_ws_recv_frame(req, &frame, 0) != ESP_OK) return ESP_FAIL;
    if (frame.type != HTTPD_WS_TYPE_TEXT || frame.len == 0 || frame.len > DANMAKU_HTTP_BODY_MAX) {
        if (frame.payload) free(frame.payload);
        return ESP_OK;               /* 二进制帧 / 超大帧：丢弃 */
    }
    frame.payload = malloc(frame.len + 1);
    if (!frame.payload) return ESP_FAIL;
    if (httpd_ws_recv_frame(req, &frame, frame.len) == ESP_OK) {
        frame.payload[frame.len] = 0;
        (void)danmaku_submit_json((const char *)frame.payload, frame.len);
    }
    free(frame.payload);
    return ESP_OK;
}

/* ---- 最小 /config 页面（§6.2）---- */
static esp_err_t config_get(httpd_req_t *req) {
    if (!auth_ok(req)) { httpd_resp_set_status(req, "401 Unauthorized"); httpd_resp_send(req, "unauthorized", -1); return ESP_OK; }
    char ip[16]; wifi_keep_ip(ip, sizeof ip);
    danmaku_stats_t st; danmaku_stats(&st);
    char *page = malloc(2048);
    if (!page) { httpd_resp_set_status(req, "503 Service Unavailable"); httpd_resp_send(req, "no memory", -1); return ESP_OK; }
    snprintf(page, 2048,
        "<!DOCTYPE html><html><head><meta charset=utf-8><title>pocket-tank danmaku</title></head><body>"
        "<h1>pocket-tank /config</h1>"
        "%s"
        "<p>IP %s | queue %lu | rx %lu queued %lu dropped %lu/%lu/%lu | token %s | mqtt %s</p>"
        "<form method=post action=/config>"
        "token <input type=password name=token placeholder=\"%s\"><br>"
        "mqtt broker <input name=mqtt value=\"%s\" placeholder=\"mqtt://192.168.1.10:1883 (empty = off)\"><br>"
        "<input type=submit value=\"save\"></form>"
        "<p>token empty = LAN open. Anyone on your LAN can feed/startle the fish. Do not expose this tank to the internet.</p>"
        "</body></html>",
        s_token[0] ? "" : "<p style=color:red>WARNING: no token set - LAN-open.</p>",
        ip, (unsigned long)danmaku_queue_depth(),
        (unsigned long)st.rx, (unsigned long)st.queued,
        (unsigned long)st.dropped_user, (unsigned long)st.dropped_global, (unsigned long)st.dropped_full,
        s_token[0] ? "set" : "NOT SET", s_mqtt[0] ? s_mqtt : "off",
        s_token[0] ? "set (leave empty to clear)" : "empty = no auth",
        s_mqtt);
    httpd_resp_set_type(req, "text/html"); httpd_resp_send(req, page, -1);
    free(page);
    return ESP_OK;
}
static esp_err_t config_post(httpd_req_t *req) {
    if (!auth_ok(req)) { httpd_resp_set_status(req, "401 Unauthorized"); httpd_resp_send(req, "unauthorized", -1); return ESP_OK; }
    if (req->content_len <= 0 || req->content_len > 512) {
        httpd_resp_set_status(req, "400 Bad Request"); httpd_resp_send(req, "bad form", -1); return ESP_OK;
    }
    char *body = malloc((size_t)req->content_len + 1);
    if (!body) { httpd_resp_set_status(req, "503 Service Unavailable"); httpd_resp_send(req, "no memory", -1); return ESP_OK; }
    int got = httpd_req_recv(req, body, req->content_len);
    if (got > 0) {
        body[got] = 0;
        char v[128];
        /* token 字段出现且为空 = 清除；没出现 = 不动。mqtt 同理 */
        if (httpd_query_key_value(body, "token", v, sizeof v) == ESP_OK) {
            if (strlen(v) <= DANMAKU_TOKEN_MAX) danmaku_cfg_set_token(v[0] ? v : NULL);
        }
        if (httpd_query_key_value(body, "mqtt", v, sizeof v) == ESP_OK) {
            if (strlen(v) <= DANMAKU_MQTT_MAX) danmaku_cfg_set_mqtt(v[0] ? v : NULL);
        }
    }
    free(body);
    httpd_resp_send(req, "saved", -1);
    return ESP_OK;
}

/* ---- MQTT（可选，默认不开；§3.4）----
 * 注意：esp_mqtt 的写法来自 IDF 5.4 公开文档记忆，未在 5.4.1 上编译过。
 * 下面的 client 句柄与事件回调是草稿骨架：移植时以 5.4.1 的 esp_mqtt_client.h
 * 为准核对 esp_mqtt_client_config_t 的字段名（broker.address.uri）。
 * 编译开关是 CMakeLists 传的 -DDANMAKU_MQTT=1（不要往 sdkconfig 写不存在的
 * CONFIG_ 符号）；默认不定义，mqtt_start() 是空函数。 */
#ifdef DANMAKU_MQTT
#include "mqtt_client.h"
static esp_mqtt_client_handle_t s_mqtt_client;
static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base;
    esp_mqtt_event_handle_t ev = data;
    if (id == MQTT_EVENT_CONNECTED) {
        esp_mqtt_client_subscribe(s_mqtt_client, DANMAKU_MQTT_TOPIC, 0);
    } else if (id == MQTT_EVENT_DATA) {
        /* topic 是共享的：任何能往 topic 发的人都能喂鱼（见 DESIGN.md §3.5）。
         * MQTT 层不做 token 校验——不要把 topic 暴露给不可信的 broker。 */
        (void)danmaku_submit_json((const char *)ev->data, (size_t)ev->data_len);
    }
}
static void mqtt_start(void) {
    if (s_mqtt_client || !s_mqtt[0]) return;
    esp_mqtt_client_config_t cfg = { .broker.address.uri = s_mqtt };
    s_mqtt_client = esp_mqtt_client_init(&cfg);
    if (!s_mqtt_client) { ESP_LOGW(TAG, "mqtt: init failed"); return; }
    esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    esp_mqtt_client_start(s_mqtt_client);
}
static void mqtt_stop(void) {
    if (!s_mqtt_client) return;
    esp_mqtt_client_stop(s_mqtt_client);
    esp_mqtt_client_destroy(s_mqtt_client);
    s_mqtt_client = NULL;
}
#else
static void mqtt_start(void) { /* MQTT 未编译进：danmaku mqtt <broker> 会提示 */ }
static void mqtt_stop(void) { }
#endif
void danmaku_mqtt_restart(void) { mqtt_stop(); mqtt_start(); }

/* ---- 生命周期 ---- */
bool danmaku_init(tank_t *t) {
    if (s_inited) { danmaku_bind_tank(t); return true; }
    s_q = xQueueCreate(DANMAKU_QUEUE_LEN, sizeof(danmaku_msg_t));
    if (!s_q) return false;
    cfg_load();
    s_tank = t;
    s_last_startle = 0;
    s_last_trim = 0;
    s_last_wipe = 0;
    s_last_light = 0;
    s_last_bg = 0;
    s_last_octopus = 0;
    s_last_seahorse = 0;
    s_win_start = xTaskGetTickCount();
    s_inited = true;
    ESP_LOGI(TAG, "init: queue %d, token %s, mqtt %s",
             DANMAKU_QUEUE_LEN, s_token[0] ? "set" : "NOT SET", s_mqtt[0] ? s_mqtt : "off");
    return true;
}
void danmaku_bind_tank(tank_t *t) { s_tank = t; }

bool danmaku_start_server(void) {
    if (!s_inited) return false;
    if (s_server_on) return true;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_open_sockets = 4;          /* 弹幕场景 4 并发足够，省 RAM */
    cfg.stack_size = 4096;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) return false;
    static const httpd_uri_t api = { .uri = "/api/danmaku", .method = HTTP_POST, .handler = api_post };
    static const httpd_uri_t ws = { .uri = "/ws/danmaku", .method = HTTP_GET, .handler = ws_handler, .is_websocket = true };
    static const httpd_uri_t cg = { .uri = "/config", .method = HTTP_GET, .handler = config_get };
    static const httpd_uri_t cp = { .uri = "/config", .method = HTTP_POST, .handler = config_post };
    httpd_register_uri_handler(s_httpd, &api);
    httpd_register_uri_handler(s_httpd, &ws);
    httpd_register_uri_handler(s_httpd, &cg);
    httpd_register_uri_handler(s_httpd, &cp);
    mqtt_start();
    s_server_on = true;
    ESP_LOGI(TAG, "server on: /api/danmaku /ws/danmaku /config");
    return true;
}
void danmaku_stop_server(void) {
    if (!s_server_on) return;
    mqtt_stop();
    if (s_httpd) { httpd_stop(s_httpd); s_httpd = NULL; }
    s_server_on = false;
}
void danmaku_stats(danmaku_stats_t *out) { if (out) *out = s_st; }
uint32_t danmaku_queue_depth(void) { return s_q ? (uint32_t)uxQueueMessagesWaiting(s_q) : 0; }

/* ---- 映射（§4）：只调 reflex API；消费在 tank_task 上下文 ----
 * 惊吓的 4 条铁律（tank.c:3975-3989 / touch_tick）：
 *  1. 3 下 tap 在同一次 consume 调用里连续发（tap_burst_t 帧间才累加）；
 *  2. 落点是非水面水中点（y - glass_top > FEED_ZONE_Y），否则变喂食；
 *  3. 3 下同一点（随机 x，中点 y）；
 *  4. 两次惊吓 ≥10 s，节流期内丢弃、不降级喂食。 */
static bool has_substr(const char *s, const char *sub) { return strstr(s, sub) != NULL; }
static bool has_bang2(const char *s) {
    /* 连续感叹号：ASCII "!!" 或全角 "！！"（UTF-8: EF BC 81 EF BC 81） */
    return strstr(s, "!!") != NULL || strstr(s, "！！") != NULL;
}
static float rand_x(tank_t *t, float lo, float hi) { return tank_randf(t, lo, hi); }

static void apply_startle(tank_t *t) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_startle && now - s_last_startle < pdMS_TO_TICKS(10000)) {
        s_st.startle_throttled++;
        ESP_LOGW(TAG, "startle throttled (10 s)");
        return;
    }
    /* tool != TOOL_HAND 时 tank_touch_tap 直接返回（tank.c:3975）——静默无效，接受 */
    float x = rand_x(t, TANK_FX0 + 40, TANK_FX1 - 40);
    float y = (tank_glass_top(x) + TANK_BOT) / 2.0f;   /* 水中点，非水面 */
    tank_touch_tap(t, x, y);
    tank_touch_tap(t, x, y);
    tank_touch_tap(t, x, y);   /* 第 3 下 tap_count==3 -> tank_startle（静态，不可直调） */
    s_last_startle = now;
}

static void apply_trim(tank_t *t) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_trim && now - s_last_trim < pdMS_TO_TICKS(10000)) {
        s_st.trim_throttled++;
        ESP_LOGW(TAG, "trim throttled (10 s)");
        return;
    }
    tank_danmaku_trim(t);
    s_last_trim = now;
}

static void apply_wipe(tank_t *t) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_wipe && now - s_last_wipe < pdMS_TO_TICKS(10000)) {
        s_st.wipe_throttled++;
        ESP_LOGW(TAG, "wipe throttled (10 s)");
        return;
    }
    tank_danmaku_wipe(t);
    s_last_wipe = now;
}

static void apply_light(tank_t *t, bool on) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_light && now - s_last_light < pdMS_TO_TICKS(10000)) {
        s_st.light_throttled++;
        ESP_LOGW(TAG, "light throttled (10 s)");
        return;
    }
    if (on != !tank_light_off(t)) { tank_toggle_light(t); ESP_LOGI(TAG, "light %s (danmaku)", on ? "on" : "off"); }   /* only flip when it changes the state */
    else ESP_LOGI(TAG, "light already %s (danmaku)", on ? "on" : "off");
    s_last_light = now;
}

static void apply_bg(tank_t *t) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_bg && now - s_last_bg < pdMS_TO_TICKS(10000)) {
        s_st.bg_throttled++;
        ESP_LOGW(TAG, "bg throttled (10 s)");
        return;
    }
    /* cycle to the next owned background (BG_OPEN is always available);
       progression_bg_use refuses the ones this tank has not bought */
    for (int k = 1; k <= BG_N; k++) {
        int b = (t->bg_now + k) % BG_N;
        if (progression_bg_use(t, b)) {
            ESP_LOGI(TAG, "bg %d %s", b, bg_name(b));
            s_last_bg = now;
            return;
        }
    }
    ESP_LOGW(TAG, "bg: no other background owned");
    s_last_bg = now;
}

static void apply_octopus(tank_t *t) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_octopus && now - s_last_octopus < pdMS_TO_TICKS(10000)) {
        s_st.octopus_throttled++;
        ESP_LOGW(TAG, "octopus throttled (10 s)");
        return;
    }
    if (!tank_crit_in(t, SD_ITEM_OCTOPUS) || !tank_octopus_live(t)) {
        ESP_LOGW(TAG, "octopus: no octopus in the tank (`buy octopus`)");
        return;
    }
    octopus_cmd(6, 0);   /* a find now: it shows itself */
    s_last_octopus = now;
}

static void apply_seahorse(tank_t *t) {
    TickType_t now = xTaskGetTickCount();
    if (s_last_seahorse && now - s_last_seahorse < pdMS_TO_TICKS(10000)) {
        s_st.seahorse_throttled++;
        ESP_LOGW(TAG, "seahorse throttled (10 s)");
        return;
    }
    if (!tank_crit_in(t, SD_ITEM_SEAHORSE)) {
        ESP_LOGW(TAG, "seahorse: no seahorse in the tank (`buy seahorse`)");
        return;
    }
    /* one pellet at the snout: the seahorse snaps it itself as it falls
       past (its own sh_snack watch; the paid snack is once per 10 min) */
    float x = t->sh_x + 20.0f * t->sh_facing;
    if (x < TANK_FX0 + 25) x = TANK_FX0 + 25;
    if (x > TANK_FX1 - 25) x = TANK_FX1 - 25;
    tank_feed(t, x, 1);
    s_last_seahorse = now;
}

static void apply_one(tank_t *t, const danmaku_msg_t *m) {
    /* 顺序：喂食 > 惊吓 > 修剪 > 擦玻璃 > 开关灯 > 换背景 > 找章鱼 > 喂海马 > gift/like > follow/member > 普通 chat */
    if (has_substr(m->content, "喂食") || has_substr(m->content, "吃饭") ||
        has_substr(m->content, "饲料")) {
        tank_feed(t, rand_x(t, TANK_FX0 + 25, TANK_FX1 - 25), 3);
        return;
    }
    if (has_substr(m->content, "吓") || has_substr(m->content, "跑") || has_bang2(m->content)) {
        apply_startle(t);
        return;
    }
    if (has_substr(m->content, "剪草") || has_substr(m->content, "修剪") ||
        has_substr(m->content, "除草") || has_substr(m->content, "剪水草")) {
        apply_trim(t);
        return;
    }
    if (has_substr(m->content, "擦玻璃") || has_substr(m->content, "擦一擦") ||
        has_substr(m->content, "清藻") || has_substr(m->content, "擦藻")) {
        apply_wipe(t);
        return;
    }
    if (has_substr(m->content, "开灯") || has_substr(m->content, "亮灯")) {
        apply_light(t, true);
        return;
    }
    if (has_substr(m->content, "关灯") || has_substr(m->content, "熄灯")) {
        apply_light(t, false);
        return;
    }
    if (has_substr(m->content, "换背景")) {
        apply_bg(t);
        return;
    }
    if (has_substr(m->content, "找章鱼")) {
        apply_octopus(t);
        return;
    }
    if (has_substr(m->content, "喂海马")) {
        apply_seahorse(t);
        return;
    }
    switch (m->type) {
    case DANMAKU_GIFT: {
        int n = m->count >= 20 ? 3 : m->count >= 5 ? 2 : 1;
        tank_feed(t, rand_x(t, TANK_FX0 + 25, TANK_FX1 - 25), n);
        if (m->count >= 50) tank_scatter_food(t, 1);
        break;
    }
    case DANMAKU_LIKE: {
        int n = m->count >= 100 ? 3 : m->count >= 20 ? 2 : 1;
        tank_feed(t, rand_x(t, TANK_FX0 + 25, TANK_FX1 - 25), n);
        break;
    }
    case DANMAKU_FOLLOW:
    case DANMAKU_MEMBER:
        tank_feed(t, (TANK_FX0 + TANK_FX1) / 2.0f, 1);
        tank_moved(t);
        break;
    case DANMAKU_CHAT:
    default: {
        /* 普通 chat：气泡柱附近 1 颗（鱼游向气泡处抢食 = 聚集反应）+ 唤醒 */
        float x = t->bubble_x + tank_randf(t, -20, 20);
        if (x < TANK_FX0 + 25) x = TANK_FX0 + 25;
        if (x > TANK_FX1 - 25) x = TANK_FX1 - 25;
        tank_feed(t, x, 1);
        tank_moved(t);
        break;
    }
    }
}

void danmaku_consume(tank_t *t, int max_n) {
    if (!s_inited || !s_q || !t) return;
    if (t != s_tank) return;   /* 绑定的 tank 换了还没 rebind：不消费，别喂错缸 */
    danmaku_msg_t m;
    int n = 0;
    while (n < max_n && xQueueReceive(s_q, &m, 0) == pdPASS) {
        apply_one(t, &m);
        s_st.applied++;
        n++;
    }
}

#endif /* !CONFIG_POCKET_TANK_RADIO_HOSTED */
