/* wifi_keep.h - WiFi STA 常驻（EchoEar 移植）
 *
 * 设计见 DESIGN.md §2。启动时先走上游 net_time_sync() 对时（main.c 的
 * net_clock_boot，不动），成功后不关射频，改由本任务保持 STA。
 * 没配/连不上时 30 秒超时放弃、离线养鱼，之后每 60 秒后台重连一次。
 *
 * 方案 A（已实现）：net_port_keep_after_sync 开关 + wifi_keep 的接管逻辑
 * （见 wifi_keep.c bring_up）。EchoEar 启动对时因无 PMIC 被 net_clock_boot
 * 的门挡住，实际启动走从头重建；保持开关为对时跑起来的那条路准备。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_KEEP_OFF = 0,      /* 未启动（无保存网络，或被 stop 了） */
    WIFI_KEEP_CONNECTING,   /* 正在连（30 s 预算内） */
    WIFI_KEEP_ONLINE,       /* 已连上，有 IP，httpd 在跑 */
    WIFI_KEEP_OFFLINE,      /* 放弃本轮，60 s 后再试；离线养鱼 */
} wifi_keep_state_t;

/* 幂等：已启动时直接返回 true。无保存网络时返回 false（以后 director
 * `wifi set` 存了新网络，需再调一次本函数，或重启）。 */
bool wifi_keep_start(void);

/* 停 httpd/MQTT、断开并 deinit radio。供 update_mode 进更新模式前调；
 * 停完后 net_port_* 可以重新 radio_up（OTA 流程不变）。 */
void wifi_keep_stop(void);

wifi_keep_state_t wifi_keep_state(void);

/* 当前 IP（点分十进制写进 out；离线时 "0.0.0.0"）；RSSI 与信道。
 * rssi 为 INT8_MIN 表示未知。 */
void wifi_keep_ip(char *out, size_t cap);
int  wifi_keep_rssi(void);
int  wifi_keep_channel(void);   /* AP 信道；离线时 0。ESP-NOW 对照用（§10.1） */

/* ESP-NOW link 信道对照：lp_radio_channel() 的值（link_port_espnow.c 的
 * LP_CHANNEL，默认 1）。wifi_keep 不实现信道跟随（方案 B），只提供查询，
 * 供 `danmaku status` 显示“AP 信道 vs link 信道是否一致”。 */
int  wifi_keep_link_channel(void);

#ifdef __cplusplus
}
#endif
