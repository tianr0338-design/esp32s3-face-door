#include "wifi_config.h"
#include "gui_task.h"   // gui_set_network_status：把 WiFi 状态投到 LVGL 顶部状态栏
#include "esp_log.h"    // ESP_LOGI / ESP_ERROR_CHECK
#include <stdio.h>      // snprintf
#include <assert.h>     // assert

/* 链接 wifi 名称 / 密码（沿用 day05 同一套 AP） */
#define DEFAULT_SSID        "tr"
#define DEFAULT_PWD         "vvtr2362"

/* 事件标志（位定义见 wifi_config.h 的 WIFI_CONNECTED_BIT / WIFI_FAIL_BIT） */
static EventGroupHandle_t   wifi_event;

network_connet_info network_connet;
static const char *TAG = "wifi_sta";

/* 连接状态回调：替代 day05 的旧 LCD 绘制（lcd_fill / lcd_display_string），
   改为更新 LVGL 状态栏的网络状态（文字 + 信号图标）。
   注意：界面只显示"未联网 / 联网中 / 已联网"，IP 仅打到串口日志，不上屏。 */
static void connet_display(uint8_t flag)
{
    /* flag 是累积状态位，按"最终态优先"排序判断：
       0x01=已拿到IP（联网）> 0x04/0x80=连接中 > 0x02=断开 */
    if ((flag & 0x01) == 0x01)
    {
        ESP_LOGI(TAG, "online: %s", network_connet.ip_buf);
        gui_set_network_status(NET_ON);
    }
    else if ((flag & 0x04) == 0x04)
    {
        gui_set_network_status(NET_CONNECTING);
    }
    else if ((flag & 0x80) == 0x80)
    {
        gui_set_network_status(NET_CONNECTING);   /* 已关联 AP，等待分配 IP */
    }
    else if ((flag & 0x02) == 0x02)
    {
        gui_set_network_status(NET_OFF);
    }
    network_connet.connet_state &= 0x00;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    /* 扫描到要连接的 WIFI 事件：发起连接并提示"连接中" */
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        network_connet.connet_state |= 0x04;
        network_connet.fun(network_connet.connet_state);
        esp_wifi_connect();
    }
    /* 已关联 AP（等待分配 IP） */
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED)
    {
        network_connet.connet_state |= 0x80;
        network_connet.fun(network_connet.connet_state);
    }
    /* 连接失败 / 断线：标记需要重连（重连逻辑在 wifi_sta_init 的循环里） */
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        network_connet.connet_state |= 0x02;
        network_connet.fun(network_connet.connet_state);
        xEventGroupSetBits(wifi_event, WIFI_FAIL_BIT);
        ESP_LOGI(TAG, "disconnected, schedule reconnect");
    }
    /* 工作站从连接的 AP 获得 IP */
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        network_connet.connet_state |= 0x01;
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        snprintf(network_connet.ip_buf, sizeof(network_connet.ip_buf),
                 "IP:" IPSTR, IP2STR(&event->ip_info.ip));
        network_connet.fun(network_connet.connet_state);
        xEventGroupSetBits(wifi_event, WIFI_CONNECTED_BIT);
    }
}

void wifi_sta_init(void)
{
    static esp_netif_t *sta_netif = NULL;
    network_connet.connet_state = 0x00;
    network_connet.fun = connet_display;

    wifi_event = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();
    assert(sta_netif);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = DEFAULT_SSID,
            .password = DEFAULT_PWD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* 事件组随任务生命周期保持存活：避免 day05 原代码在 wifi_sta_init 返回后
       vEventGroupDelete，导致后续断线时 wifi_event_handler 误用已删除事件组而崩溃。
       连接成功后继续循环等待断线；失败则 2s 退避后重新发起连接（无限重试，
       保证门禁设备始终尝试在线）。 */
    while (1)
    {
        EventBits_t bits = xEventGroupWaitBits(wifi_event,
                                              WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                              pdFALSE, pdFALSE, portMAX_DELAY);
        if (bits & WIFI_CONNECTED_BIT)
        {
            xEventGroupClearBits(wifi_event, WIFI_CONNECTED_BIT);
            /* 已联网：保持运行，等待后续可能的断线事件 */
        }
        else if (bits & WIFI_FAIL_BIT)
        {
            xEventGroupClearBits(wifi_event, WIFI_FAIL_BIT);
            ESP_LOGI(TAG, "reconnecting to SSID:%s ...", DEFAULT_SSID);
            vTaskDelay(pdMS_TO_TICKS(2000));
            esp_wifi_connect();
        }
    }
}

EventGroupHandle_t wifi_get_event_group(void)
{
    return wifi_event;
}
