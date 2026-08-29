/**
 * @file who_human_face_recognition.cpp
 * @brief 人脸识别应用主程序 — 支持人脸注册、识别和清空
 *
 * ============================================================
 * 使用说明：
 * ============================================================
 * 1. 功能概述：
 *    - 本程序实现基于ESP32-S3的实时人脸检测与识别系统
 *    - 通过摄像头采集视频帧，使用AI模型进行人脸检测和识别
 *    - 支持三种按键操作：长按注册、单击识别、双击清空
 *
 * 2. 硬件要求：
 *    - ESP32-S3开发板（需要PSRAM）
 *    - 摄像头模块（OV2640/OV3660等，支持RGB565输出）
 *    - SPI接口LCD显示屏
 *    - 按键（GPIO11）
 *
 * 3. 操作说明（通过按键操作）：
 *    - 长按(>1秒)：保存当前检测到的人脸数据到Flash分区表
 *    - 单击：识别当前检测到的人脸并在控制台显示结果
 *    - 双击：清空Flash中存储的所有人脸数据（无需检测到人脸）
 *    - 远程(MQTT下行)：向指令主题下发 register/recognize/delete_all 亦可触发上述动作
 *
 * 4. 软件架构：
 *    4个FreeRTOS任务流水线工作：
 *    a) task_process_camera：摄像头帧采集（核心1，优先级5）
 *    b) task_process_ai：AI人脸检测与识别（核心0，优先级5）
 *    c) task_process_lcd：LCD屏幕显示（核心0，优先级5）
 *    d) button_task：按键检测（核心0，优先级3）
 *
 * 5. 数据流：
 *    摄像头 → [xQueueAIFrame] → AI检测 → [xQueueLCDFrame] → LCD显示
 *                                     ↕
 *                              按键事件触发人脸注册/识别/清空
 *
 * 6. 存储说明：
 *    - 人脸数据存储在Flash的DATA分区，子类型ANY，标签"storage"
 *    - 支持写入Flash持久化和从Flash加载已注册的人脸数据
 *    - 分区表需要在menuconfig或partitions.csv中预留足够空间
 *
 * 7. 编译配置：
 *    - ESP-IDF 5.5.0
 *    - 需要在menuconfig中使能PSRAM
 *    - 需要配置摄像头和LCD的引脚
 *    - 需要配置Flash分区表（建议使用factory_8MB或自定义）
 *
 * 8. 注意事项：
 *    - AI推理需要较大栈空间，task_process_ai 栈大小设为8KB
 *    - LCD显示与Flash写入共用SPI总线，需避免同时操作
 *    - 按键事件使用互斥锁保护，线程安全
 *    - 双击清空操作不依赖于摄像头帧数据
 *
 * ============================================================
 */

// ======================== 头文件包含 ========================
#include "who_human_face_recognition.hpp"  // 人脸识别主头文件
#include "dl_image.hpp"                    // 深度学习图像处理库
#include "driver/gpio.h"                   // GPIO驱动
#include "esp_camera.h"                    // ESP32摄像头驱动
#include "esp_log.h"                       // ESP-IDF日志系统
#include "esp_heap_caps.h"                 // heap_caps_malloc：PSRAM 缩小检测缓冲
#include "face_recognition_112_v1_s16.hpp" // 人脸识别器（S16量化）
#include "face_recognition_tool.hpp"       // 人脸识别工具函数
#include "human_face_detect_mnp01.hpp"     // MNP01人脸精检测器
#include "human_face_detect_msr01.hpp"     // MSR01人脸粗检测器
#include "lcd.h"                           // 本工程 LCD 模块：LCD_WIDTH/LCD_HEIGHT 与显示接口
#include "who_ai_utils.hpp"                // AI通用工具函数
#include "app_msg.h"                        // face_db_* 接口声明（人脸库已收口至 face_db.cpp，含 mutex 保护）
#include <stdarg.h>                        // 可变参数接口：va_list/vsnprintf
#include <string.h>                        // C字符串接口：strlen/strncpy/strcmp
#include <string>                          // C++标准字符串
#include "gui_task.h"                       // gui_task_start：启动 LVGL 文字层（摄像头由 lcd_draw_picture 逐行直刷）
#include "esp_lvgl_port.h"                  // lvgl_port_lock/unlock：与 LVGL flush 互斥访问同一 SPI（防 polling 并发冲突）

// ======================== LCD 常用颜色定义（RGB565） ========================
#define WHITE 0xFFFF // 白色
#define BLACK 0x0000 // 黑色

// ======================== 日志与全局变量 ========================

/**
 * @var TAG
 * @brief 日志标签，用于ESP-IDF日志系统输出识别信息
 *
 * 所有日志输出使用此标签，便于在串口监视器中过滤
 */
static const char* TAG = "human_face_recognition";

/**
 * @var xQueueLCDFrame
 * @brief LCD显示帧队列句柄
 *
 * 用于在AI处理任务和LCD显示任务之间传递已处理的帧数据
 * 队列元素类型：camera_fb_t *（帧缓冲区指针）
 * 队列长度：1（深度1）
 */
static QueueHandle_t xQueueLCDFrame = NULL;

/**
 * @var xQueueAIFrame
 * @brief AI处理帧队列句柄
 *
 * 用于在摄像头采集任务和AI处理任务之间传递原始帧数据
 * 队列元素类型：camera_fb_t *（帧缓冲区指针）
 * 队列长度：1（深度1）
 */
static QueueHandle_t xQueueAIFrame = NULL;


// [已迁移] recognizer 实例已移至 face_db.cpp，由 face_db_init() 创建并独占持有（含 mutex 保护）

// ======================== LCD关键信息显示定义 ========================

/**
 * @def LCD_INFO_X
 * @brief 关键信息显示起始X坐标（屏幕底部）
 *
 * 摄像头图像高240px，LCD总高320px，信息显示在底部20px区域
 * 使用全宽480px显示文字
 */
#define LCD_INFO_X (0) // 信息显示起始X坐标

/**
 * @def LCD_INFO_Y
 * @brief 关键信息显示起始Y坐标（摄像头图像下方）
 */
#define LCD_INFO_Y (LCD_HEIGHT - 20) // 信息显示起始Y坐标 (300)

/**
 * @def LCD_INFO_W
 * @brief 关键信息显示区域宽度
 */
#define LCD_INFO_W (LCD_WIDTH) // 信息显示区域宽度 (480)

/**
 * @def LCD_INFO_FONT
 * @brief 关键信息字体大小
 */
#define LCD_INFO_FONT 16 // 字体大小

/**
 * @def LCD_INFO_H
 * @brief 信息显示区域高度
 */
#define LCD_INFO_H (20) // 信息显示区域高度

/**
 * @def LCD_INFO_TEXT_Y_OFFSET
 * @brief 字体在显示区域内垂直居中的Y偏移量
 *
 * 区域高20px，字体大小16px，偏移 (20-16)/2 = 2px
 */
#define LCD_INFO_TEXT_Y_OFFSET ((LCD_INFO_H - LCD_INFO_FONT) / 2) // 字体垂直居中偏移

/**
 * @def INFO_CLEAR_MS
 * @brief 信息自动清除时间（毫秒）
 *
 * 信息显示后，超过此时间自动清除
 */
#define INFO_CLEAR_MS (3000) // 自动清除时间(3秒)

/**
 * @struct lcd_info_msg_t
 * @brief LCD关键信息显示结构体
 *
 * 用于在task_process_ai和task_process_lcd之间传递需要显示的文本信息
 * 通过互斥锁保护，实现线程安全的读写操作
 */
typedef struct
{
    char text[64];        /**< 要显示的文本内容 */
    TickType_t timestamp; /**< 设置时的时间戳（用于超时清除） */
    bool active;          /**< 是否有效显示标志 */
} lcd_info_msg_t;

/**
 * @var g_lcd_info
 * @brief 全局LCD关键信息变量
 *
 * 在AI任务中设置，在LCD显示任务中读取显示
 * 通过互斥锁保护并发访问
 */
static lcd_info_msg_t g_lcd_info = {"", 0, false};

/**
 * @var lcd_info_mutex
 * @brief LCD关键信息互斥锁
 *
 * 保护g_lcd_info的并发访问
 * 在task_process_ai（写）和task_process_lcd（读/写）之间提供同步
 */
static SemaphoreHandle_t lcd_info_mutex = NULL;

/**
 * @brief 设置LCD关键信息（线程安全）
 *
 * 将格式化的文本信息写入全局lcd_info结构体，并激活显示标志。
 * 由task_process_ai在按键事件或识别结果处理时调用。
 * LCD显示任务会读取此信息并在摄像头图像右侧显示。
 *
 * @param fmt 格式化字符串（支持printf格式）
 * @param ... 可变参数（与fmt对应）
 * @return 无返回值
 *
 * @note 文本最大长度63字节，超出部分将被截断
 * @note 此函数会更新时间戳，重置3秒清除计时
 */
static void set_lcd_info(const char* fmt, ...)
{
    // 检查互斥锁是否已初始化
    if (!lcd_info_mutex)
        return;

    va_list args;
    char temp_buf[64];

    // 格式化文本
    va_start(args, fmt);
    vsnprintf(temp_buf, sizeof(temp_buf), fmt, args);
    va_end(args);

    // 线程安全地写入全局信息结构体
    if (xSemaphoreTake(lcd_info_mutex, portMAX_DELAY) == pdTRUE)
    {
        // 复制文本内容（防止缓冲区溢出）
        strncpy(g_lcd_info.text, temp_buf, sizeof(g_lcd_info.text) - 1);
        g_lcd_info.text[sizeof(g_lcd_info.text) - 1] = '\0';
        // 记录当前时间戳，用于3秒自动清除
        g_lcd_info.timestamp = xTaskGetTickCount();
        // 激活显示标志
        g_lcd_info.active = true;
        // 释放互斥锁
        xSemaphoreGive(lcd_info_mutex);
    }
}

// ======================== 按键相关定义 ========================

/**
 * @def BUTTON_GPIO
 * @brief 按键GPIO引脚定义
 *
 * 保持一致，按键连接到GPIO11
 * 按下时电平为低（0），释放时电平为高（1）
 */
#define BUTTON_GPIO GPIO_NUM_11

/**
 * @enum button_event_t
 * @brief 按键事件类型枚举
 *
 * 定义支持的按键操作事件类型
 * 由button_task检测后设置，由task_process_ai消费处理
 */
typedef enum
{
    BUTTON_EVENT_NONE = 0,     /**< 无按键事件，默认状态 */
    BUTTON_EVENT_SINGLE_CLICK, /**< 单击事件：识别人脸 */
    BUTTON_EVENT_DOUBLE_CLICK, /**< 双击事件：清空所有人脸数据 */
    BUTTON_EVENT_LONG_PRESS,   /**< 长按事件：注册人脸 */
} button_event_t;

/**
 * @enum button_state_t
 * @brief 按键状态机状态定义
 *
 * 按键检测使用有限状态机实现，包含4个状态
 * 确保准确的单击、双击和长按识别
 */
typedef enum
{
    BUTTON_STATE_IDLE,         /**< 空闲状态：等待按键按下 */
    BUTTON_STATE_PRESSED,      /**< 按下状态：检测释放或长按 */
    BUTTON_STATE_WAIT_RELEASE, /**< 等待释放状态：长按后等待松开 */
    BUTTON_STATE_WAIT_DOUBLE,  /**< 等待双击状态：检测第二次点击 */
} button_state_t;

/**
 * @var g_button_event
 * @brief 全局按键事件标志
 *
 * 使用volatile修饰，确保在中断上下文和任务间访问的一致性
 * 通过互斥锁保护，实现线程安全的读写操作
 */
static volatile button_event_t g_button_event = BUTTON_EVENT_NONE;

/**
 * @var g_remote_event / g_remote_name
 * @brief 远程指令事件（来自 MQTT 下行命令）
 *
 * 与 g_button_event 共用同一套 button_event_t 枚举与 task_process_ai 处理分支，
 * 由 mqtt_task 经 who_remote_trigger() 注入。仅在有摄像头帧 + 关键点时，
 * task_process_ai 才会消费当前帧执行注册 / 识别 / 清空。
 * g_remote_name 用于远程注册时携带的人脸名称（可能为空 = 使用默认名 Person_N）。
 */
static volatile button_event_t g_remote_event = BUTTON_EVENT_NONE;
static char g_remote_name[32];

/**
 * @var button_mutex
 * @brief 按键事件互斥锁
 *
 * 保护g_button_event的并发访问
 * 在button_task（写）和task_process_ai（读/写）之间提供同步
 */
static SemaphoreHandle_t button_mutex = NULL;

// ======================== 函数前向声明 ========================
static button_event_t get_button_event(void);
static button_event_t peek_button_event(void);
static button_event_t peek_remote_event(char *out_name);
static void get_remote_event(void);
void who_remote_trigger(cmd_type_t type, const char *name);

// =================================================================
// 按键事件管理函数
// =================================================================

/**
 * @brief 获取当前按键事件（消费模式）
 *
 * 线程安全地获取当前检测到的按键事件，并立即清除事件标志。
 * 调用此函数后，按键事件标志被重置为BUTTON_EVENT_NONE，
 * 防止同一事件被重复处理。
 *
 * @return button_event_t 返回检测到的按键事件类型
 *         - BUTTON_EVENT_NONE: 无按键事件
 *         - BUTTON_EVENT_SINGLE_CLICK: 单击事件
 *         - BUTTON_EVENT_DOUBLE_CLICK: 双击事件
 *         - BUTTON_EVENT_LONG_PRESS: 长按事件
 *
 * @note 如果互斥锁获取失败（极端情况），返回BUTTON_EVENT_NONE
 * @warning 此函数会清除事件标志，每次事件只会被消费一次
 */
static button_event_t get_button_event(void)
{
    // 初始化返回值为无事件
    button_event_t event = BUTTON_EVENT_NONE;

    /**
     * 获取互斥锁，确保对共享变量g_button_event的原子访问
     * portMAX_DELAY表示无限等待，直到获取到互斥锁
     */
    if (xSemaphoreTake(button_mutex, portMAX_DELAY) == pdTRUE)
    {
        // 读取当前按键事件值
        event = g_button_event;
        // 清除事件标志，防止重复处理
        g_button_event = BUTTON_EVENT_NONE;
        // 释放互斥锁
        xSemaphoreGive(button_mutex);
    }

    // 返回获取到的按键事件类型
    return event;
}

/**
 * @brief 查看当前按键事件（非消费模式）
 *
 * 线程安全地查看当前检测到的按键事件，但不清除事件标志。
 * 用于在不消费事件的情况下检查是否有按键事件发生，
 * 常用于非阻塞的事件轮询场景。
 *
 * @return button_event_t 返回当前检测到的按键事件类型
 *         - BUTTON_EVENT_NONE: 无按键事件
 *         - BUTTON_EVENT_SINGLE_CLICK: 单击事件
 *         - BUTTON_EVENT_DOUBLE_CLICK: 双击事件
 *         - BUTTON_EVENT_LONG_PRESS: 长按事件
 *
 * @note 此函数不会清除事件标志，事件仍然可以被后续的get_button_event()消费
 * @note 如果互斥锁获取失败，返回BUTTON_EVENT_NONE
 */
static button_event_t peek_button_event(void)
{
    // 初始化返回值为无事件
    button_event_t event = BUTTON_EVENT_NONE;

    // 获取互斥锁，读取当前按键事件值但不清除
    if (xSemaphoreTake(button_mutex, portMAX_DELAY) == pdTRUE)
    {
        // 仅读取事件值，不清除标志
        event = g_button_event;
        // 释放互斥锁
        xSemaphoreGive(button_mutex);
    }

    // 返回当前按键事件类型
    return event;
}

/**
 * @brief 设置按键事件
 *
 * 线程安全地设置按键事件标志。
 * 由button_task按键检测任务调用，将检测到的事件类型
 * 写入全局变量，供task_process_ai处理。
 *
 * @param event 要设置的按键事件类型
 *         - BUTTON_EVENT_SINGLE_CLICK: 单击事件
 *         - BUTTON_EVENT_DOUBLE_CLICK: 双击事件
 *         - BUTTON_EVENT_LONG_PRESS: 长按事件
 * @return 无返回值
 *
 * @note 此函数会覆盖之前未处理的事件
 * @note 如果互斥锁获取失败，事件设置失败（不会阻塞）
 */
static void set_button_event(button_event_t event)
{
    // 获取互斥锁，保护对g_button_event的写入操作
    if (xSemaphoreTake(button_mutex, portMAX_DELAY) == pdTRUE)
    {
        // 设置按键事件值
        g_button_event = event;
        // 释放互斥锁
        xSemaphoreGive(button_mutex);
    }
    /**
     * 注意：如果互斥锁获取失败，事件将不会被设置。
     * 在正常系统负载下，portMAX_DELAY等待不应超时。
     */
}

/**
 * @brief 查看远程指令事件（非消费模式）
 *
 * 线程安全地查看当前远程指令，并取出其携带的人脸名称（若有），
 * 但不清除事件标志，供 task_process_ai 与按键事件合并判断后统一消费。
 *
 * @param out_name 输出缓冲，远程注册时承载人脸名称；无事件时置空串
 * @return button_event_t 当前远程指令类型（BUTTON_EVENT_NONE 表示无）
 */
static button_event_t peek_remote_event(char *out_name)
{
    button_event_t e = BUTTON_EVENT_NONE;
    out_name[0] = '\0';
    if (xSemaphoreTake(button_mutex, portMAX_DELAY) == pdTRUE)
    {
        if (g_remote_event != BUTTON_EVENT_NONE)
        {
            e = g_remote_event;
            strncpy(out_name, g_remote_name, sizeof(g_remote_name) - 1);
            out_name[sizeof(g_remote_name) - 1] = '\0';
        }
        xSemaphoreGive(button_mutex);
    }
    return e;
}

/**
 * @brief 清除远程指令事件（消费模式）
 *
 * 线程安全地清除 g_remote_event 与 g_remote_name，防止重复处理。
 */
static void get_remote_event(void)
{
    if (xSemaphoreTake(button_mutex, portMAX_DELAY) == pdTRUE)
    {
        g_remote_event = BUTTON_EVENT_NONE;
        g_remote_name[0] = '\0';
        xSemaphoreGive(button_mutex);
    }
}

/**
 * @brief 远程指令注入：由 mqtt_task 解析下行命令后调用
 *
 * 将命令转换为与按键同构的 button_event_t，写入 g_remote_event；
 * 注册命令携带的 name 一并写入 g_remote_name（可为 NULL = 使用默认名）。
 * task_process_ai 在下一轮循环消费该事件，复用当前帧 + 关键点执行对应动作。
 *
 * @param type 命令类型（CMD_ENROLL / CMD_RECOGNIZE / CMD_DELETE_ALL）
 * @param name 注册时的人脸名称（可 NULL）
 */
void who_remote_trigger(cmd_type_t type, const char *name)
{
    button_event_t evt = BUTTON_EVENT_NONE;
    if (type == CMD_ENROLL)          evt = BUTTON_EVENT_LONG_PRESS;
    else if (type == CMD_RECOGNIZE)  evt = BUTTON_EVENT_SINGLE_CLICK;
    else if (type == CMD_DELETE_ALL) evt = BUTTON_EVENT_DOUBLE_CLICK;
    else return;

    if (xSemaphoreTake(button_mutex, portMAX_DELAY) == pdTRUE)
    {
        g_remote_event = evt;
        if (name != NULL)
        {
            strncpy(g_remote_name, name, sizeof(g_remote_name) - 1);
            g_remote_name[sizeof(g_remote_name) - 1] = '\0';
        }
        else
        {
            g_remote_name[0] = '\0';
        }
        xSemaphoreGive(button_mutex);
    }
    ESP_LOGI(TAG, "远程指令已注入: type=%d name=%s",
             (int)type, (name != NULL) ? name : "");
}

// =================================================================
// 按键检测任务（button_task）
// =================================================================

/**
 * @brief 按键检测任务
 *
 * 该任务负责检测按键的状态，通过四状态有限状态机
 * 实现单击、双击和长按的准确识别。
 * 使用软件消抖机制（20ms延时）确保按键检测的可靠性。
 *
 * 状态机说明：
 *   BUTTON_STATE_IDLE         → 按下 → BUTTON_STATE_PRESSED
 *   BUTTON_STATE_PRESSED      → 释放 → BUTTON_STATE_WAIT_DOUBLE
 *   BUTTON_STATE_PRESSED      → 长按超时 → 触发长按 → WAIT_RELEASE
 *   BUTTON_STATE_WAIT_DOUBLE  → 再次按下 → BUTTON_STATE_PRESSED
 *   BUTTON_STATE_WAIT_DOUBLE  → 超时 → 判定单击/双击 → IDLE
 *   BUTTON_STATE_WAIT_RELEASE → 释放 → BUTTON_STATE_IDLE
 *
 * @param arg 任务参数指针（本实现中未使用，传入NULL）
 * @return 无返回值（任务循环运行，永不返回）
 *
 * @note 任务栈大小：4KB（修复了原2KB栈溢出问题）
 * @note 优先级：3（较低优先级，避免影响AI和显示任务）
 * @note 运行核心：0（应用核心）
 * @note 轮询周期：10ms（vTaskDelay）
 * @note 消抖时间：20ms（软件延时去抖动）
 * @note 长按阈值：1000ms
 * @note 双击间隔：300ms
 */
static void button_task(void* arg)
{
    // ---- 初始化按键GPIO配置 ----

    /**
     * 创建GPIO配置结构体并初始化为零
     * gpio_config_t包含中断类型、模式、引脚掩码、上拉/下拉配置
     */
    gpio_config_t io_conf = {};

    // 禁用中断，采用轮询方式读取按键状态
    io_conf.intr_type = GPIO_INTR_DISABLE;

    // 将GPIO设置为输入模式
    io_conf.mode = GPIO_MODE_INPUT;

    /**
     * 设置引脚位掩码
     * 将1左移BUTTON_GPIO位，选中对应的GPIO引脚
     * 例如GPIO_NUM_0，则bit0=1
     */
    io_conf.pin_bit_mask = (1ULL << BUTTON_GPIO);

    // 使能内部上拉电阻，确保按键未按下时引脚为高电平
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;

    // 禁用下拉电阻
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;

    // 将配置应用到GPIO控制器
    gpio_config(&io_conf);

    // ---- 状态机变量初始化 ----

    // 按键状态机初始状态：空闲等待
    button_state_t state = BUTTON_STATE_IDLE;

    // 记录按键按下的系统Tick计数
    TickType_t press_time = 0;

    // 记录按键释放的系统Tick计数
    TickType_t release_time = 0;

    // 点击次数计数器（用于区分单击和双击）
    int click_count = 0;

    // ---- 按键检测参数定义 ----

    /**
     * 软件消抖时间：20ms
     * 在检测到电平变化后延时20ms再次确认，避免机械抖动误触发
     */
    const TickType_t DEBOUNCE_TIME = pdMS_TO_TICKS(20);

    /**
     * 长按判定阈值：1000ms（1秒）
     * 按键持续按下超过此时间则触发长按事件
     */
    const TickType_t LONG_PRESS_TIME = pdMS_TO_TICKS(1000);

    /**
     * 双击判定间隔：300ms
     * 两次按键释放之间的间隔小于此值判定为双击
     * 超过此值则判定为单击
     */
    const TickType_t DOUBLE_CLICK_TIME = pdMS_TO_TICKS(300);

    // 打印按键检测任务启动信息和操作说明
    ESP_LOGI(TAG, "按键检测任务已启动，等待按键操作...");
    ESP_LOGI(TAG, "操作说明：");
    ESP_LOGI(TAG, "  - 长按(>1秒)：保存人脸数据到分区表");
    ESP_LOGI(TAG, "  - 单击：识别人脸并显示结果");
    ESP_LOGI(TAG, "  - 双击：清空所有人脸数据");

    // ---- 任务主循环 ----
    while (true)
    {
        /**
         * 读取当前按键电平状态
         * 按键默认上拉，按下时GPIO电平为低（0），释放时为高（1）
         */
        int level = gpio_get_level(BUTTON_GPIO);

        // 按键状态机处理
        switch (state)
        {

            // ==================== 状态1：空闲状态 ====================
            case BUTTON_STATE_IDLE:
                // 检测到按键按下（电平为低）
                if (level == 0)
                {
                    // 延时20ms进行软件消抖
                    vTaskDelay(DEBOUNCE_TIME);

                    // 消抖后再次确认电平状态
                    if (gpio_get_level(BUTTON_GPIO) == 0)
                    {
                        // 确认按键已按下，切换到按下状态
                        state = BUTTON_STATE_PRESSED;
                        // 记录当前Tick作为按下时间
                        press_time = xTaskGetTickCount();
                    }
                }
                break;

            // ==================== 状态2：按下状态 ====================
            case BUTTON_STATE_PRESSED:
                // 检测到按键释放（电平为高）
                if (level == 1)
                {
                    // 延时20ms消抖
                    vTaskDelay(DEBOUNCE_TIME);

                    // 消抖后确认电平为高（已释放）
                    if (gpio_get_level(BUTTON_GPIO) == 1)
                    {
                        // 记录释放时间，用于后续双击间隔计算
                        release_time = xTaskGetTickCount();
                        // 点击次数加1
                        click_count++;
                        // 进入等待双击状态，检测是否有第二次点击
                        state = BUTTON_STATE_WAIT_DOUBLE;
                    }
                }
                else if ((xTaskGetTickCount() - press_time) > LONG_PRESS_TIME)
                {
                    /**
                     * 按键持续按下超过长按阈值（1秒）
                     * 判定为长按事件，立即触发
                     */
                    set_button_event(BUTTON_EVENT_LONG_PRESS);
                    ESP_LOGI(TAG, "检测到长按事件");
                    // 进入等待释放状态，等待按键松开
                    state = BUTTON_STATE_WAIT_RELEASE;
                }
                break;

            // ==================== 状态3：等待释放状态 ====================
            case BUTTON_STATE_WAIT_RELEASE:
                // 检测到按键释放（电平为高）
                if (level == 1)
                {
                    // 延时20ms消抖
                    vTaskDelay(DEBOUNCE_TIME);

                    // 确认按键已释放
                    if (gpio_get_level(BUTTON_GPIO) == 1)
                    {
                        // 回到空闲状态，等待下一次按键
                        state = BUTTON_STATE_IDLE;
                    }
                }
                break;

            // ==================== 状态4：等待双击状态 ====================
            case BUTTON_STATE_WAIT_DOUBLE:
                // 检测到第二次按键按下（即将产生双击）
                if (level == 0)
                {
                    // 延时20ms消抖
                    vTaskDelay(DEBOUNCE_TIME);

                    // 确认第二次按下有效
                    if (gpio_get_level(BUTTON_GPIO) == 0)
                    {
                        // 点击次数加1（此时click_count为2）
                        click_count++;
                        // 回到按下状态，等待第二次释放
                        state = BUTTON_STATE_PRESSED;
                        // 更新按下时间
                        press_time = xTaskGetTickCount();
                    }
                }
                else if ((xTaskGetTickCount() - release_time) > DOUBLE_CLICK_TIME)
                {
                    /**
                     * 超过双击判定间隔（300ms），未检测到第二次点击
                     * 根据click_count确定事件类型：
                     *   - click_count == 1：单击事件
                     *   - click_count >= 2：双击事件
                     */
                    if (click_count == 1)
                    {
                        // 触发单击事件
                        set_button_event(BUTTON_EVENT_SINGLE_CLICK);
                        ESP_LOGI(TAG, "检测到单击事件");
                    }
                    else if (click_count >= 2)
                    {
                        // 触发双击事件
                        set_button_event(BUTTON_EVENT_DOUBLE_CLICK);
                        ESP_LOGI(TAG, "检测到双击事件");
                    }

                    // 重置点击计数器和状态
                    click_count = 0;
                    state = BUTTON_STATE_IDLE;
                }
                break;

            // 默认情况（不应发生）
            default:
                break;
        }

        /**
         * 任务延时10ms
         * 控制轮询频率，避免过度占用CPU资源
         * 同时为其他任务提供调度机会
         */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// =================================================================
// 结果显示函数
// =================================================================

/**
 * @brief 在LCD上显示人脸识别结果（通过串口日志）
 *
 * 根据识别结果（姓名和相似度）在控制台输出相应的日志信息。
 * 如果识别成功，显示姓名和相似度分数；
 * 如果识别失败，提示未匹配到已知人脸。
 * 该版本的实现通过ESP_LOG输出到串口，未使用LCD图形绘制。
 *
 * @param name       识别到的人脸姓名（C字符串）
 * @param similarity 相似度分数（范围0.0~1.0，越接近1.0越匹配）
 * @param x          LCD显示位置的X坐标（当前版本未使用）
 * @param y          LCD显示位置的Y坐标（当前版本未使用）
 * @return 无返回值
 *
 * @note 当前版本仅通过串口输出结果，LCD显示仅用于摄像头预览
 * @note name参数可以为NULL或空字符串，此时显示"识别失败"
 */
static void display_recognition_result(const char* name, float similarity, int x, int y)
{
    // 检查name是否有效且非空
    if (name && strlen(name) > 0)
    {
        // 识别成功：打印姓名和相似度
        ESP_LOGI(TAG, "识别成功！姓名: %s, 相似度: %.2f", name, similarity);
    }
    else
    {
        // 识别失败：未匹配到任何人脸
        ESP_LOGI(TAG, "识别失败！未匹配到已知人脸");
    }
}

// =================================================================
// AI人脸检测与识别任务（task_process_ai）
// =================================================================

/**
 * @brief AI人脸检测与识别主任务
 *
 * 该任务是系统的核心处理单元，负责：
 * 1. 从AI帧队列接收摄像头采集的帧数据
 * 2. 使用两级检测器（MSR01 + MNP01）进行人脸检测
 * 3. 将检测结果绘制到帧数据上
 * 4. 将处理后的帧发送到LCD显示队列
 * 5. 根据按键事件执行人脸注册、识别、清空操作
 *
 * 执行流程：
 *   peek按键事件 → 接收帧 → 人脸检测 → LCD显示 → 处理按键事件
 *                                                     ↓
 *                                           长按: 注册人脸到Flash
 *                                           单击: 识别当前人脸
 *                                           双击: 清空所有人脸
 *
 * @param arg 任务参数指针（本实现中未使用，传入NULL）
 * @return 无返回值（任务循环运行，永不返回）
 *
 * @note 任务栈大小：8KB（需要较大栈空间用于神经网络推理）
 * @note 优先级：5
 * @note 运行核心：0（应用核心）
 * @note 帧队列接收超时：100ms，确保按键事件能被及时响应
 * @note LCD显示优先于Flash写入，避免SPI总线冲突导致黑屏
 */

// =================================================================
// AI人脸检测与识别任务（task_process_ai）
// =================================================================

static void task_process_ai(void* arg)
{
    // ---- 局部变量声明 ----

    /**
     * 帧缓冲区指针
     * 从xQueueAIFrame接收摄像头帧数据
     * 初始为NULL，接收到有效帧后指向帧缓冲区
     */
    camera_fb_t* frame = NULL;

    // ---- AI模型初始化 ----

    /**
     * 创建MSR01人脸检测器实例（第一级：粗检测）
     * 功能：快速扫描全图，生成人脸候选区域
     * 参数说明：
     *   - 0.3F：检测分数阈值（低于此分数的候选被丢弃）
     *   - 0.3F：NMS的IOU阈值（重叠超过此值的候选被合并）
     *   - 10：最大候选框数量
     *   - 0.3F：分数阈值（最终过滤用）
     */
    HumanFaceDetectMSR01 detector(0.3F, 0.3F, 10, 0.3F);

    /**
     * 创建MNP01人脸检测器实例（第二级：精检测）
     * 功能：在MSR01的候选区域上进行精确检测，输出精确边界框和关键点
     * 参数说明：
     *   - 0.4F：检测分数阈值（比MSR01更严格）
     *   - 0.3F：NMS的IOU阈值
     *   - 10：最大检测结果数量
     */
    HumanFaceDetectMNP01 detector2(0.4F, 0.3F, 10);

    // [已迁移] 识别器创建 / 分区挂载 / Flash 加载逻辑已移至 face_db.cpp::face_db_init()

    /**
     * 用于存储当前帧检测到的人脸关键点坐标
     * 关键点数组包含10个整数（5个关键点 × 2个坐标）
     * 在注册和识别操作时传递给识别器
     */
    std::vector<int> current_landmarks;

    /**
     * 人脸检测状态标志
     * true：当前帧中检测到人脸
     * false：当前帧中未检测到人脸
     */
    bool face_detected = false;

    // ---- 任务主循环 ----
    while (true)
    {
        /**
         * 第一步：检查是否有按键事件等待处理（非阻塞查看）
         * 使用peek模式，只查看不清除事件标志
         * 后续在帧到达且处理后，再实际消费事件
         * 这样即使没有帧到达，事件也不会丢失
         */
        /* 按键事件优先；无按键事件时再查远程指令（MQTT 下行，who_remote_trigger 注入） */
        button_event_t pending_event = peek_button_event();
        char event_name[32] = {0};
        bool from_remote = false;
        if (pending_event == BUTTON_EVENT_NONE)
        {
            pending_event = peek_remote_event(event_name);
            if (pending_event != BUTTON_EVENT_NONE)
            {
                from_remote = true;
            }
        }

        // ---- 第二步：处理AI帧数据 ----

        /**
         * 从AI帧队列接收摄像头采集的帧数据
         * 设置100ms超时，避免无限阻塞导致按键响应延迟
         * 接收成功时返回pdTRUE，frame指向接收到的帧缓冲区
         * 超时返回pdFALSE，继续执行后续按键检查
         */
        if (xQueueReceive(xQueueAIFrame, &frame, pdMS_TO_TICKS(100)))
        {

            // ----- 第三阶段：人脸检测（两级级联，检测输入缩到 240x180 提速） -----
            // 全尺寸 320x240 检测在 S3 上较慢（触发 task_wdt 且帧率偏低）。
            // 缩到 240x180（约快 2 倍多）兼顾速度与检出率；检测结果坐标按比例映射回全帧。
            const int DET_W = 240;
            const int DET_H = 180;
            static uint16_t *s_det_small = NULL;     // PSRAM 缩小检测缓冲
            if (s_det_small == NULL) {
                s_det_small = (uint16_t *)heap_caps_malloc(
                    DET_W * DET_H * sizeof(uint16_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
            }

            if (s_det_small) {
                const uint16_t *src = (const uint16_t *)frame->buf;
                for (int ry = 0; ry < DET_H; ++ry) {
                    for (int rx = 0; rx < DET_W; ++rx) {
                        s_det_small[ry * DET_W + rx] =
                            src[(ry * (int)frame->height / DET_H) * (int)frame->width
                                + (rx * (int)frame->width / DET_W)];
                    }
                }

                // 第一阶段（MSR01 粗检测）+ 第二阶段（MNP01 精检测），输入为 DET_W x DET_H
                std::list<dl::detect::result_t>& detect_candidates = detector.infer(
                    s_det_small, {DET_H, DET_W, 3});
                std::list<dl::detect::result_t>& detect_results =
                    detector2.infer(s_det_small, {DET_H, DET_W, 3}, detect_candidates);

                // 把检测框/关键点按比例映射回全帧坐标
                for (auto& r : detect_results) {
                    r.box[0] = r.box[0] * (int)frame->width / DET_W;
                    r.box[1] = r.box[1] * (int)frame->height / DET_H;
                    r.box[2] = r.box[2] * (int)frame->width / DET_W;
                    r.box[3] = r.box[3] * (int)frame->height / DET_H;
                    if (r.keypoint.size() == 10) {
                        for (int k = 0; k < 10; k += 2) {
                            r.keypoint[k]   = r.keypoint[k]   * (int)frame->width / DET_W;
                            r.keypoint[k+1] = r.keypoint[k+1] * (int)frame->height / DET_H;
                        }
                    }
                }

                if (detect_results.size() > 0) {
                    face_detected = true;
                    current_landmarks = detect_results.front().keypoint;   // 全帧坐标
                    draw_detection_result(
                        (uint16_t*)frame->buf, frame->height, frame->width, detect_results);
                } else {
                    face_detected = false;
                    current_landmarks.clear();
                }
            } else {
                face_detected = false;
                current_landmarks.clear();
            }

            // ----- 第四步：发送帧到LCD显示 -----

            /**
             * 优先将帧发送到LCD显示队列
             * 此操作必须放在Flash写入之前，因为LCD与Flash共用SPI总线
             * 如果先写入Flash再发送LCD，SPI总线被Flash占用导致LCD显示失败（黑屏）
             */
            if (xQueueLCDFrame)
            {
                /**
                 * LCD队列存在，将帧指针发送到队列
                 * LCD显示任务从此队列接收帧并绘制到屏幕
                 * portMAX_DELAY：如果队列满则无限等待
                 */
                xQueueSend(xQueueLCDFrame, &frame, portMAX_DELAY);
            }
            else
            {
                /**
                 * LCD队列不存在，将帧返回给摄像头驱动复用
                 * 注意：返回后frame指针变为无效，需设置为NULL
                 */
                esp_camera_fb_return(frame);
                frame = NULL;
            }
        }

        // ---- 第五步：处理按键事件 ----

        /**
         * 独立处理按键事件（无论是否有帧到达）
         * 使用peek模式查看的事件，在此处统一消费处理
         * 确保所有按键事件都被及时响应
         */
        if (pending_event != BUTTON_EVENT_NONE)
        {
            /**
             * 消费事件（清除标志，防止重复处理）
             * 远程指令与按键事件共用同一套枚举，按来源清除对应标志
             */
            if (from_remote)
            {
                get_remote_event();   // 远程指令：清除标志并取走名称
            }
            else
            {
                get_button_event();   // 按键事件：清除标志
            }

            // ==================== 双击事件处理 ====================
            /**
             * 双击事件：清空所有人脸数据
             * 此操作不需要摄像头帧数据，任何状态下双击都立即执行
             * 流程：
             *   1. 获取所有已注册的人脸ID列表
             *   2. 逐个删除每个人脸ID（不更新Flash）
             *   3. 最后统一写入Flash更新
             */
            if (pending_event == BUTTON_EVENT_DOUBLE_CLICK)
            {
                ESP_LOGI(TAG, "执行清空所有人脸数据操作...");
                set_lcd_info("清空数据");  // LCD显示清空操作信息

                face_db_delete_all();   // 收口到 face_db：内部已加 mutex 串行化

                // 使用continue跳过后续的帧数据检查，直接进入下一轮循环
                continue;
            }

            // ==================== 单击/长按事件检查 ====================
            /**
             * 单击和长按事件需要有效的摄像头帧数据才能执行
             * 检查条件：
             *   1. face_detected == true：当前帧检测到人脸
             *   2. frame != NULL：有有效的帧缓冲区（未释放）
             * 如果条件不满足，打印警告并跳过事件处理
             */

            // 检查是否检测到人脸
            if (!face_detected)
            {
                ESP_LOGW(TAG, "检测到按键事件(%d)，但未检测到人脸，请对准摄像头后重试",
                         pending_event);
                set_lcd_info("请对准人脸");  // LCD提示对准人脸
            }
            // 检查帧缓冲区是否有效
            else if (frame == NULL)
            {
                ESP_LOGW(TAG, "检测到按键事件(%d)，但无有效的帧数据",
                         pending_event);
                set_lcd_info("无帧数据");  // LCD提示无帧数据
            }
            // 条件满足，执行具体的按键事件处理
            else
            {
                // 根据事件类型执行不同的操作
                switch (pending_event)
                {

                    // ========== 长按事件：注册人脸 ==========
                    case BUTTON_EVENT_LONG_PRESS:
                    {
                        ESP_LOGI(TAG, "执行人脸注册操作...");

                        /**
                         * 生成人脸名称：
                         *  - 远程指令且携带了名称（如 register:Alice）→ 直接用该名称
                         *  - 否则使用默认名 Person_n（n 为当前已注册人脸数量）
                         */
                        char name[32];
                        if (from_remote && event_name[0] != '\0')
                        {
                            strncpy(name, event_name, sizeof(name) - 1);
                            name[sizeof(name) - 1] = '\0';
                        }
                        else
                        {
                            snprintf(name, sizeof(name), "Person_%d",
                                     face_db_count());
                        }

                        /**
                         * 执行人脸注册（录入）
                         * 参数说明：
                         *   - frame->buf：摄像头帧数据（RGB565格式）
                         *   - 图像形状：{高, 宽, 3}（3通道RGB）
                         *   - current_landmarks：人脸关键点坐标
                         *   - name：人脸名称
                         *   - true：同步写入Flash
                         * 返回值：>=0 注册成功（返回人脸ID索引），<0 注册失败
                         */
                        int id = face_db_enroll(
                            (uint16_t*)frame->buf,
                            (int)frame->height, (int)frame->width,
                            current_landmarks.data(), (int)current_landmarks.size(),
                            name);

                        // 检查注册结果
                        if (id >= 0)
                        {
                            // 注册成功，打印ID和名称
                            ESP_LOGI(TAG, "人脸注册成功！ID: %d, 名称: %s", id, name);
                            set_lcd_info("注册: %s", name);  // LCD显示注册成功

                            // 发"注册成功"音频事件给 audio_task（播 re.pcm）
                            {
                                audio_msg_t amsg;
                                amsg.evt = AUDIO_EVT_ENROLL_OK;
                                xQueueSend(audio_q, &amsg, 0);
                            }

                            // 发"注册成功"界面事件给 gui_task（切到注册屏）
                            if (gui_q != NULL)
                            {
                                gui_msg_t gmsg;
                                gmsg.evt = GUI_EVT_ENROLL_OK;
                                strncpy(gmsg.text, name, sizeof(gmsg.text) - 1);
                                gmsg.text[sizeof(gmsg.text) - 1] = '\0';
                                xQueueSend(gui_q, &gmsg, 0);
                            }

                            // 上报注册结果到 MQTT（供手机 / 网页确认）
                            {
                                mqtt_msg_t mmsg;
                                mmsg.evt = MQTT_EVT_LOG;
                                snprintf(mmsg.payload, sizeof(mmsg.payload),
                                         "enrolled id=%d name=%s", id, name);
                                xQueueSend(mqtt_out_q, &mmsg, 0);
                            }

                            /**
                             * 将注册的人脸数据写入Flash分区
                             * 确保系统重启后数据不丢失
                             * 返回成功写入的人脸ID数量
                             */
                            // Flash 写入已在 face_db_enroll(..., true) 内部同步完成
                        }
                        else
                        {
                            // 注册失败，常见原因：人脸未对齐、特征提取失败
                            ESP_LOGE(TAG, "人脸注册失败！");
                            set_lcd_info("注册失败");  // LCD显示注册失败

                            // 上报注册失败到 MQTT（供手机 / 网页确认）
                            {
                                mqtt_msg_t mmsg;
                                mmsg.evt = MQTT_EVT_ALARM;
                                snprintf(mmsg.payload, sizeof(mmsg.payload),
                                         "enroll failed");
                                xQueueSend(mqtt_out_q, &mmsg, 0);
                            }
                        }
                        break;
                    }

                    // ========== 单击事件：识别人脸 ==========
                    case BUTTON_EVENT_SINGLE_CLICK:
                    {
                        ESP_LOGI(TAG, "执行人脸识别操作...");

                        /**
                         * 执行人脸识别
                         * 使用当前帧和检测到的人脸关键点进行特征比对
                         * 识别器会与已注册的所有人脸特征进行相似度计算
                         * 返回匹配结果（包含ID、姓名、相似度）
                         */
                        face_info_t result;       // esp-who 类型：name 为 std::string
                        result.id = -1;
                        result.similarity = 0.0f;
                        result.name.clear();
                        char rec_name[32];        // 临时缓冲区承接 face_db_recognize 的 name 输出
                        rec_name[0] = '\0';
                        face_db_recognize(
                            (uint16_t*)frame->buf,
                            (int)frame->height, (int)frame->width,
                            current_landmarks.data(), (int)current_landmarks.size(),
                            &result.id, &result.similarity, rec_name, sizeof(rec_name));
                        result.name = rec_name;   // 回填到 std::string，供后续 display 使用

                        // 主动上报本次识别结果：按键/远程识别都是"人为触发"的一次性动作，
                        // 不受 main_ctrl 的状态去重限制，确保手机/网页每次下发 recognize 都能收到回包。
                        {
                            mqtt_msg_t mmsg;
                            mmsg.evt = (result.id >= 0) ? MQTT_EVT_LOG : MQTT_EVT_ALARM;
                            char sim_buf[16];
                            snprintf(sim_buf, sizeof(sim_buf), "%.2f", result.similarity);
                            if (result.id >= 0)
                            {
                                snprintf(mmsg.payload, sizeof(mmsg.payload),
                                         "recognized id=%d sim=%s name=%s",
                                         result.id, sim_buf, result.name.c_str());
                            }
                            else
                            {
                                snprintf(mmsg.payload, sizeof(mmsg.payload),
                                         "unknown face sim=%s", sim_buf);
                            }
                            xQueueSend(mqtt_out_q, &mmsg, 0);
                        }

                        // 把识别结果投进 result_q，交给 main_ctrl 统一扇出到 gui/audio
                        // 命中（id>=0）与陌生人（id<0）都发送，由 main_ctrl 区分处理
                        {
                            result_msg_t rmsg;
                            rmsg.id = result.id;
                            rmsg.similarity = result.similarity;
                            strncpy(rmsg.name, result.name.c_str(), sizeof(rmsg.name) - 1);
                            rmsg.name[sizeof(rmsg.name) - 1] = '\0';
                            if (xQueueSend(result_q, &rmsg, 0) != pdTRUE)
                            {
                                ESP_LOGW(TAG, "result_q 发送失败（队列满，结果丢弃）");
                            }
                        }

                        // 检查识别结果
                        if (result.id >= 0)
                        {
                            /**
                             * 识别成功：在LCD和串口显示结果
                             * result.name：匹配到的人脸姓名
                             * result.similarity：相似度分数（0~1）
                             * result.id：匹配到的人脸ID索引
                             */
                            // 在LCD上绘制识别结果与相似度
                            display_recognition_result(
                                result.name.c_str(),
                                result.similarity,
                                10, 10);

                            // LCD显示识别结果（姓名+相似度百分比）
                            set_lcd_info("识别: %s(%.0f%%)",
                                         result.name.c_str(),
                                         result.similarity * 100.0f);

                            // 在控制台输出详细识别结果
                            ESP_LOGI(TAG, "识别结果 - ID: %d, 姓名: %s, 相似度: %.2f",
                                     result.id,
                                     result.name.c_str(),
                                     result.similarity);
                        }
                        else
                        {
                            // 未匹配到已知人脸
                            ESP_LOGW(TAG, "未识别到匹配的人脸");
                            set_lcd_info("未识别");  // LCD显示未识别
                        }
                        break;
                    }

                    // 默认情况（不应发生）
                    default:
                        break;
                }
            }
        }

        /* 让出 CPU：AI 检测（MSR01/MNP01 conv2d）为长耗时计算，不 yield 会饿死同核 IDLE0，
         * 触发 task_wdt、并让相机 DMA 停滞（cam_hal FB-SIZE 错误）。每轮让出 1 tick。 */
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// =================================================================
// LCD图像显示任务（task_process_lcd）
// =================================================================

/**
 * @brief LCD图像显示任务
 *
 * 该任务从LCD帧队列接收已处理的帧数据，通过SPI接口
 * 将图像绘制到LCD屏幕上。显示完成后将帧缓冲区返回
 * 给摄像头驱动以供复用。
 *
 * @param arg 任务参数指针（本实现中未使用，传入NULL）
 * @return 无返回值（任务循环运行，永不返回）
 *
 * @note 任务栈大小：4KB
 * @note 优先级：5
 * @note 运行核心：0（应用核心）
 * @note 使用portMAX_DELAY无限等待队列数据
 * @note 显示完成后必须调用esp_camera_fb_return()释放帧缓冲区
 */
static void task_process_lcd(void* arg)
{
    // 声明帧缓冲区指针，用于接收AI处理后的帧数据
    camera_fb_t* frame = NULL;

    // 任务主循环，持续处理LCD显示请求
    while (true)
    {
        /**
         * 从LCD帧队列接收已处理的帧数据
         * 使用portMAX_DELAY无限等待，直到有数据到达
         * 队列为空时任务阻塞，不占用CPU资源
         */
        if (xQueueReceive(xQueueLCDFrame, &frame, portMAX_DELAY))
        {

            // ---- 1. 把帧交给 LVGL canvas 渲染（方案A：LVGL 独占屏幕，不再直绘） ----
            gui_update_canvas((const uint16_t *)frame->buf, (int)frame->width, (int)frame->height);

            /**
             * 将帧缓冲区返回给摄像头驱动（无论是否绘制都回收，避免缓冲泄漏）
             * 注意：bypass 同步 polling 模式下，分块 for 循环结束 = 所有分块都已
             * 完全发送，SPI 不再读 frame->buf，此处归还 100% 安全，不再出现"下半画面
             * 被下一帧覆盖导致只剩一半/撕裂"的问题。
             */
            esp_camera_fb_return(frame);

            // ---- 2. 把提示信息转发给 gui_task（由 LVGL 渲染，不再直接刷屏） ----

            if (lcd_info_mutex && xSemaphoreTake(lcd_info_mutex, 0) == pdTRUE)
            {
                static char prev_text[64] = "";
                if (g_lcd_info.active)
                {
                    TickType_t now = xTaskGetTickCount();
                    if ((now - g_lcd_info.timestamp) >= pdMS_TO_TICKS(INFO_CLEAR_MS))
                    {
                        // 超时：清除提示
                        g_lcd_info.active = false;
                        gui_msg_t gui_msg;
                        gui_msg.evt = GUI_EVT_PROMPT;
                        gui_msg.text[0] = '\0';
                        xQueueSend(gui_q, &gui_msg, 0);
                        prev_text[0] = '\0';
                    }
                    else if (strcmp(prev_text, g_lcd_info.text) != 0)
                    {
                        strncpy(prev_text, g_lcd_info.text, sizeof(prev_text) - 1);
                        prev_text[sizeof(prev_text) - 1] = '\0';
                        gui_msg_t gui_msg;
                        gui_msg.evt = GUI_EVT_PROMPT;
                        strncpy(gui_msg.text, g_lcd_info.text, sizeof(gui_msg.text) - 1);
                        gui_msg.text[sizeof(gui_msg.text) - 1] = '\0';
                        xQueueSend(gui_q, &gui_msg, 0);
                    }
                }
                else
                {
                    prev_text[0] = '\0';
                }
                xSemaphoreGive(lcd_info_mutex);
            }
        }
    }
}

// =================================================================
// 摄像头图像采集任务（task_process_camera）
// =================================================================

/**
 * @brief 摄像头图像采集任务
 *
 * 该任务循环从摄像头驱动获取一帧图像数据，然后将帧指针
 * 发送到AI处理队列供检测任务处理。
 * 摄像头的帧率由硬件自动控制，本任务仅负责搬运数据。
 *
 * @param arg 任务参数指针（本实现中未使用，传入NULL）
 * @return 无返回值（任务循环运行，永不返回）
 *
 * @note 任务栈大小：3KB
 * @note 优先级：5
 * @note 运行核心：1（协议核心，与CPU密集型AI任务分离）
 * @note 如果AI队列满，xQueueSend会阻塞等待
 * @note 帧缓冲区由摄像头驱动管理，任务不需要关心分配和释放
 */
static void task_process_camera(void* arg)
{
    // 任务主循环，持续采集摄像头帧数据
    while (true)
    {
        /**
         * 从摄像头驱动获取一帧图像数据
         * 返回指向帧缓冲区结构体的指针，包含：
         *   - buf：图像数据缓冲区
         *   - len：数据长度
         *   - width：图像宽度（像素）
         *   - height：图像高度（像素）
         *   - format：像素格式（RGB565/JPEG等）
         * 如果获取失败（摄像头未初始化或硬件错误）返回NULL
         */
        camera_fb_t* frame = esp_camera_fb_get();

        // 检查帧数据是否获取成功
        if (frame)
        {
            /**
             * 将帧指针发送到AI处理队列
             * AI检测任务从该队列接收帧并进行人脸检测和识别
             * portMAX_DELAY表示如果队列满则无限等待
             * 队列深度为2，摄像头帧率会自动适应AI处理速度
             */
            xQueueSend(xQueueAIFrame, &frame, portMAX_DELAY);
        }
    }
}

// =================================================================
// 应用初始化函数（app_human_face_recognition）
// =================================================================

/**
 * @brief 初始化并启动人脸识别应用
 *
 * 该函数创建所有人脸识别系统所需的同步原语和FreeRTOS任务。
 * 调用该函数前必须先完成摄像头和LCD的硬件初始化。
 *
 * 初始化顺序：
 * 1. 创建按键事件互斥锁 → 失败则退出
 * 2. 创建LCD帧队列（长度2）→ 用于AI→LCD的数据传递
 * 3. 创建AI帧队列（长度2）→ 用于摄像头→AI的数据传递
 * 4. 创建摄像头采集任务 → 绑定到核心1（协议核心）
 * 5. 创建LCD显示任务 → 绑定到核心0（应用核心）
 * 6. 创建AI处理任务 → 绑定到核心0，栈8KB
 * 7. 创建按键检测任务 → 绑定到核心0，栈4KB
 *
 * @return 无返回值
 *
 * @note 互斥锁创建失败时直接返回，不启动任何任务
 * @note 摄像头初始化应在调用此函数之前完成
 * @note LCD初始化应在调用此函数之前完成
 * @note 队列深度为2，适合3级流水线（采集→处理→显示）工作模式
 * @note 核心分配策略：
 *   - 核心1：摄像头采集（I/O密集型）
 *   - 核心0：AI计算、LCD显示、按键检测（CPU密集型）
 */
void app_human_face_recognition(void)
{
    // ---- 1. 创建按键互斥锁 ----

    /**
     * 创建互斥锁，用于保护按键事件全局变量的并发访问
     * 互斥锁相比二值信号量具有优先级继承特性，
     * 可防止优先级反转问题
     */
    button_mutex = xSemaphoreCreateMutex();

    // 检查互斥锁是否创建成功
    if (button_mutex == NULL)
    {
        /**
         * 互斥锁创建失败，系统资源不足
         * 打印错误日志并退出初始化
         * 此时系统无法保证按键事件的线程安全
         */
        ESP_LOGE(TAG, "创建按键互斥锁失败！");
        return;
    }

    // ---- 1b. 创建LCD信息互斥锁 ----

    /**
     * 创建互斥锁，用于保护LCD关键信息显示变量的并发访问
     * 在task_process_ai（写）和task_process_lcd（读/写）之间提供同步
     */
    lcd_info_mutex = xSemaphoreCreateMutex();

    // 检查互斥锁是否创建成功
    if (lcd_info_mutex == NULL)
    {
        ESP_LOGE(TAG, "创建LCD信息互斥锁失败！");
        return;
    }

    // ---- 2. 创建消息队列 ----

    /**
     * 创建AI帧队列
     * 队列长度：1个元素（深度1）
     * 元素大小：sizeof(camera_fb_t *) = 4字节（指针）
     * 作用：摄像头采集任务 → AI处理任务 的数据传递通道
     * 深度1：减少管线同时持帧数（WHEN_EMPTY 抓帧，避免相机无空闲缓冲）。平滑处理帧率波动。
     */
    xQueueAIFrame = xQueueCreate(1, sizeof(camera_fb_t*));

    /**
     * 创建LCD帧队列
     * 队列长度：1个元素（深度1）
     * 元素大小：sizeof(camera_fb_t *) = 4字节（指针）
     * 作用：AI处理任务 → LCD显示任务 的数据传递通道
     * 深度1：减少管线同时持帧数（WHEN_EMPTY 抓帧，避免相机无空闲缓冲）。应对短暂的显示延迟。
     */
    xQueueLCDFrame = xQueueCreate(1, sizeof(camera_fb_t*));

    // ---- 3. 创建FreeRTOS任务 ----

    /**
     * 创建摄像头采集任务
     * 任务名：     "task_process_camera"
     * 函数：      task_process_camera
     * 栈大小：    3KB（足够用于帧获取和队列发送）
     * 优先级：    5（较高优先级，确保帧数据及时采集）
     * 绑定核心：  1（协议核心，与CPU密集型任务分离）
     * 任务参数：  NULL
     * 任务句柄：  NULL（无需挂起任务）
     */
    xTaskCreatePinnedToCore(task_process_camera, "task_process_camera", 3 * 1024, NULL, 5, NULL, 1);

    /**
     * 创建LCD显示任务
     * 任务名：     "task_process_lcd"
     * 函数：      task_process_lcd
     * 栈大小：    4KB（足够用于SPI数据传输）
     * 优先级：    5（与AI任务同级，确保显示流畅）
     * 绑定核心：  0（应用核心）
     * 任务句柄：  NULL（无需挂起任务）
     */
    xTaskCreatePinnedToCore(task_process_lcd, "task_process_lcd", 4 * 1024, NULL, 5, NULL, 0);

    /**
     * 创建AI人脸检测与识别任务
     * 任务名：     "task_process_ai"
     * 函数：      task_process_ai
     * 栈大小：    8KB（满足神经网络推理与图像处理需求）
     * 优先级：    5（核心任务，最高优先级组）
     * 绑定核心：  0（应用核心，与摄像头采集任务分离）
     * 任务句柄：  NULL
     */
    xTaskCreatePinnedToCore(task_process_ai, "task_process_ai", 8 * 1024, NULL, 5, NULL, 0);

    /**
     * 创建按键检测任务
     * 任务名：     "button_task"
     * 函数：      button_task
     * 栈大小：    4KB（从原2KB增加，解决栈溢出问题）
     * 优先级：    3（较低优先级，按键检测对实时性要求不高）
     * 绑定核心：  1（AI 任务在 core0 高频跑检测，会把同核低优先级按键饿死→失灵；挪到 core1 更稳）
     * 说明：      原2KB栈在ESP_LOGI调用vsnprintf时溢出
     */
    xTaskCreatePinnedToCore(button_task, "button_task", 4 * 1024, NULL, 3, NULL, 1);

    // 打印应用启动完成日志
    ESP_LOGI(TAG, "人脸识别应用已启动");
}
