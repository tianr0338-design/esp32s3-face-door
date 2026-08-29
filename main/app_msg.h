#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============ 1) 命令：voice_task / button_task -> main_ctrl ============ */
typedef enum
{
    CMD_NONE = 0,
    CMD_ENROLL,        // 注册当前人脸
    CMD_RECOGNIZE,     // 识别人脸
    CMD_DELETE_ALL,    // 清空所有人脸
    CMD_OPEN_DOOR      // 开门（继电器 / 锁）
} cmd_type_t;

typedef struct
{
    cmd_type_t type;
    char name[32];     // 注册时的人脸名称
} cmd_msg_t;

/* ============ 2) 结果：face_task -> main_ctrl ============ */
/* 字段对齐 esp-who face_info_t：id / name / similarity */
typedef struct
{
    int id;            // >=0 命中已注册人脸；-1 表示未识别（陌生人）
    float similarity;  // 相似度分数 0~1
    char name[32];     // 命中人脸的名称
} result_msg_t;

/* ============ 3) GUI 更新：main_ctrl -> gui_task ============ */
typedef enum
{
    GUI_EVT_IDLE = 0,
    GUI_EVT_RECOGNIZED,
    GUI_EVT_UNKNOWN,
    GUI_EVT_ENROLL_OK,
    GUI_EVT_ENROLL_FAIL,
    GUI_EVT_PROMPT      // 自由文本提示（来自 who 的 set_lcd_info，经 task_process_lcd 转发到 gui_q）
} gui_evt_t;

typedef struct
{
    gui_evt_t evt;
    char text[32];
} gui_msg_t;

/* ============ 4) 音频播放：main_ctrl -> audio_task ============ */
typedef enum
{
    AUDIO_EVT_NONE = 0,
    AUDIO_EVT_WELCOME,   // 欢迎光临
    AUDIO_EVT_DENIED,     // 拒绝（陌生人）
    AUDIO_EVT_ENROLL_OK   // 注册成功提示
} audio_evt_t;

typedef struct
{
    audio_evt_t evt;
} audio_msg_t;

/* ============ 5) MQTT 上报：main_ctrl -> net_task ============ */
typedef enum
{
    MQTT_EVT_LOG = 0,
    MQTT_EVT_ALARM      // 告警（如陌生人出现）
} mqtt_evt_t;

typedef struct
{
    mqtt_evt_t evt;
    char payload[128];   // 扩到 128：避免 main_ctrl 拼装 "recognized ... name=..." 时触发 -Wformat-truncation
} mqtt_msg_t;

/* ============ 全局队列句柄（在 app_msg.c 中定义，供各 task 共享访问）============ */
extern QueueHandle_t cmd_q;
extern QueueHandle_t result_q;
extern QueueHandle_t gui_q;
extern QueueHandle_t audio_q;
extern QueueHandle_t mqtt_out_q;

/* ============ 初始化：创建 5 个队列 ============ */
void app_msg_init(void);

/* ============ 人脸库接口（带 mutex 保护；第 2 小步在 face_db.cpp 中实现）============ */
esp_err_t face_db_init(void);
int face_db_enroll(const uint16_t *frame, int h, int w,
                   const int *landmarks, int lmk_num, const char *name);
int face_db_recognize(const uint16_t *frame, int h, int w, const int *landmarks, int lmk_num,
                      int *out_id, float *out_sim, char *out_name, int name_len);
int face_db_delete_all(void);
int face_db_count(void);

/* ============ 远程指令（MQTT 下行）接口 ============
 * 由 mqtt_task 解析下行指令后调用，将命令注入 who 的 AI 任务事件链，
 * 与按键事件走同一套处理分支（在检测到人脸时消费当前帧 + 关键点执行）。
 *   type : CMD_ENROLL / CMD_RECOGNIZE / CMD_DELETE_ALL
 *   name : 注册时的人脸名称，可传 NULL（= 默认名 Person_N）；识别/清空忽略 */
void who_remote_trigger(cmd_type_t type, const char *name);

#ifdef __cplusplus
}
#endif
