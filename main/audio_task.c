/**
 * @file    audio_task.c
 * @brief   音频播报任务实现
 *
 * @note    消费 app_msg 的 audio_q，收到 AUDIO_EVT_WELCOME / DENIED / ENROLL_OK
 *          时通过 I2S → ES8311 播放提示音。
 *          WELCOME→open.pcm（开门/欢迎），ENROLL_OK→re.pcm（注册成功），
 *          DENIED(陌生人)→leave.pcm。
 */
#include "audio_task.h"
#include "app_msg.h"         // audio_q / audio_msg_t / audio_evt_t（main_ctrl 已发事件）
#include "i2s.h"             // i2s_driver_init / i2s_play_pcm
#include "es8311_codec.h"    // es8311_codec_init（ES8311 芯片初始化，依赖 i2c_init）
#include "pca9557.h"         // pca9557_set_output_state：PA_EN 功放使能（IO1）
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "audio_task";

/* 内嵌 PCM 起始/结束符号：由 CMakeLists 的 EMBED_FILES 链接产生 */
extern const uint8_t open_pcm_start[] asm("_binary_open_pcm_start");
extern const uint8_t open_pcm_end[] asm("_binary_open_pcm_end");
extern const uint8_t re_pcm_start[] asm("_binary_re_pcm_start");
extern const uint8_t re_pcm_end[] asm("_binary_re_pcm_end");
extern const uint8_t leave_pcm_start[] asm("_binary_leave_pcm_start");
extern const uint8_t leave_pcm_end[] asm("_binary_leave_pcm_end");

/**
 * @brief 音频播报任务：消费 audio_q，按事件播放对应提示音
 */
static void audio_task(void *arg)
{
    audio_msg_t msg;

    while (true)
    {
        if (xQueueReceive(audio_q, &msg, portMAX_DELAY))
        {
            /* 按事件选提示音：
             *   WELCOME(识别到/开门)   -> open.pcm
             *   ENROLL_OK(注册成功)     -> re.pcm
             *   DENIED(陌生人)          -> leave.pcm */
            const uint8_t *data = NULL;
            size_t len = 0;
            switch (msg.evt)
            {
                case AUDIO_EVT_WELCOME:
                    data = open_pcm_start;
                    len = (size_t)(open_pcm_end - open_pcm_start);
                    break;
                case AUDIO_EVT_ENROLL_OK:
                    data = re_pcm_start;
                    len = (size_t)(re_pcm_end - re_pcm_start);
                    break;
                case AUDIO_EVT_DENIED:
                    data = leave_pcm_start;
                    len = (size_t)(leave_pcm_end - leave_pcm_start);
                    break;
                default:
                    data = NULL;
                    len = 0;
                    break;
            }
            if (data && len > 0)
            {
                ESP_LOGI(TAG, "audio event=%d, play %u bytes", (int)msg.evt, (unsigned)len);
                esp_err_t ret = i2s_play_pcm(data, len);
                if (ret != ESP_OK)
                {
                    ESP_LOGE(TAG, "play pcm failed ret=%d", (int)ret);
                }
            }
            /* 每播一段后稍作等待再处理下一事件，避免提示音重叠 */
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
}

/**
 * @brief 初始化音频（I2S + ES8311）并启动音频播报任务
 */
esp_err_t audio_task_init(void)
{
    /* 0. 开启喇叭功放 PA_EN（PCA9557 IO1，初始为 0=关闭，否则 I2S 给了数据也不出声） */
    {
        ESP_LOGI(TAG, "enable PA (PCA9557 IO1=1)");
        esp_err_t pa = pca9557_set_output_state(1, 1);
        if (pa != ESP_OK)
        {
            ESP_LOGE(TAG, "pca9557_set_output_state(PA_EN) failed: %s", esp_err_to_name(pa));
            return pa;
        }
    }

    /* 1. I2S 外设（16kHz/16bit/立体声，MCLK/BCLK/WS/DOUT 见 i2s.h） */
    esp_err_t ret = i2s_driver_init();
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "i2s_driver_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* 2. ES8311 编解码芯片（经 I2C，需 i2c_init 先执行） */
    ret = es8311_codec_init();
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "es8311_codec_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* 3. 创建播报任务 */
    BaseType_t ok = xTaskCreate(audio_task, "audio_task", 4096, NULL, 5, NULL);
    if (ok != pdPASS)
    {
        ESP_LOGE(TAG, "create audio_task failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "audio_task started (open=%u, re=%u, leave=%u bytes)",
             (unsigned)(open_pcm_end - open_pcm_start),
             (unsigned)(re_pcm_end - re_pcm_start),
             (unsigned)(leave_pcm_end - leave_pcm_start));
    return ESP_OK;
}
