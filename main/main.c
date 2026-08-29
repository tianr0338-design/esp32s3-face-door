/**
 * @file    main.c
 * @brief   主程序入口：初始化 I2C、PCA9557、LCD 与 DVP 摄像头（GC0308），
 *          随后启动基于 ESP-DL 的人脸识别应用（检测/注册/识别/清空）。
 *
 * @note    使用说明：
 *          - 初始化顺序：i2c_init -> pca9557_init -> lcd_init -> camera_init
 *            -> app_human_face_recognition（有先后依赖，不可颠倒）
 *          - 摄像头电源（DVP_PWDN）由 PCA9557 扩展 IO 第 2 位控制，
 *            camera_init() 内部会拉低上电
 *          - SCCB 控制线复用 I2C0（SIOD=GPIO1 / SIOC=GPIO2），须先 i2c_init()
 *          - 屏幕方向由 lcd.h 的 LCD_ORIENTATION 宏决定（横屏 480x320 / 竖屏
 *            320x480），摄像头按 QVGA(320x240) 采集，由 AI 模块整帧显示
 *          - 人脸识别操作（BOOT 按键，GPIO0）：
 *              - 长按(>1秒)：注册当前人脸到 Flash
 *              - 单击：识别人脸
 *              - 双击：清空所有人脸数据
 *          - 人脸数据保存在 Flash 分区表 "storage" 分区（见 partitions.csv）
 *          - I2C 必须使用新版驱动（i2c.h 中 I2C_VERSION_2，配套 IDF 5.5）
 */

#include "camera.h"            // 自定义摄像头头文件，提供 camera_init、camera_lcd_start 函数声明
#include "freertos/FreeRTOS.h" // FreeRTOS 内核头文件，提供任务、延时等接口
#include "freertos/task.h"     // FreeRTOS 任务头文件，提供 vTaskDelay 等任务函数
#include "i2c.h"               // 自定义 I2C 头文件，提供 i2c_init 函数声明
#include "lcd.h"               // 自定义 LCD 头文件，提供 lcd_init 函数声明
#include "pca9557.h"           // 自定义 PCA9557 头文件，提供 pca9557_init 函数声明
#include "who_human_face_recognition.hpp" // 人脸识别应用头文件，提供 app_human_face_recognition 函数声明
#include "app_msg.h"                   // 模块间共享通信层：队列句柄 + 消息结构体 + app_msg_init
#include "gui_task.h"                  // LVGL 显示任务：gui_task_start
#include "main_ctrl.h"                 // 中枢任务：main_ctrl_start()
#include "audio_task.h"                // 音频播报：audio_task_init
#include "wifi_config.h"                 // WiFi STA：wifi_sta_init（连接 AP + 状态上抛 GUI）
#include "mqtt_task.h"                    // MQTT 上报（巴法云）：mqtt_task_start
#include "time_sync.h"                    // 网络校时（SNTP）：time_sync_init，给主界面时钟供时
#include "nvs_flash.h"                 // WiFi / 配网信息依赖，需在 esp_wifi_init 之前初始化
#include "esp_heap_caps.h"             // 内存体检：heap_caps_get_free_size / get_largest_free_block
#include <stdio.h>             // 标准输入输出头文件，提供 printf 等函数

/**
 * @brief 应用主函数：程序入口，初始化硬件并启动人脸识别应用
 */
void app_main(void)
{
    // NVS：WiFi 配网信息与系统参数依赖，必须在 esp_wifi_init() 之前初始化
    esp_err_t nvs_ret = nvs_flash_init();
    if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_ret = nvs_flash_init();
    }
    if (nvs_ret != ESP_OK)
    {
        printf("nvs_flash_init failed, ret = %d\n", nvs_ret);
    }

    // 初始化 I2C
    esp_err_t ret = i2c_init(); // 调用自定义 i2c_init 初始化 I2C 总线（新版驱动），返回错误码
    if (ret != ESP_OK)          // 判断 I2C 初始化是否成功
    {
        printf("i2c_init failed, ret = %d\n", ret); // 初始化失败时打印错误信息及错误码
        return;                                     // 失败则直接退出，不继续执行后续初始化
    }

    // 初始化 PCA9557 IO 扩展芯片
    ret = pca9557_init(); // 初始化 PCA9557（LCD_CS / DVP_PWDN 等控制 IO），返回错误码
    if (ret != ESP_OK)    // 判断 PCA9557 初始化是否成功
    {
        printf("pca9557_init failed, ret = %d\n", ret); // 初始化失败时打印错误信息及错误码
        return;                                         // 失败则直接退出
    }

    // 初始化 LCD 显示屏
    ret = lcd_init();  // 初始化 ST7796 液晶屏（SPI 接口），返回错误码
    if (ret != ESP_OK) // 判断 LCD 初始化是否成功
    {
        printf("lcd_init failed, ret = %d\n", ret); // 初始化失败时打印错误信息及错误码
        return;                                     // 失败则直接退出
    }

    // 设置 LCD 显示屏背景颜色为黑色（与源工程保持一致）
    lcd_set_color(0);

    // 延时，等待摄像头模块上电稳定
    vTaskDelay(1000 / portTICK_PERIOD_MS); // 延时 1000 毫秒

    // 初始化摄像头（内部打开 DVP_PWDN 电源、配置 esp_camera、检测 GC0308）
    ret = camera_init(); // 调用自定义 camera_init 初始化摄像头，返回错误码
    if (ret != ESP_OK)   // 判断摄像头初始化是否成功
    {
        printf("camera_init failed, ret = %d\n", ret); // 初始化失败时打印错误信息及错误码
        return;                                        // 失败则直接退出
    }

    // 创建模块间共享队列（cmd / result / audio / mqtt_out / gui），供后续 task 接入
    app_msg_init();

    // 启动 LVGL 显示任务：LVGL 接管屏幕（蓝底白字状态 UI）
    // 依赖：lcd_init() 已初始化 panel/io 句柄，app_msg_init() 已创建 gui_q
    ret = gui_task_start();
    if (ret != ESP_OK)
    {
        printf("gui_task_start failed, ret = %d\n", ret);
    }

    // 启动 WiFi STA：连接 AP，状态经 gui_set_network_status 显示到 LVGL 状态栏。
    // 任务内部循环保活、断线 2s 退避自动重连；绑核1（与摄像头同核，不抢占 AI 核心0）。
    // 依赖：nvs_flash_init()（上方已执行）+ gui_task_start()（GUI 已就绪可接收状态）。
    if (xTaskCreatePinnedToCore((TaskFunction_t)wifi_sta_init, "wifi_task",
                                4 * 1024, NULL, 4, NULL, 1) != pdPASS)
    {
        printf("wifi_task create failed\n");
    }

    // 启动 MQTT 上报任务（巴法云）：内部先等 WiFi 拿到 IP，再连接 broker，
    // 之后持续消费 mqtt_out_q，把识别 / 告警结果 publish 到上报主题。
    // 依赖：wifi_sta_init 已建好 WiFi 事件组（供其等待联网）、app_msg_init 已建 mqtt_out_q。
    mqtt_task_start();

    // 启动 SNTP 网络校时（非阻塞）：WiFi 拿到 IP 后后台同步北京时间，
    // 主界面时钟/页脚随之从死时间翻成实时走动时间。
    time_sync_init();

    // 初始化人脸特征库：创建识别器、挂载 "storage" 分区、从 Flash 加载已注册人脸
    // 必须在 app_human_face_recognition() 之前执行，ai_task 识别时依赖它
    face_db_init();

    // 启动中枢任务 main_ctrl：消费 result_q / cmd_q，把识别结果扇出到
    // audio_q / mqtt_out_q（对应 audio_task / net_task）
    // 必须在 app_human_face_recognition() 之前创建，确保队列有接收方
    main_ctrl_start();

    // 启动音频播报任务：初始化 I2S + ES8311，消费 audio_q 播报"欢迎/拒绝/注册成功"提示音
    // 依赖：i2c_init() 已执行（ES8311 芯片经 I2C 初始化），main_ctrl 已能往 audio_q 发事件
    {
        esp_err_t ar = audio_task_init();
        if (ar != ESP_OK)
        {
            printf("audio_task_init failed, ret = %d\n", ar);
        }
    }


    // 启动人脸识别应用：创建采集、AI 检测识别、LCD 显示、按键检测等任务
    app_human_face_recognition();

    // 【内存体检】各任务跑起来 3 秒后打印一次内存余量，便于确认刷屏所需内存是否留足。
    // 关注 "internal largest"：SPI 从 PSRAM 缓冲刷屏时要在内部 SRAM 抠 priv TX buffer，
    // 该值若长期低于几 KB 就可能再次出现 "Failed to allocate priv TX buffer" → 屏冻结。
    // （根治手段见 gui_task.c 中 disp_cfg.flags.buff_dma 的注释：draw buffer 放内部 DMA 内存）
    vTaskDelay(3000 / portTICK_PERIOD_MS);
    printf("[MEM] internal: free=%u B, largest=%u B | psram: free=%u B\n",
           (unsigned int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned int)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
