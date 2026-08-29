/**
 * @file    audio_task.h
 * @brief   音频播报任务对外接口
 *
 * @note    门禁系统"识别→播报"：main_ctrl 在识别到人脸/陌生人后往 audio_q
 *          发 AUDIO_EVT_WELCOME / AUDIO_EVT_DENIED / AUDIO_EVT_ENROLL_OK，
 *          本任务消费 audio_q 并通过 ES8311 + I2S 播放提示音。
 *
 *          必须已在 main.c 完成 i2c_init() 后再调用 audio_task_init()。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化音频（I2S + ES8311）并启动音频播报任务
 * @return ESP_OK 成功；其他值失败（详见日志）
 */
esp_err_t audio_task_init(void);

#ifdef __cplusplus
}
#endif
