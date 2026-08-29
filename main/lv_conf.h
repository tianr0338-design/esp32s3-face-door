/**
 * @file    lv_conf.h
 * @brief   LVGL v8.3 配置文件（本工程使用）
 *
 * @note    颜色链路关键说明（2026-08-27 恢复为原始工程配置）：
 *          - ST7796 面板由 lcd.c 配置为 rgb_endian = LCD_RGB_ENDIAN_BGR
 *            （BGR 位=1，与未移植 LVGL 的原始工程一致），摄像头帧直发即颜色正确。
 *          - esp_lvgl_port 的 flush 直接把 LVGL 缓冲透传给
 *            esp_lcd_panel_draw_bitmap，库本身不做任何字节交换。
 *          - LVGL 缓冲为小端序（低字节在前），SPI 发送时高低字节颠倒，
 *            再被 MADCTL BGR 位交换一次 = 双重抵消 → 文字颜色正确。
 *            因此 LV_COLOR_16_SWAP 必须为 0（改 1 会破坏抵消 → 蓝底变红）。
 */

#if defined(LV_CONF_H)
#error "lv_conf.h already included, only include lv_conf.h once"
#endif
#define LV_CONF_H

/* ============ 颜色与显示 ============ */
#define LV_COLOR_DEPTH 16
#define LV_COLOR_16_SWAP 0
#define LV_COLOR_SCREEN_TRANSP 0

/* ============ 内存 ============ */
/* 内部 RAM 池：UI 极简（2 标签 + 背景），32KB 足够建出界面；也不能太大。
 * 关键：LV_MEM_SIZE 是静态池，占内部 SRAM；而 ESP32-S3 的 SPI3 不支持从 PSRAM 直连 DMA，
 * 摄像头帧/LVGL 缓冲（在 PSRAM）上屏时必须先拷进一个内部 DMA priv buffer。
 * 若 LV_MEM_SIZE 设 64KB 会耗尽内部 DMA 内存 → spi_master 报
 * "Failed to allocate priv TX buffer" → 画面只画出一半；设 16KB 又会让 LVGL 建不出界面（实测全黑）。
 * 取 32KB 平衡：GUI 能用，且配合 lvgl_port_lock + 16 行分块把每笔 priv buffer 压到 ~10KB 使其能分配。 */
#define LV_MEM_SIZE (32 * 1024)
#define LV_MEM_CUSTOM 0
#define LV_MEM_ADR 0

/* ============ 字体（本工程使用本地点阵字库，不需要 montserrat） ============ */
#define LV_USE_FONT_MONTSERRAT_12 0
#define LV_USE_FONT_MONTSERRAT_14 0
#define LV_USE_FONT_MONTSERRAT_16 0
#define LV_USE_FONT_MONTSERRAT_18 0
#define LV_USE_FONT_MONTSERRAT_20 0
#define LV_USE_FONT_MONTSERRAT_22 0
#define LV_USE_FONT_MONTSERRAT_24 0
#define LV_USE_FONT_MONTSERRAT_28 0
#define LV_USE_FONT_MONTSERRAT_32 0
/* 默认字体指向本地点阵 16x16 字库（定义在 main/font/lv_font_dot_matrix.c） */
#define LV_FONT_DEFAULT &lv_font_dot_16

/* ============ 基础功能开关 ============ */
/* 复杂绘制引擎：圆角、阴影、圆、弧线、遮罩都依赖它（状态栏圆角、WiFi 图标弧线都需要）。
   未显式定义时会回落到 sdkconfig 的 CONFIG_LV_DRAW_COMPLEX，这里置 1 以摆脱该依赖。 */
#define LV_DRAW_COMPLEX 1
#define LV_USE_USER_DATA 1
#define LV_USE_LOG 0
#define LV_USE_ANIMATION 1
#define LV_USE_LABEL 1
#define LV_USE_FLEX 1
#define LV_USE_CANVAS 1
#define LV_USE_THEME_DEFAULT 0

/* ============ 刷新与输入 ============ */
/* 拉长刷新周期从默认 33ms 到 66ms（约 15fps）：
 * 单帧 canvas 320x240 flush 走 SPI 推送 ~30-50ms > 默认 tick 周期，
 * 把周期拉到 66ms 给单帧留 2 倍时间余量，避免 LVGL task 长期霸占 CPU。 */
#define LV_DISP_DEF_REFR_PERIOD 66
#define LV_INDEV_DEF_READ_PERIOD 30

/* ============ 禁用 GPU / 性能监控（ESP32-S3 无 GPU） ============ */
#define LV_USE_GPU_STM32_DMA2D 0
#define LV_USE_GPU_NXP_PXP 0
#define LV_USE_GPU_NXP_VG_LITE 0
#define LV_USE_GPU_SWM341_DMA2D 0
#define LV_USE_PERF_MONITOR 0
#define LV_USE_MEM_MONITOR 0

/* ============ 其他 ============ */
#define LV_DPI_DEF 130
