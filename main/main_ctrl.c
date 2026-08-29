#include "main_ctrl.h"
#include "app_msg.h"            // 队列句柄 + 消息结构体（result/cmd/audio/mqtt）
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include <stdio.h>              // snprintf
#include <string.h>            // strncpy

static const char* MAIN_CTRL_TAG = "main_ctrl";

// 任务栈 / 优先级 / 运行核心（与 who 文件 AI 任务错开核心，减少抢占）
#define MAIN_CTRL_STACK  (4096)
#define MAIN_CTRL_PRIO   (5)
#define MAIN_CTRL_CORE   (1)

/* 状态去重：记录上次向 mqtt_out_q 投递时的识别状态，仅在状态变化时上报，
   避免摄像头前有人时每帧都 publish 造成 MQTT 刷屏。
   归一规则：>=0 表示已知人脸 N；-1 表示陌生人(有脸但不匹配)；-2 表示未检测到脸 */
static int s_last_mqtt_state = -2;

/**
 * @brief main_ctrl 中枢任务：系统中所有"结果"与"命令"的汇聚点
 *
 *  - result_q：识别结果（来自 who 文件 AI 链路，已在其识别成功分支投递）
 *  - cmd_q   ：控制命令（来自 voice_task / button，后续把按键改走此处）
 *
 *  拿到识别结果后，统一扇出到三条输出队列，由 GUI / 音频 / MQTT 三个 task 各自消费：
 *      result_q ──► gui_q / audio_q / mqtt_out_q
 *  这样 face_task 只管"识别"，具体"怎么展示 / 播什么音 / 上报什么"全部收口在 main_ctrl。
 */
static void main_ctrl_task(void *arg)
{
    result_msg_t res;
    cmd_msg_t    cmd;

    ESP_LOGI(MAIN_CTRL_TAG, "main_ctrl 任务启动，等待 result_q / cmd_q 消息");

    while (1)
    {
        // 1) 识别结果：阻塞 100ms，超时即让出 CPU 去轮询 cmd_q（避免单队列死等）
        if (xQueueReceive(result_q, &res, pdMS_TO_TICKS(100)) == pdTRUE)
        {

            // —— 扇出到 GUI ——（每帧刷新保持画面，行为不变）
            gui_msg_t gmsg;
            gmsg.evt = (res.id >= 0) ? GUI_EVT_RECOGNIZED : GUI_EVT_UNKNOWN;
            strncpy(gmsg.text, res.name, sizeof(gmsg.text) - 1);
            gmsg.text[sizeof(gmsg.text) - 1] = '\0';
            xQueueSend(gui_q, &gmsg, 0);

            // —— 扇出到 音频 ——（音频任务尚未实现，每帧投递无害）
            audio_msg_t amsg;
            amsg.evt = (res.id >= 0) ? AUDIO_EVT_WELCOME : AUDIO_EVT_DENIED;
            xQueueSend(audio_q, &amsg, 0);

            // —— 扇出到 MQTT —— 仅在识别"状态"变化时上报，避免每帧刷屏
            //   状态归一：>=0 已知人脸 N；-1 陌生人(有脸不匹配)；-2 未检测到脸
            int new_state;
            if (res.id >= 0)
            {
                new_state = res.id;
            }
            else if (res.similarity > 0.0f)
            {
                new_state = -1;
            }
            else
            {
                new_state = -2;
            }

            if (new_state != s_last_mqtt_state)
            {
                s_last_mqtt_state = new_state;

                mqtt_msg_t mmsg;
                mmsg.evt = (res.id >= 0) ? MQTT_EVT_LOG : MQTT_EVT_ALARM;
                {
                    // 先把 similarity 格式化成定长字符串，避免 -Wformat-truncation
                    // 对 "%.2f" 的保守长度估算（可能按数百字节计）触发编译错误
                    char sim_buf[16];
                    snprintf(sim_buf, sizeof(sim_buf), "%.2f", res.similarity);
                    if (res.id >= 0)
                    {
                        snprintf(mmsg.payload, sizeof(mmsg.payload),
                                 "recognized id=%d sim=%s name=%s",
                                 res.id, sim_buf, res.name);
                    }
                    else
                    {
                        snprintf(mmsg.payload, sizeof(mmsg.payload),
                                 "unknown face sim=%s", sim_buf);
                    }
                }
                xQueueSend(mqtt_out_q, &mmsg, 0);

                ESP_LOGI(MAIN_CTRL_TAG, "结果已分发(状态变化): id=%d sim=%.2f name=%s",
                         res.id, res.similarity, res.name);
            }
        }

        // 2) 控制命令：非阻塞轮询（目前 button 仍直接走 face_db，此处先占位）
        if (xQueueReceive(cmd_q, &cmd, 0) == pdTRUE)
        {
            // TODO: 下一步把 button 的注册/清空/开门改成经 cmd_q 进入此处统一处理
            ESP_LOGI(MAIN_CTRL_TAG, "收到命令 cmd=%d name=%s（管线未接，占位）",
                     (int)cmd.type, cmd.name);
        }
    }
}

void main_ctrl_start(void)
{
    xTaskCreatePinnedToCore(main_ctrl_task, "main_ctrl", MAIN_CTRL_STACK, NULL,
                            MAIN_CTRL_PRIO, NULL, MAIN_CTRL_CORE);
}
