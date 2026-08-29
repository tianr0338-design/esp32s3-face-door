#ifndef __MQTT_TASK_H
#define __MQTT_TASK_H

#include "esp_err.h"

/**
 * @brief 启动 MQTT 上报任务（巴法云 Bemfa）
 *
 * 任务内部先等待 WiFi 连接就绪（阻塞于 wifi_get_event_group 的 WIFI_CONNECTED_BIT），
 * 再连接 MQTT broker；连接成功后：
 *   - 持续消费 mqtt_out_q，把识别 / 告警 / 注册结果 publish 到上报主题
 *     （main_ctrl 已将人脸结果扇入 mqtt_out_q）；
 *   - 订阅下行指令主题（MNhHux3wH001），解析手机 / 网页下发的
 *     register / recognize / delete_all 命令，经 who_remote_trigger() 注入
 *     who 的 AI 任务事件链执行对应动作。
 *
 * 依赖：
 *   - app_msg_init()（mqtt_out_q 已建，who_remote_trigger 声明于 app_msg.h）
 *   - wifi_sta_init() 已启动（WiFi 事件组存在）
 * 建议在 main.c 中 app_msg_init() 之后、app_human_face_recognition() 之前调用。
 */
void mqtt_task_start(void);

#endif
