/**
 * @file    gui_task.h
 * @brief   LVGL 显示任务对外接口
 *
 * @note    本模块让 LVGL 接管 ST7796 屏幕的"文字层"：
 *          - 初始化 esp_lvgl_port（内部 lv_init + 起 tick 任务）
 *          - 把已初始化的 panel / io 句柄接入 LVGL 显示
 *          - 接入 FT6x36 触摸为 LVGL 输入设备
 *          - 构建顶部/底部文字条 UI，消费 gui_q 刷新状态文本
 *
 *          摄像头画面由 task_process_lcd 直接 lcd_draw_bitmap 到屏上，
 *          LVGL 屏幕背景设为透明、只在文字条区域刷新，二者区域不重叠、不抢屏。
 *
 *          必须在 lcd_init() 与 app_msg_init() 之后调用。
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 LVGL 显示任务
 * @return ESP_OK 表示成功；其他值表示失败（详见日志）
 */
esp_err_t gui_task_start(void);

/**
 * @brief 把一帧摄像头画面（RGB565）写入 LVGL 摄像头 canvas 并触发刷新
 *
 * 方案A：LVGL 独占屏幕，摄像头预览用 lv_canvas 渲染（不再由 who.cpp 直绘屏）。
 * 本函数把 frame 拷贝进 canvas 的 PSRAM 缓冲，然后 lv_obj_invalidate 让 LVGL 刷新。
 *
 * @param frame RGB565 帧数据（宽 w × 高 h）
 * @param w     帧宽（像素）
 * @param h     帧高（像素）
 */
void gui_update_canvas(const uint16_t *frame, int w, int h);

/**
 * @brief 网络(WiFi)连接状态
 */
typedef enum {
    NET_OFF = 0,        /**< 未联网（灰字 + 划掉的灰图标） */
    NET_CONNECTING,     /**< 联网中（灰字 + 单弧图标） */
    NET_ON              /**< 已联网（绿字 + 满格绿图标） */
} gui_net_state_t;

/**
 * @brief 更新顶部状态栏的网络(WiFi)状态：文字 + 颜色 + 信号图标
 * @param st 连接状态（NET_OFF / NET_CONNECTING / NET_ON）
 *
 * 只显示连接状态本身，不显示分配到的 IP（IP 属调试信息，门禁使用者无需看到）。
 * 由 wifi_config.c 的连接状态回调调用，所有屏幕的状态栏同步刷新。
 */
void gui_set_network_status(gui_net_state_t st);

/**
 * @brief MQTT(上云)连接状态
 */
typedef enum {
    MQ_OFF = 0,         /**< 未上云（灰字 + 划掉的灰箭头） */
    MQ_CONNECTING,      /**< 上云中（灰字 + 箭头） */
    MQ_ON               /**< 已上云（绿字 + 绿箭头） */
} gui_mqtt_state_t;

/**
 * @brief 更新顶部状态栏的 MQTT(上云)连接状态：文字 + 颜色 + 图标
 * @param st 连接状态（MQ_OFF / MQ_CONNECTING / MQ_ON）
 *
 * 只显示连接状态本身，不显示 broker / 主题等调试信息。
 * 由 mqtt_task.c 的连接事件回调调用，所有屏幕的状态栏同步刷新。
 */
void gui_set_mqtt_status(gui_mqtt_state_t st);

#ifdef __cplusplus
}
#endif
