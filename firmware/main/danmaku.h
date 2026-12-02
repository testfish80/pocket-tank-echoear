/* danmaku.h - 弹幕接入层（EchoEar 移植）
 *
 * 设计见 DESIGN.md。只做三件事：收（HTTP/WS/MQTT 回调里入队）、
 * 限流、消费（tank_task 上下文里调 reflex API）。
 *
 * 约束（来自上游实测）：
 *  - 绝不在网络回调里调 tank_*：回调与 tank_task 并发，会撕裂 tank_t。
 *    唯一消费入口是 danmaku_consume()，由 tank_task 每帧调。
 *  - 不碰 common/advisor.c，不改 LLM 决策，不新加鱼。
 *  - P4 大屏（CONFIG_POCKET_TANK_RADIO_HOSTED）不编本文件。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "tank.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 一条弹幕（队列项，约 170 字节；20 条 ≈ 3.4 KB 内 RAM）---- */
typedef enum {
    DANMAKU_CHAT = 0,
    DANMAKU_GIFT,
    DANMAKU_LIKE,
    DANMAKU_FOLLOW,
    DANMAKU_MEMBER,
} danmaku_type_t;

typedef struct {
    char user[32];      /* 超 31 字节截断；空串 -> "匿名"（submit 时填） */
    char content[128];  /* 超 127 字节截断 */
    danmaku_type_t type;
    uint16_t count;     /* gift/like 的数；chat/follow 恒 1 */
} danmaku_msg_t;

#define DANMAKU_QUEUE_LEN   20   /* FreeRTOS 队列上限，超了丢弃（§5） */
#define DANMAKU_HTTP_BODY_MAX 512

/* ---- 统计（danmaku status / /config 显示）---- */
typedef struct {
    uint32_t rx;              /* 收到的总条数（含被限流/丢弃的） */
    uint32_t queued;          /* 成功入队的 */
    uint32_t dropped_user;    /* 同一用户 5 s 限流丢的 */
    uint32_t dropped_global;  /* 全局 5/s 限流丢的 */
    uint32_t dropped_full;    /* 队列满丢的 */
    uint32_t applied;         /* 被 tank_task 消费掉的 */
    uint32_t startle_throttled; /* 惊吓节流丢的（10 s 内重复惊吓） */
    uint32_t trim_throttled;    /* 修剪节流丢的（10 s 内重复修剪） */
    uint32_t wipe_throttled;    /* 擦玻璃节流丢的（10 s 内重复擦玻璃） */
    uint32_t light_throttled;   /* 开关灯节流丢的（10 s 内重复开关灯） */
    uint32_t bg_throttled;      /* 换背景节流丢的（10 s 内重复换背景） */
    uint32_t octopus_throttled; /* 找章鱼节流丢的（10 s 内重复找章鱼） */
    uint32_t seahorse_throttled; /* 喂海马节流丢的（10 s 内重复喂海马） */
} danmaku_stats_t;

/* ---- 生命周期 ----
 * danmaku_init(t):  建队列、读 NVS 配置（token/mqtt）、绑定 tank 指针。
 *   必须在 tank 存在后调；tank 重建/换缸时调 danmaku_bind_tank() 重新绑定。
 *   不启动 httpd（httpd 由 wifi_keep 在 GOT_IP 后调 danmaku_start_server() 起）。
 * danmaku_start_server(): 起 httpd（/api/danmaku + /ws/danmaku + /config），
 *   并按 NVS 的 mqtt 配置决定是否起 MQTT。STA 未连时调它会失败返回 false，
 *   不阻塞、不重试——wifi_keep 在每次 GOT_IP 后调一次（幂等）。
 * danmaku_stop_server():  停 httpd + MQTT（wifi_keep_stop() 里调）。
 * danmaku_consume(t, max_n): tank_task 每帧调，每帧最多消费 max_n 条（建议 2）。
 *   消费里只调 tank_feed / tank_touch_tap / tank_scatter_food / tank_moved，
 *   不做网络、不做 NVS、不阻塞。 */
bool danmaku_init(tank_t *t);
void danmaku_bind_tank(tank_t *t);
bool danmaku_start_server(void);
void danmaku_stop_server(void);
void danmaku_consume(tank_t *t, int max_n);

/* ---- 统一入队入口（HTTP/WS/MQTT 回调都调它；内部做限流 + xQueueSend(0 等待)）----
 * 返回值：0 入队成功；1 同用户限流；2 全局限流；3 队列满；-1 未初始化/参数错。
 * 调用者按返回值决定 HTTP 状态码（0->200，1/2->429，3->503）或直接丢弃。 */
int danmaku_submit(const char *user, const char *content, danmaku_type_t type, uint16_t count);

/* JSON 一步入队：HTTP/WS/MQTT 回调收到原始 body 后调它（内部 cJSON 解析）。
 * 返回值同 danmaku_submit；-2 = JSON 解析失败或字段非法（HTTP 回 400）。 */
int danmaku_submit_json(const char *json, size_t len);

void danmaku_stats(danmaku_stats_t *out);
uint32_t danmaku_queue_depth(void);

/* ---- 配置（NVS namespace "danmaku"，与 WiFi 的 "wifi" 分开）----
 * token: key "token"，空串 = 免鉴权。mqtt_broker: key "mqtt"，空串 = 不启动。
 * 读出来的值永不打日志；set_* 成功后立即写 NVS + 更新内存缓存。 */
bool danmaku_cfg_get_token(char *out, size_t cap);       /* 有 token 返回 true */
bool danmaku_cfg_set_token(const char *token);           /* NULL/"" = clear */
bool danmaku_cfg_get_mqtt(char *out, size_t cap);        /* 有 broker 返回 true */
bool danmaku_cfg_set_mqtt(const char *broker);           /* NULL/"" = off（并停 MQTT） */
bool danmaku_token_is_set(void);

#ifdef __cplusplus
}
#endif
