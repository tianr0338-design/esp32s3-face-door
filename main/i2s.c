/**
 * @file i2s.c
 * @brief I2S 音频外设驱动源文件
 *
 * 功能说明：
 *   1. 本文件实现了 I2S 标准模式发送通道的初始化（主模式、16bit、立体声），
 *      配置 MCLK/BCLK/WS/DOUT 引脚，并与 ES8311 编解码芯片的采样率对齐；
 *   2. 提供 i2s_play_pcm()：把一段 PCM 数据（如 open.pcm / re.pcm）写入 I2S，
 *      配合 ES8311 播放提示音（由 audio_task 按识别事件调用）。
 *
 * 使用说明：
 *   - 初始化顺序：先调用 i2s_driver_init()，再调用 es8311_codec_init()
 *     （两者无 I2C 依赖关系，但 ES8311 芯片初始化依赖 I2C，需确保 i2c_init()
 *     已先执行）；之后 audio_task 调 i2s_play_pcm() 播放提示音。
 *
 * @note 提示音 PCM（open.pcm / re.pcm）由 audio_task.c 通过 EMBED_FILES 符号播放。
 */

#include "i2s.h"                 /* 自定义 I2S 头文件，提供引脚宏、采样率宏与函数声明 */
#include "freertos/FreeRTOS.h"   /* FreeRTOS 内核头文件，提供任务、延时等接口 */
#include "freertos/task.h"       /* FreeRTOS 任务头文件，提供 xTaskCreate、vTaskDelay 等 */
#include "esp_log.h"             /* ESP 日志头文件，提供 ESP_LOGE、ESP_LOGI 等宏 */
#include "esp_check.h"           /* ESP 检查头文件，提供 ESP_ERROR_CHECK 等宏 */
#include <stdio.h>               /* 标准输入输出头文件，提供 printf 等函数 */

/* 日志标签：用于 ESP_LOGx 系列日志输出时标识来源 */
static const char *TAG = "i2s_es8311";

/* 错误原因描述数组：下标 0 表示参数非法，下标 1 表示操作超时，
 * 配合 i2s_channel_write 返回值判断具体失败原因 */
static const char err_reason[][30] = {"input param is invalid",
                                      "operation timeout"};

/* I2S 发送通道句柄：全局静态变量，初始化后供播放任务使用 */
static i2s_chan_handle_t tx_handle = NULL;

/**
 * @brief 初始化 I2S 音频外设（标准模式发送通道）
 * @return esp_err_t 返回 ESP_OK 表示初始化成功，否则触发断言终止程序
 *
 * 功能：
 *   1. 调用 i2s_new_channel 创建 I2S 发送通道（仅发送、不接收），
 *      并设置 auto_clear 自动清除 DMA 缓冲区中的旧数据；
 *   2. 配置标准模式（Philips I2S 格式）：采样率 16kHz（与 ES8311 一致）、
 *      16bit 数据宽度、立体声双声道，映射 MCLK/BCLK/WS/DOUT 引脚；
 *   3. 设置 MCLK 倍频系数为 384（16kHz * 384 = 6.144MHz，与 ES8311 主时钟一致）；
 *   4. 调用 i2s_channel_init_std_mode 应用配置并使能发送通道。
 *
 * 注意：I2S 默认采样率为 48kHz，而 ES8311 默认采样率为 16kHz，
 *       必须将采样率调整为 16kHz 二者才能正常同步。
 */
esp_err_t i2s_driver_init(void)
{
    /* 配置 I2S 发送通道：指定 I2S 外设编号与主模式角色 */
    i2s_chan_config_t chan_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM, I2S_ROLE_MASTER);
    /* 使能自动清除功能：自动清除 DMA 缓冲区中的旧数据 */
    chan_cfg.auto_clear = true;

    /* 创建新的 I2S 通道：只创建发送通道，接收通道传 NULL 表示不使用 */
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle, NULL));

    /* 配置 I2S 标准模式参数 */
    i2s_std_config_t std_cfg = {
        /* 时钟配置：采样率 16kHz（与 ES8311 保持一致） */
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(EXAMPLE_SAMPLE_RATE),
        /* 时隙配置：16bit 数据宽度、立体声模式（左右声道） */
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        /* GPIO 引脚配置 */
        .gpio_cfg =
        {
            /* 主时钟 MCLK：用于同步数据传输，提供高精度时钟源 */
            .mclk = I2S_MCK_IO,
            /* 位时钟 BCLK：用于同步每个数据位的传输 */
            .bclk = I2S_BCK_IO,
            /* 字选择 WS：用于选择左右声道（字选择时钟） */
            .ws = I2S_WS_IO,
            /* 数据输出 DOUT：向 ES8311 发送音频数据 */
            .dout = I2S_DO_IO,
            /* 数据输入 DIN：-1 表示本示例不使用录音功能 */
            .din = I2S_DI_IO,
            /* 引脚反相标志：全部不反相，保持默认逻辑电平 */
            .invert_flags =
            {
                .mclk_inv = false, /* 主时钟不反相 */
                .bclk_inv = false, /* 位时钟不反相 */
                .ws_inv = false,   /* 字选择不反相 */
            },
        },
    };

    /* 调整主时钟倍频系数为 384：
     * 实际 MCLK 频率 = 采样率 * 384 = 16000 * 384 = 6.144MHz，
     * 与 ES8311 的主时钟输入频率匹配，保证音频采样率正确 */
    std_cfg.clk_cfg.mclk_multiple = EXAMPLE_MCLK_MULTIPLE;

    /* 初始化 I2S 通道为标准模式并应用上述全部配置 */
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle, &std_cfg));
    /* 使能 I2S 发送通道 */
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle));

    return ESP_OK;
}


/**
 * @brief 播放一段 PCM 音频数据（一次，非循环）
 * @param data PCM 数据指针（16bit 立体声，16kHz）
 * @param len  数据长度（字节）
 * @return esp_err_t ESP_OK 成功；否则失败
 *
 * 供 audio_task 在识别事件时播放提示音。i2s_channel_write 阻塞直到数据
 * 写入 DMA；实际发声由 DMA/ES8311 异步完成。
 */
esp_err_t i2s_play_pcm(const uint8_t *data, size_t len)
{
    if (!tx_handle || !data || len == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    size_t bytes_write = 0;
    esp_err_t ret = i2s_channel_write(tx_handle, data, len, &bytes_write, portMAX_DELAY);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "[audio] i2s write failed, %s",
                 err_reason[ret == ESP_ERR_TIMEOUT]);
        return ret;
    }
    if (bytes_write == 0)
    {
        ESP_LOGE(TAG, "[audio] i2s wrote 0 bytes");
        return ESP_FAIL;
    }
    return ESP_OK;
}
