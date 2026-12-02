/* wifi_keep.c - WiFi STA 常驻（EchoEar 移植）
 *
 * 设计见 DESIGN.md §2（草稿在 /tmp/danmaku-design/，本文件是它并入移植工程
 * 后的版本）。启动时先走上游 net_time_sync() 对时（main.c 的
 * net_clock_boot，不动），成功后不关射频，改由本任务保持 STA。
 * 没配/连不上时 30 秒超时放弃、离线养鱼，之后每 60 秒后台重连一次。
 *
 * 方案 A（已实现）：main.c 在 DANMAKU 构建里置位 net_port_keep_after_sync，
 * net_time_sync() 结尾跳过 net_port_off()，wifi_keep 的 bring_up() 认出
 * esp_wifi_init 的 ESP_ERR_INVALID_STATE 后接管已 up 的 radio。注意 EchoEar
 * 的启动对时因无 PMIC 被上游的 net_clock_boot 门挡住（见 README），所以
 * 实际启动走的是下面的从头重建（方案 B 的路径）；保持开关是为对时跑起来
 * 的那条路准备的。两种路径的 wifi_keep_start() 签名相同。
 *
 * 本文件不实现 ESP-NOW 共存（默认方案 A：danmaku 开则 link 关，§10.1）。
 * wifi_keep_link_channel() 只供 `danmaku status` 对照显示。
 */
#ifndef CONFIG_POCKET_TANK_RADIO_HOSTED

#include "wifi_keep.h"
#include "danmaku.h"
#include "update.h"          /* net_port_creds_get() */
#include "wifi_nets.h"       /* NET_SSID_MAX / NET_PASS_MAX */
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>

static const char *TAG = "wifi_keep";

#define WIFI_KEEP_CONNECT_TIMEOUT_MS 30000   /* 首次连接 30 s 超时放弃 */
#define WIFI_KEEP_RETRY_MS           60000   /* 之后每 60 s 后台重连一次 */
#define WIFI_KEEP_TASK_STACK         4096
#define WIFI_KEEP_TASK_PRIO          3       /* 低于 tank_task(4)，高于 idle */

/* 功耗：上游对时用 WIFI_PS_NONE。常驻后默认 MIN_MODEM（§2.6，待实测；
 * 测不过就改回 WIFI_PS_NONE）。 */
#ifndef WIFI_KEEP_PS_MODE
#define WIFI_KEEP_PS_MODE WIFI_PS_MIN_MODEM
#endif

static TaskHandle_t s_task;
static EventGroupHandle_t s_ev;
#define EV_GOT_IP       (1 << 0)
#define EV_DISCONNECTED (1 << 1)
static volatile wifi_keep_state_t s_state = WIFI_KEEP_OFF;
static volatile bool s_stop;
static esp_netif_t *s_netif;
static bool s_adopted;   /* scheme A: net_time_sync kept net_port's radio up (net_port_keep_after_sync) */
static esp_event_handler_instance_t s_inst_wifi, s_inst_ip;
static char s_ssid[NET_SSID_MAX + 1];
static bool s_sntp_on;

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_state == WIFI_KEEP_ONLINE) {
            s_state = WIFI_KEEP_OFFLINE;
            ESP_LOGW(TAG, "disconnected, retry in 60 s");
        }
        xEventGroupSetBits(s_ev, EV_DISCONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_ev, EV_GOT_IP);
    }
}

/* Bring-up, scheme A first: if net_time_sync kept the radio (the keep switch
 * in net_port_esp.c), esp_wifi_init answers ESP_ERR_INVALID_STATE — adopt
 * that radio instead of building a second one (mode STA and PS_NONE are
 * already net_port's; the keep task only registers its own event handlers).
 * Otherwise (the EchoEar boot's usual path: no PMIC, so the boot time sync
 * never runs and the radio was never up) build it from scratch — scheme B.
 * esp_netif_init / the default event loop tolerate INVALID_STATE either way:
 * update mode may have left them behind. */
static bool bring_up(void) {
    esp_err_t e;
    e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return false;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return false;
    e = esp_wifi_init(&(wifi_init_config_t)WIFI_INIT_CONFIG_DEFAULT());
    if (e == ESP_ERR_INVALID_STATE) {
        s_adopted = true;   /* net_port's radio, already up */
        ESP_LOGI(TAG, "adopting net_port's radio (kept after time sync)");
        if (!s_netif) s_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (!s_netif) return false;
    } else if (e != ESP_OK) {
        ESP_LOGW(TAG, "wifi init: %s", esp_err_to_name(e));
        return false;
    } else {
        s_adopted = false;
        if (!s_netif) s_netif = esp_netif_create_default_wifi_sta();
        if (!s_netif) return false;
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_set_ps(WIFI_KEEP_PS_MODE);
    }
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL, &s_inst_wifi);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL, &s_inst_ip);
    e = esp_wifi_start();
    if (e != ESP_OK && !(s_adopted && e == ESP_ERR_INVALID_STATE)) return false;   /* adopted: already started */
    return true;
}

static void bring_down(void) {
    if (s_adopted) {
        /* the radio is net_port's: let its own off tear it down (netif, event
         * loop, handlers — including ours), so its s_up/s_netif never go stale. */
        s_adopted = false;
        s_netif = NULL;
        net_port_off();
        return;
    }
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_inst_wifi);
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_inst_ip);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    if (s_netif) { esp_netif_destroy_default_wifi(s_netif); s_netif = NULL; }
    /* 默认事件循环留给 net_port_off() / 下次 bring_up 处理；
     * 这里不删，避免与 net_port 的 s_up 状态机打架（方案 A 时尤其如此）。 */
}

static void sntp_start(void) {
    if (s_sntp_on) return;
    /* 见 DESIGN.md §2.4 / §11-1：esp_sntp 是否对鱼缸时钟有效尚未验证。
     * 若验证无效，删掉本函数，改走每小时手写 ntp_ask（需上游导出）。 */
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_set_sync_interval(3600000);
    esp_sntp_init();
    s_sntp_on = true;
    ESP_LOGI(TAG, "sntp started (verify it moves the tank clock: DESIGN.md 11-1)");
}

/* 一次连接尝试：配好“上次用过的网络”，等 GOT_IP，最多 30 s。 */
static bool connect_once(void) {
    char pass[NET_PASS_MAX + 1] = "";
    if (!net_port_creds_get(s_ssid, pass)) return false;
    wifi_config_t wc = { 0 };
    memcpy(wc.sta.ssid, s_ssid, sizeof wc.sta.ssid);
    memcpy(wc.sta.password, pass, sizeof wc.sta.password);
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;   /* 重连不依赖 learned channel，扫全频 */
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    memset(pass, 0, sizeof pass);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    xEventGroupClearBits(s_ev, EV_GOT_IP | EV_DISCONNECTED);
    if (esp_wifi_connect() != ESP_OK) return false;
    EventBits_t b = xEventGroupWaitBits(s_ev, EV_GOT_IP | EV_DISCONNECTED,
                                        pdTRUE, pdFALSE,
                                        pdMS_TO_TICKS(WIFI_KEEP_CONNECT_TIMEOUT_MS));
    return (b & EV_GOT_IP) != 0;
}

static void keep_task(void *arg) {
    (void)arg;
    if (!s_ev) s_ev = xEventGroupCreate();
    if (!bring_up()) {
        ESP_LOGW(TAG, "radio bring-up failed, offline");
        s_state = WIFI_KEEP_OFFLINE;
    }
    while (!s_stop) {
        if (s_state != WIFI_KEEP_ONLINE) {
            s_state = WIFI_KEEP_CONNECTING;
            if (connect_once()) {
                s_state = WIFI_KEEP_ONLINE;
                ESP_LOGI(TAG, "online: %s", s_ssid);
                sntp_start();
                if (!danmaku_start_server())
                    ESP_LOGW(TAG, "danmaku server did not start");
                /* 在线时阻塞等断线事件，不轮询 */
                xEventGroupWaitBits(s_ev, EV_DISCONNECTED, pdTRUE, pdFALSE, portMAX_DELAY);
                /* 断线已由 on_wifi 置 OFFLINE；继续循环前先睡满 60 s */
            } else {
                s_state = WIFI_KEEP_OFFLINE;
                ESP_LOGW(TAG, "connect failed, retry in 60 s");
            }
        }
        /* OFFLINE：60 s 后再试。睡满 60 s 才试，不阻塞渲染任务。 */
        for (int i = 0; i < 60 && !s_stop; i++) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    bring_down();
    s_task = NULL;
    vTaskDelete(NULL);
}

bool wifi_keep_start(void) {
    if (s_task) return true;   /* 幂等 */
    char ssid[NET_SSID_MAX + 1], pass[NET_PASS_MAX + 1];
    if (!net_port_creds_get(ssid, pass)) {
        ESP_LOGI(TAG, "no saved network, staying offline");
        s_state = WIFI_KEEP_OFF;
        return false;
    }
    memset(pass, 0, sizeof pass);
    s_stop = false;
    s_state = WIFI_KEEP_CONNECTING;
    if (xTaskCreatePinnedToCore(keep_task, "wifi_keep", WIFI_KEEP_TASK_STACK,
                                NULL, WIFI_KEEP_TASK_PRIO, &s_task, 1) != pdPASS) {
        s_task = NULL;
        s_state = WIFI_KEEP_OFF;
        return false;
    }
    return true;
}

void wifi_keep_stop(void) {
    if (!s_task) return;
    danmaku_stop_server();
    s_stop = true;
    /* 叫醒可能在等断线事件的任务 */
    if (s_ev) xEventGroupSetBits(s_ev, EV_DISCONNECTED);
    /* 任务自己 bring_down 后删自己；这里不等它（update_mode 不应被阻塞），
     * 但调用者须确认 radio 已交出再调 net_port_*（DESIGN.md §2.5）。 */
    for (int i = 0; i < 50 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (s_task) ESP_LOGW(TAG, "keep task did not stop in 5 s");
    s_state = WIFI_KEEP_OFF;
}

wifi_keep_state_t wifi_keep_state(void) { return s_state; }

void wifi_keep_ip(char *out, size_t cap) {
    if (!out || !cap) return;
    esp_netif_ip_info_t ip = { 0 };
    if (s_state == WIFI_KEEP_ONLINE && s_netif &&
        esp_netif_get_ip_info(s_netif, &ip) == ESP_OK && ip.ip.addr) {
        snprintf(out, cap, IPSTR, IP2STR(&ip.ip));
    } else {
        snprintf(out, cap, "0.0.0.0");
    }
}
int wifi_keep_rssi(void) {
    wifi_ap_record_t ap;
    if (s_state != WIFI_KEEP_ONLINE) return -128;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : -128;
}
int wifi_keep_channel(void) {
    wifi_ap_record_t ap;
    if (s_state != WIFI_KEEP_ONLINE) return 0;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.primary : 0;
}
int wifi_keep_link_channel(void) {
    extern int lp_radio_channel(void);   /* link_port_espnow.c，默认 1 */
    return lp_radio_channel();
}

#endif /* !CONFIG_POCKET_TANK_RADIO_HOSTED */
