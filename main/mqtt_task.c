#include "mqtt_task.h"
#include "app_msg.h"        // mqtt_out_q / mqtt_msg_t 等队列与消息定义
#include "gui_task.h"       // gui_set_mqtt_status（连接状态上屏）
#include "wifi_config.h"    // wifi_get_event_group / WIFI_CONNECTED_BIT（等 WiFi 就绪）
#include "mqtt_client.h"    // esp_mqtt_client_* 系列 API
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>         // strlen
#include <stdbool.h>        // bool

static const char *TAG = "MQTT_TASK";

/**
 * @brief 解析 MQTT 下行指令（来自手机 / 网页）
 *
 *  支持命令（大小写敏感匹配，参数用冒号分隔）：
 *    register[:名称] / enroll / add   → 注册当前人脸（可带名称，如 register:Alice）
 *    recognize     / rec / identify   → 识别当前人脸一次
 *    delete_all    / clear            → 清空所有人脸
 *
 *  命令统一经 who_remote_trigger() 注入 who 的 AI 任务事件链，
 *  由 task_process_ai 在检测到人脸时消费当前帧 + 关键点执行。
 */
static void mqtt_parse_command(const char *data)
{
    char buf[64];
    strncpy(buf, data, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    /* 拆分 "命令词:参数" */
    char *colon = strchr(buf, ':');
    char *name = NULL;
    if (colon != NULL)
    {
        *colon = '\0';
        name = colon + 1;
        while (*name == ' ') { name++; }
    }

    /* 去尾随空白 / 回车 / 换行 */
    char *p = buf + strlen(buf);
    while (p > buf && (p[-1] == ' ' || p[-1] == '\r' || p[-1] == '\n')) { p--; *p = '\0'; }
    if (name != NULL)
    {
        char *q = name + strlen(name);
        while (q > name && (q[-1] == ' ' || q[-1] == '\r' || q[-1] == '\n')) { q--; *q = '\0'; }
    }

    if (strcmp(buf, "register") == 0 || strcmp(buf, "enroll") == 0 || strcmp(buf, "add") == 0)
    {
        who_remote_trigger(CMD_ENROLL, name);
    }
    else if (strcmp(buf, "recognize") == 0 || strcmp(buf, "rec") == 0 || strcmp(buf, "identify") == 0)
    {
        who_remote_trigger(CMD_RECOGNIZE, NULL);
    }
    else if (strcmp(buf, "delete_all") == 0 || strcmp(buf, "clear") == 0)
    {
        who_remote_trigger(CMD_DELETE_ALL, NULL);
    }
    else
    {
        ESP_LOGW(TAG, "未知指令: %s", buf);
    }
}

/* ============ 巴法云 (Bemfa) 连接信息 ============
 * - broker : bemfa.com，TCP 端口 9501
 * - client_id : 即 ApiKey（用户提供的私钥），作为 MQTT 连接唯一标识
 * - topic  : 上报主题，设备 publish / subscribe 都用它
 * 注意：巴法云仅用 client_id 鉴权，无需 username / password。 */
#define MQTT_BROKER_URI     "mqtt://bemfa.com:9501"
#define MQTT_CLIENT_ID      "1cf70177591344d1813f7d2da11bc39d"
#define MQTT_TOPIC          "JQGnJEmHk002"          // 上报主题（设备 publish 识别/告警结果）
#define MQTT_CMD_TOPIC      "MNhHux3wH001"          // 下行指令主题（手机/网页 publish 命令，设备 subscribe）
#define MQTT_QOS            (1)

/* 任务栈 / 优先级 / 运行核心：与 AI 识别任务错开核心(CPU1)，不抢占识别算力 */
#define MQTT_TASK_STACK     (4096)
#define MQTT_TASK_PRIO      (4)
#define MQTT_TASK_CORE      (1)

static esp_mqtt_client_handle_t s_client   = NULL;
static bool                     s_connected = false;

/**
 * @brief MQTT 事件回调：仅关心连接 / 断开 / 收到数据 / 错误四类
 */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;     /* 未使用，抑制 -Wunused-parameter */
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = event->client;

    switch ((esp_mqtt_event_id_t)event_id)
    {
        case MQTT_EVENT_CONNECTED:
            s_connected = true;
            ESP_LOGI(TAG, "MQTT connected");
            gui_set_mqtt_status(MQ_ON);
            /* 订阅下行指令主题：手机 / 网页经此向设备下发 register/recognize/delete_all。
               与上报主题(JQGnJEmHk002)分离，避免自己收回声。 */
            esp_mqtt_client_subscribe(client, MQTT_CMD_TOPIC, MQTT_QOS);
            ESP_LOGI(TAG, "subscribed cmd topic=%s", MQTT_CMD_TOPIC);
            break;

        case MQTT_EVENT_DISCONNECTED:
            s_connected = false;
            ESP_LOGI(TAG, "MQTT disconnected");
            gui_set_mqtt_status(MQ_OFF);
            break;

        case MQTT_EVENT_DATA:
        {
            /* topic / data 均不保证以 \0 结尾，先拷贝到本地缓冲再解析 */
            char topic_buf[64];
            int tlen = (event->topic_len < (int)sizeof(topic_buf) - 1)
                       ? event->topic_len : (int)sizeof(topic_buf) - 1;
            memcpy(topic_buf, event->topic, tlen);
            topic_buf[tlen] = '\0';

            char data_buf[64];
            int dlen = (event->data_len < (int)sizeof(data_buf) - 1)
                       ? event->data_len : (int)sizeof(data_buf) - 1;
            memcpy(data_buf, event->data, dlen);
            data_buf[dlen] = '\0';

            ESP_LOGI(TAG, "MQTT DATA topic=%s, data=%s", topic_buf, data_buf);

            /* 仅处理下行指令主题；其它主题（如上报回显）忽略 */
            if (strcmp(topic_buf, MQTT_CMD_TOPIC) == 0)
            {
                mqtt_parse_command(data_buf);
            }
            break;
        }

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "MQTT error");
            break;

        default:
            break;
    }
}

/**
 * @brief MQTT 任务主体
 *   1) 等 WiFi 拿到 IP（避免无网络时反复连接失败）
 *   2) 连接 Bemfa broker（仅 client_id 鉴权）
 *   3) 循环消费 mqtt_out_q，连接状态下 publish
 */
static void mqtt_task(void *arg)
{
    /* 1) 等 WiFi 就绪：阻塞直到 WIFI_CONNECTED_BIT 置位 */
    EventGroupHandle_t wifi_eg = wifi_get_event_group();
    if (wifi_eg != NULL)
    {
        xEventGroupWaitBits(wifi_eg, WIFI_CONNECTED_BIT,
                            pdFALSE, pdTRUE, portMAX_DELAY);
    }
    ESP_LOGI(TAG, "WiFi ready, starting MQTT client");
    gui_set_mqtt_status(MQ_CONNECTING);

    /* 2) 初始化并启动 MQTT 客户端 */
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri  = MQTT_BROKER_URI,
        .credentials.client_id = MQTT_CLIENT_ID,
    };
    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        vTaskDelete(NULL);
        return;
    }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);

    /* 3) 消费 mqtt_out_q，连接状态下上报 */
    mqtt_msg_t msg;
    while (1)
    {
        if (xQueueReceive(mqtt_out_q, &msg, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            if (s_connected && s_client != NULL)
            {
                int msg_id = esp_mqtt_client_publish(s_client, MQTT_TOPIC,
                                                    msg.payload, (int)strlen(msg.payload),
                                                    MQTT_QOS, 0);
                if (msg_id < 0)
                {
                    ESP_LOGE(TAG, "publish failed: %s", msg.payload);
                }
                else
                {
                    ESP_LOGI(TAG, "published(%d): %s", msg_id, msg.payload);
                }
            }
            else
            {
                /* 未连接时丢弃（mqtt_out_q 仅缓冲 5 条，避免堆积）；
                   也可改为本地缓存待重连后补发，但门禁场景实时性优先，丢弃即可。 */
                ESP_LOGW(TAG, "drop (not connected): %s", msg.payload);
            }
        }
    }
}

void mqtt_task_start(void)
{
    xTaskCreatePinnedToCore(mqtt_task, "mqtt_task",
                            MQTT_TASK_STACK, NULL,
                            MQTT_TASK_PRIO, NULL, MQTT_TASK_CORE);
}
