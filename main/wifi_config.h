#ifndef __WIFI_CONFIG_H
#define __WIFI_CONFIG_H

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"

/* ============ WiFi 连接状态事件位（与 wifi_config.c 共享） ============
 * wifi_event 事件组中的位定义；供其它任务（如 MQTT）等待网络就绪。 */
#define WIFI_CONNECTED_BIT  BIT0   /* 已拿到 IP（可对外通信） */
#define WIFI_FAIL_BIT       BIT1   /* 连接失败 / 断线，需重连 */

/**
 * @brief 返回 WiFi 事件组句柄（含 WIFI_CONNECTED_BIT / WIFI_FAIL_BIT）
 *
 * 供需要"等网络就绪再动作"的任务（如 MQTT 上报）使用：
 *   xEventGroupWaitBits(wifi_get_event_group(), WIFI_CONNECTED_BIT, ...)
 * 注意：事件组随 wifi_sta_init 任务生命周期常驻，永不删除。
 */
EventGroupHandle_t wifi_get_event_group(void);

/* ============ WiFi 设备连接信息 ============
 * connet_state：连接状态位（见 wifi_config.c 中 0x01/0x02/0x04/0x80 语义）
 * ip_buf    ：获取到 IP 后填充的字符串（"IP:xxx.xxx.xxx.xxx"）
 * mac_buf   ：预留（暂未填充）
 * fun       ：状态变更回调，由 day08 侧指向 gui_set_network_status，把状态投到 LVGL 状态栏
 */
typedef struct _network_connet_info_t
{
    uint8_t         connet_state;    /* 网络连接状态 */
    char            ip_buf[100];     /* 分配的IP地址 */
    char            mac_buf[100];    /* 预留（子网掩码 / MAC） */
    void (*fun)(uint8_t x);          /* 状态变更回调 */
} network_connet_info;

extern network_connet_info network_connet;

/**
 * @brief 启动 WiFi STA 并持续保活
 *
 * 内部完成 esp_netif / event_loop / esp_wifi 初始化，连接配置的 AP；
 * 连接成功后任务继续循环等待后续断线事件，断线后 2s 退避自动重连（无限重试），
 * 任务永不退出。需在 nvs_flash_init() 之后、GUI 启动（gui_task_start）之后调用。
 *
 * 注意：事件组随任务生命周期常驻，不再像 day05 原实现那样在返回前 vEventGroupDelete，
 * 避免断线时 wifi_event_handler 误用已删除事件组导致崩溃。
 */
void wifi_sta_init(void);

#endif
