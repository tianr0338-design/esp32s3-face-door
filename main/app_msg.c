#include "app_msg.h"

/* 全局队列句柄定义（对应 app_msg.h 中的 extern 声明，供各 task 共享访问） */
QueueHandle_t cmd_q = NULL;
QueueHandle_t result_q = NULL;
QueueHandle_t gui_q = NULL;
QueueHandle_t audio_q = NULL;
QueueHandle_t mqtt_out_q = NULL;

/**
 * @brief 创建模块间共享的 5 个 FreeRTOS 队列
 *
 * 这些队列是架构图中各任务通信的通道：
 *   - cmd_q       : voice_task / button_task -> main_ctrl（命令）
 *   - result_q    : face_task -> main_ctrl（识别 / 注册结果）
 *   - gui_q       : main_ctrl -> gui_task（界面更新 / 识别结果显示）
 *   - audio_q     : main_ctrl -> audio_task（播放提示音）
 *   - mqtt_out_q  : main_ctrl -> net_task（上报告警 / 日志）
 *
 * 队列长度统一取 5（命令 / 结果类流量很小，缓冲 5 条足够）。
 * 应在任何使用这些队列的任务创建之前调用本函数。
 */
void app_msg_init(void)
{
    cmd_q = xQueueCreate(5, sizeof(cmd_msg_t));
    result_q = xQueueCreate(5, sizeof(result_msg_t));
    gui_q = xQueueCreate(5, sizeof(gui_msg_t));
    audio_q = xQueueCreate(5, sizeof(audio_msg_t));
    mqtt_out_q = xQueueCreate(5, sizeof(mqtt_msg_t));
}
