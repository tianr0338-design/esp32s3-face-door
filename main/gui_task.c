/**
 * @file    gui_task.c
 * @brief   LVGL 显示任务：门禁 4 屏 UI（主界面 / 识别成功 / 陌生人 / 注册），事件驱动切换。
 *
 * @note    颜色：面板 BGR + invert，ui_col() 做字节对调显示正确色。
 *          摄像头：4:3 画面（260×195）contain 显整帧（全脸），四角取景角标。
 *          识别事件 → 自动切屏（RECOGNIZED→成功 / UNKNOWN→陌生人 / ENROLL_OK→注册 / 空闲→主页），
 *          瞬态屏 4s 自动回主页。
 *
 *          贴近真实门禁终端的视觉优化版：
 *          - 主屏：摄像头画面卡 + 取景框四角角标（人脸识别终端标志性外观）
 *                  + 状态胶囊 + 底部日期
 *          - 结果屏：成功/陌生人/注册分别用 ✓ / ✕ / ＋ 绘制图标（替代纯色点），更专业
 *          - 顶部状态栏：标题 + 状态色条 + 就绪绿点 + WiFi 信号图标 + 网络文字（不显示 IP） + MQTT(上云) 状态图标与文字
 *                      + 实时时钟（未校时显示 --:--）
 *
 *          WiFi 信号图标为 canvas 自绘（本工程点阵字库不含 FontAwesome 的 WiFi 符号）。
 *          LVGL 弧线角度约定：0°=右、90°=下、顺时针（由 lv_draw_arc_get_area 的
 *          x=sin(a+90)、y=sin(a) 推得），故 225°→315° 正好覆盖正上方 90° 扇区。
 *
 *          画布背景统一填 ui_col(C_BG_ELEV)（= 状态栏 / 卡片底色）：LV_IMG_CF_TRUE_COLOR
 *          无 alpha 通道，lv_canvas_fill_bg 的 opa 对其无效（会填成不透明纯色），
 *          所以"透明"只能靠填同色实现——原先填黑色会在卡片上留下一块黑底。
 *
 *          功能契约不变（严禁改动，否则影响 who.cpp / gui_msg_task 行为）：
 *          g_status / g_success_name(卡片 child1) / g_enroll_name(卡片 child2) /
 *          gui_update_canvas / gui_msg_task 切屏逻辑 / gui_q 消费 保持原样。
 */
#include "gui_task.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "lcd.h"
#include "tp.h"
#include "font/lv_font_dot_matrix.h"
#include "app_msg.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

static const char *TAG = "gui_task";

/* LVGL 显示 / 触摸句柄 */
static lv_disp_t *g_disp = NULL;
static lv_indev_t *g_indev = NULL;

/* ==================== 布局（480x320 横屏） ====================
 * 垂直空间分配（自上而下）：
 *   PAD(10) → 状态栏 BAR_H(28) → 10 间隙 → 画面 CAM_H(195) → 8 间隙
 *   → 状态胶囊(26) → 9 间隙 → 底部日期(24) → PAD(10)
 *   合计 = 10 + 28 + 10 + 195 + 8 + 26 + 9 + 24 + 10 = 320 ✓
 */
#define SCR_W     480
#define SCR_H     320
#define PAD       10      /* 外边距 */
#define BAR_H     28      /* 顶部状态栏高度 */
#define CAM_W     260     /* 摄像头画面宽（4:3） */
#define CAM_H     195     /* 摄像头画面高（4:3） */
#define CAM_POS_Y (PAD + BAR_H + 10)   /* 画面顶 = 48 */
#define PANEL_W   (SCR_W - 2 * PAD)    /* 通栏宽 = 460 */
#define CORNER_SZ 16      /* 取景框四角角标尺寸 */
#define ICON_SZ   48      /* 结果屏绘制图标画布尺寸 */
#define NET_ICON_SZ 16    /* 状态栏 WiFi 信号图标画布尺寸 */

/* ==================== 设计令牌（标准 RGB565；ui_col 字节对调 → 面板正确显色） ==================== */
static lv_color_t ui_col(uint16_t rgb565)
{
    lv_color_t c;
    c.full = __builtin_bswap16(rgb565);
    return c;
}
#define C_BG_BASE  0x0000   /* 黑底 */
#define C_BG_ELEV  0x2108   /* 暗灰卡片底 */
#define C_ACCENT   0xFDC0   /* 琥珀橙（品牌/激活/注册） */
#define C_TXT_PRI  0xFFFF   /* 白 */
#define C_TXT_SEC  0x8410   /* 灰 */
#define C_OK       0x07E0   /* 绿（通过） */
#define C_ERR      0xF800   /* 红（告警） */
#define C_OK_DK    0x0200   /* 深绿（成功屏底） */
#define C_ERR_DK   0x8000   /* 深红（陌生人屏底） */
#define C_ACC_DK   0xA180   /* 深琥珀（注册屏底） */

/* ==================== 屏幕 ==================== */
typedef enum { SC_HOME = 0, SC_SUCCESS, SC_STRANGER, SC_ENROLL, SC_CNT } ui_sc_t;
typedef enum { ICON_CHECK = 0, ICON_CROSS, ICON_PERSON } icon_type_t;

static lv_obj_t *g_screens[SC_CNT];
static lv_obj_t *g_status = NULL;       // 主界面提示文本
static lv_obj_t *g_success_name = NULL; // 成功屏姓名（卡片 child 1）
static lv_obj_t *g_enroll_name = NULL;  // 注册屏信息（卡片 child 2）
static uint32_t  g_st_at = 0;           // 瞬态屏进入时刻
static bool      g_st_vis = false;

static lv_obj_t *g_cam_canvas = NULL;
static lv_color_t *g_cam_canvas_buf = NULL;

/* 主界面日期 label（页脚，仅 1 个；由 clock_timer_cb 每秒刷新） */
static lv_obj_t *g_date_labels[SC_CNT] = { NULL };
static int       g_date_cnt = 0;

/* 顶部状态栏 WiFi 网络状态 label（每屏一个，由 gui_set_network_status 更新） */
static lv_obj_t *g_net_labels[SC_CNT] = { NULL };
static int       g_net_cnt = 0;

/* 顶部状态栏 WiFi 信号图标（每屏一个 canvas，随网络状态重绘） */
static lv_obj_t   *g_net_icons[SC_CNT] = { NULL };
static lv_color_t *g_net_icon_buf[SC_CNT] = { NULL };
static int         g_net_icon_cnt = 0;

/* 顶部状态栏 MQTT(上云) 状态 label（每屏一个，由 gui_set_mqtt_status 更新） */
static lv_obj_t *g_mqtt_labels[SC_CNT] = { NULL };
static int       g_mqtt_cnt = 0;

/* 顶部状态栏 MQTT(上云) 图标（每屏一个 canvas，随连接状态重绘） */
static lv_obj_t   *g_mqtt_icons[SC_CNT] = { NULL };
static lv_color_t *g_mqtt_icon_buf[SC_CNT] = { NULL };
static int         g_mqtt_icon_cnt = 0;

/* 结果屏绘制图标画布缓冲（PSRAM，按屏分配） */
static lv_color_t *g_icon_buf[SC_CNT] = { NULL };

/* LVGL 刷新缓冲行数：draw buffer 大小 = LCD_WIDTH * LVGL_BUF_LINES * sizeof(lv_color_t)
 * = 480 * 8 * 2 = 7680 字节。该 buffer 由 esp_lvgl_port 按 disp_cfg.flags 分配（见下方 .buff_dma）。
 * 注意：行数直接决定抢占多少内部 SRAM，调大前先确认内部 SRAM 余量。 */
#define LVGL_BUF_LINES 8

static void ui_show_screen(ui_sc_t id)
{
    if (id < SC_CNT && g_screens[id] != NULL) lv_scr_load(g_screens[id]);
}

/* 实时时钟：仅刷底部页脚的完整日期时间；未校时（SNTP 未同步）显示占位，
   联网校时后自动翻成真实走动时间。顶部状态栏不再单独显示 HH:MM。 */
static void clock_timer_cb(lv_timer_t *t)
{
    char dbuf[40];
    time_t now = time(NULL);
    struct tm tm_info;
    if (now > 1000000000 && localtime_r(&now, &tm_info) != NULL)
    {
        static const char *wd[7] = { "日", "一", "二", "三", "四", "五", "六" };
        /* 底部页脚：日期 + 星期 + 带秒时间，每秒走动，证明不是死时间 */
        snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d 周%s %02d:%02d:%02d",
                 tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday,
                 wd[tm_info.tm_wday], tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec);
    }
    else
    {
        snprintf(dbuf, sizeof(dbuf), "---- -- -- --:--:--");
    }
    for (int i = 0; i < SC_CNT; i++)
    {
        if (g_date_labels[i] != NULL) lv_label_set_text(g_date_labels[i], dbuf);
    }
}

/* ======================== 显示接入 ======================== */

static lv_disp_t *bsp_display_lcd_init(void)
{
    lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = lcd_get_panel_io_handle(),
        .panel_handle = lcd_get_panel_handle(),
        .buffer_size = LCD_WIDTH * LVGL_BUF_LINES,
        .double_buffer = false,
        .hres = LCD_WIDTH,
        .vres = LCD_HEIGHT,
        .monochrome = false,
        .rotation = { .swap_xy = (bool)LCD_SWAP_XY, .mirror_x = (bool)LCD_MIRROR_X, .mirror_y = (bool)LCD_MIRROR_Y },
        /* 【关键】draw buffer 必须落在内部 DMA 内存（buff_dma=true），不能放 PSRAM（buff_spiram）。
         *
         * 原理（ESP32-S3 硬件限制 + IDF 源码坐实）：
         *   1) lvgl_port_flush_callback() 把 draw buffer 原样交给 esp_lcd_panel_draw_bitmap，无中转拷贝；
         *   2) spi_master.c: setup_dma_priv_buffer() 判断是否要临时分配 priv TX buffer：
         *        need_malloc = is_ptr_ext ? (!use_psram || ...) : !esp_ptr_dma_capable(buffer)
         *      若 buffer 在 PSRAM（is_ptr_ext=1，且 esp_lcd 不设 SPI_TRANS_DMA_USE_PSRAM → use_psram=0）
         *        → need_malloc=1 → 每笔 color 传输都要在【内部 SRAM】抠一块 priv buffer 再 memcpy 给 DMA。
         *   3) 人脸识别推理 + 结果界面重绘时内部 SRAM 出现峰值，抠不出连续块 →
         *        "Failed to allocate priv TX buffer" → 刷屏失败 → 屏幕冻死。
         *
         * 改为 buff_dma=true 后 draw buffer 是内部 DMA-capable 内存，
         * esp_ptr_dma_capable() 为真 → need_malloc=0 → 一次 priv buffer 都不分配，该报错从根上消失。
         *
         * 代价：一次性静态占用内部 SRAM 7680 字节（换来刷屏零动态分配，稳）。
         * 这也是 esp_lvgl_port 官方 README 示例对 SPI 屏的推荐写法。 */
        .flags = { .buff_dma = true, .buff_spiram = false },
    };
    return lvgl_port_add_disp(&disp_cfg);
}

static lv_indev_t *bsp_display_indev_init(lv_disp_t *disp)
{
    if (tp_init() != ESP_OK) { ESP_LOGE(TAG, "tp_init failed"); return NULL; }
    esp_lcd_touch_handle_t tp = tp_get_handle();
    if (tp == NULL) { ESP_LOGE(TAG, "tp_get_handle returned NULL"); return NULL; }
    lvgl_port_touch_cfg_t touch_cfg = { .disp = disp, .handle = tp };
    return lvgl_port_add_touch(&touch_cfg);
}

/* ======================== UI 构建 ======================== */

static lv_obj_t * ui_scr_new(void)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_set_size(scr, SCR_W, SCR_H);
    lv_obj_set_style_bg_color(scr, ui_col(C_BG_BASE), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    return scr;
}

/* WiFi 信号图标（canvas 自绘）
 * level: 2=已联网（绿，双弧+圆点） / 1=联网中（灰，仅内弧） / 0=未联网（灰，双弧+红色斜杠）
 *
 * 画布背景填 ui_col(C_BG_ELEV)：与状态栏底色一致，视觉上等于透明。
 * （LV_IMG_CF_TRUE_COLOR 无 alpha 通道，填黑色会留下一块黑底。） */
static void draw_net_icon(lv_obj_t *canvas, int level)
{
    lv_canvas_fill_bg(canvas, ui_col(C_BG_ELEV), LV_OPA_COVER);

    lv_draw_arc_dsc_t arc_dsc;
    lv_draw_arc_dsc_init(&arc_dsc);
    arc_dsc.color   = ui_col(level >= 2 ? C_OK : C_TXT_SEC);
    arc_dsc.width   = 2;
    arc_dsc.opa     = LV_OPA_COVER;
    arc_dsc.rounded = 1;

    /* 圆心偏下，给上方两道弧留出空间 */
    const int cx = NET_ICON_SZ / 2;      /* 8 */
    const int cy = NET_ICON_SZ - 3;      /* 13 */

    /* 圆点用 4x4 圆形矩形画（比 r=1 的弧更可靠，不易踩 mask 边界） */
    lv_draw_rect_dsc_t dot_dsc;
    lv_draw_rect_dsc_init(&dot_dsc);
    dot_dsc.bg_color = arc_dsc.color;
    dot_dsc.bg_opa   = LV_OPA_COVER;
    dot_dsc.radius   = LV_RADIUS_CIRCLE;
    lv_canvas_draw_rect(canvas, cx - 2, cy - 2, 4, 4, &dot_dsc);

    lv_canvas_draw_arc(canvas, cx, cy, 4, 225, 315, &arc_dsc);      /* 内弧 */
    if (level != 1)
        lv_canvas_draw_arc(canvas, cx, cy, 7, 225, 315, &arc_dsc);  /* 外弧（信号强度） */

    if (level == 0)
    {
        /* 未联网：一道红色斜杠划掉，语义明确 */
        lv_draw_line_dsc_t slash_dsc;
        lv_draw_line_dsc_init(&slash_dsc);
        slash_dsc.color = ui_col(C_ERR);
        slash_dsc.width = 2;
        slash_dsc.opa   = LV_OPA_COVER;
        slash_dsc.round_start = 1;
        slash_dsc.round_end   = 1;
        lv_point_t slash_pts[2] = { {2, 2}, {13, 13} };
        lv_canvas_draw_line(canvas, slash_pts, 2, &slash_dsc);
    }
}

/* MQTT(上云) 状态图标（canvas 自绘）
 * level: 2=已上云（绿，上箭头） / 1=上云中（灰，上箭头） / 0=未上云（灰，上箭头 + 红色斜杠）
 *
 * 画布背景填 ui_col(C_BG_ELEV)：与状态栏底色一致，视觉上等于透明。
 * （LV_IMG_CF_TRUE_COLOR 无 alpha 通道，填黑色会留下一块黑底。） */
static void draw_mqtt_icon(lv_obj_t *canvas, int level)
{
    lv_canvas_fill_bg(canvas, ui_col(C_BG_ELEV), LV_OPA_COVER);

    lv_draw_line_dsc_t line_dsc;
    lv_draw_line_dsc_init(&line_dsc);
    line_dsc.color     = ui_col(level >= 2 ? C_OK : C_TXT_SEC);
    line_dsc.width     = 2;
    line_dsc.opa       = LV_OPA_COVER;
    line_dsc.round_start = 1;
    line_dsc.round_end   = 1;

    const int cx = NET_ICON_SZ / 2;      /* 8 */

    /* 上箭头：竖杆 + 箭头尖（语义"上云"） */
    lv_point_t shaft[2] = { {cx, 13}, {cx, 6} };
    lv_canvas_draw_line(canvas, shaft, 2, &line_dsc);
    lv_point_t head[3]  = { {cx - 3, 9}, {cx, 5}, {cx + 3, 9} };
    lv_canvas_draw_line(canvas, head, 3, &line_dsc);

    if (level == 0)
    {
        /* 未上云：红色斜杠划掉，与 WiFi 图标语义一致 */
        lv_draw_line_dsc_t slash_dsc;
        lv_draw_line_dsc_init(&slash_dsc);
        slash_dsc.color = ui_col(C_ERR);
        slash_dsc.width = 2;
        slash_dsc.opa   = LV_OPA_COVER;
        slash_dsc.round_start = 1;
        slash_dsc.round_end   = 1;
        lv_point_t slash_pts[2] = { {2, 2}, {13, 13} };
        lv_canvas_draw_line(canvas, slash_pts, 2, &slash_dsc);
    }
}

/* 顶部状态栏：暗色胶囊条 + 左侧状态色条 + 标题 + 就绪绿点 + WiFi 图标 + 网络文字 + 时钟
 *
 * 右侧元素由右向左依次排布（LV_ALIGN_RIGHT_MID，offset 为距状态栏右边缘的距离）：
 *   时钟(-10) ← 网络文字(-58) ← WiFi 图标(-112) ← 就绪绿点(-136)
 * 左侧标题占 20..116，与最左侧的绿点(316/460) 无重叠。 */
static void ui_status_bar(lv_obj_t * scr, const char * title, uint16_t accent)
{
    lv_obj_t * sb = lv_obj_create(scr);
    lv_obj_set_size(sb, PANEL_W, BAR_H);
    lv_obj_align(sb, LV_ALIGN_TOP_MID, 0, PAD);
    lv_obj_set_style_bg_color(sb, ui_col(C_BG_ELEV), 0);
    lv_obj_set_style_bg_opa(sb, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(sb, 8, 0);
    lv_obj_set_style_border_opa(sb, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(sb, LV_OBJ_FLAG_SCROLLABLE);

    /* 左侧状态色条 */
    lv_obj_t * stripe = lv_obj_create(sb);
    lv_obj_set_size(stripe, 4, BAR_H - 12);
    lv_obj_align(stripe, LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_set_style_bg_color(stripe, ui_col(accent), 0);
    lv_obj_set_style_bg_opa(stripe, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(stripe, 2, 0);
    lv_obj_set_style_border_opa(stripe, LV_OPA_TRANSP, 0);

    lv_obj_t * t = lv_label_create(sb);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, ui_col(C_TXT_PRI), 0);
    lv_obj_set_style_text_font(t, &lv_font_dot_16, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 20, 0);

    /* MQTT(上云) 状态图标（中部；初始为"未上云"，由 gui_set_mqtt_status 重绘）
     * 放在标题与右侧网络簇之间的空档，避免挤占 WiFi / 时钟。 */
    if (g_mqtt_icon_cnt < SC_CNT)
    {
        int i = g_mqtt_icon_cnt;
        if (g_mqtt_icon_buf[i] == NULL)
            g_mqtt_icon_buf[i] = (lv_color_t *)heap_caps_malloc(
                NET_ICON_SZ * NET_ICON_SZ * sizeof(lv_color_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
        if (g_mqtt_icon_buf[i])
        {
            lv_obj_t * ico = lv_canvas_create(sb);
            lv_canvas_set_buffer(ico, g_mqtt_icon_buf[i], NET_ICON_SZ, NET_ICON_SZ, LV_IMG_CF_TRUE_COLOR);
            draw_mqtt_icon(ico, 0);
            lv_obj_align(ico, LV_ALIGN_LEFT_MID, 130, 0);
            g_mqtt_icons[i] = ico;
            g_mqtt_icon_cnt++;
        }
        else ESP_LOGE(TAG, "mqtt icon buffer alloc failed");
    }

    /* MQTT(上云) 状态文字（由 gui_set_mqtt_status 更新：未上云/上云中=灰，已上云=绿） */
    lv_obj_t * mqtt = lv_label_create(sb);
    lv_label_set_text(mqtt, "未上云");
    lv_obj_set_style_text_color(mqtt, ui_col(C_TXT_SEC), 0);
    lv_obj_set_style_text_font(mqtt, &lv_font_dot_16, 0);
    lv_obj_align(mqtt, LV_ALIGN_LEFT_MID, 150, 0);
    if (g_mqtt_cnt < SC_CNT) g_mqtt_labels[g_mqtt_cnt++] = mqtt;

    /* 就绪绿点（系统/识别就绪指示，非联网状态） */
    lv_obj_t * dot = lv_obj_create(sb);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_style_radius(dot, 4, 0);
    lv_obj_set_style_bg_color(dot, ui_col(C_OK), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_opa(dot, LV_OPA_TRANSP, 0);
    lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -136, 0);

    /* WiFi 信号图标（初始为"未联网"；由 gui_set_network_status 重绘） */
    if (g_net_icon_cnt < SC_CNT)
    {
        int i = g_net_icon_cnt;
        if (g_net_icon_buf[i] == NULL)
            g_net_icon_buf[i] = (lv_color_t *)heap_caps_malloc(
                NET_ICON_SZ * NET_ICON_SZ * sizeof(lv_color_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
        if (g_net_icon_buf[i])
        {
            lv_obj_t * ico = lv_canvas_create(sb);
            lv_canvas_set_buffer(ico, g_net_icon_buf[i], NET_ICON_SZ, NET_ICON_SZ, LV_IMG_CF_TRUE_COLOR);
            draw_net_icon(ico, 0);
            lv_obj_align(ico, LV_ALIGN_RIGHT_MID, -112, 0);
            g_net_icons[i] = ico;
            g_net_icon_cnt++;
        }
        else ESP_LOGE(TAG, "net icon buffer alloc failed");
    }

    /* 网络状态文字（由 gui_set_network_status 更新：未联网/联网中=灰，已联网=绿）
     * 只显示连接状态，不显示 IP（IP 属于工程调试信息，对门禁使用者无意义）。 */
    lv_obj_t * net = lv_label_create(sb);
    lv_label_set_text(net, "未联网");
    lv_obj_set_style_text_color(net, ui_col(C_TXT_SEC), 0);
    lv_obj_set_style_text_font(net, &lv_font_dot_16, 0);
    lv_obj_align(net, LV_ALIGN_RIGHT_MID, -58, 0);
    if (g_net_cnt < SC_CNT) g_net_labels[g_net_cnt++] = net;
}

/* 取景框单角：用 lv_line 画 L 形角标（该 LVGL 版本不支持单边边框，故用线段） */
static void ui_corner(lv_obj_t * parent, int x, int y, bool top, bool left, bool right, bool bottom)
{
    lv_obj_t * line = lv_line_create(parent);
    lv_obj_set_size(line, CORNER_SZ, CORNER_SZ);
    lv_obj_set_pos(line, x, y);
    lv_point_t pts[3];
    if (top && left)        { pts[0] = (lv_point_t){0, CORNER_SZ - 1}; pts[1] = (lv_point_t){0, 0}; pts[2] = (lv_point_t){CORNER_SZ - 1, 0}; }
    else if (top && right)  { pts[0] = (lv_point_t){0, 0};       pts[1] = (lv_point_t){CORNER_SZ - 1, 0}; pts[2] = (lv_point_t){CORNER_SZ - 1, CORNER_SZ - 1}; }
    else if (bottom && left){ pts[0] = (lv_point_t){0, 0};       pts[1] = (lv_point_t){0, CORNER_SZ - 1}; pts[2] = (lv_point_t){CORNER_SZ - 1, CORNER_SZ - 1}; }
    else                    { pts[0] = (lv_point_t){0, CORNER_SZ - 1}; pts[1] = (lv_point_t){CORNER_SZ - 1, CORNER_SZ - 1}; pts[2] = (lv_point_t){CORNER_SZ - 1, 0}; }
    lv_line_set_points(line, pts, 3);
    lv_obj_set_style_line_color(line, ui_col(C_ACCENT), 0);
    lv_obj_set_style_line_width(line, 3, 0);
    lv_obj_set_style_line_rounded(line, true, 0);
}

/* 在画布上绘制结果图标（透明底 + 白色线条） */
static void draw_icon(lv_obj_t *canvas, icon_type_t type)
{
    /* 背景填卡片底色（C_BG_ELEV）而不是黑色：LV_IMG_CF_TRUE_COLOR 无 alpha 通道，
       fill_bg 的 opa 参数对它无效，填黑色会在卡片上留下一块突兀的黑底。 */
    lv_canvas_fill_bg(canvas, ui_col(C_BG_ELEV), LV_OPA_COVER);
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_white();
    d.width = 6;
    d.round_start = 1;
    d.round_end = 1;
    d.opa = LV_OPA_COVER;

    if (type == ICON_CHECK)
    {
        lv_point_t p[3] = { {14, 30}, {22, 38}, {36, 16} };
        lv_canvas_draw_line(canvas, p, 3, &d);
    }
    else if (type == ICON_CROSS)
    {
        lv_point_t p1[2] = { {16, 16}, {32, 32} };
        lv_point_t p2[2] = { {32, 16}, {16, 32} };
        lv_canvas_draw_line(canvas, p1, 2, &d);
        lv_canvas_draw_line(canvas, p2, 2, &d);
    }
    else /* ICON_PERSON：+ 号 */
    {
        lv_point_t p1[2] = { {24, 13}, {24, 35} };
        lv_point_t p2[2] = { {13, 24}, {35, 24} };
        lv_canvas_draw_line(canvas, p1, 2, &d);
        lv_canvas_draw_line(canvas, p2, 2, &d);
    }
}

/* 结果卡：暗色卡片 + 绘制图标(白) + 标题(name) + 副标题(sub)
 * 子对象顺序固定：child0=图标, child1=标题(name), child2=副标题(sub) */
static lv_obj_t * ui_result_card(lv_obj_t * scr, const char * title, uint16_t dot_color, ui_sc_t id, icon_type_t icon)
{
    lv_obj_t * card = lv_obj_create(scr);
    lv_obj_set_size(card, PANEL_W, 180);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 6);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(card, ui_col(C_BG_ELEV), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, ui_col(dot_color), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(card, 14, 0);

    /* 图标画布（child0）：透明底，仅白色线条可见 */
    lv_obj_t * icon_obj = lv_canvas_create(card);
    if (g_icon_buf[id] == NULL)
        g_icon_buf[id] = (lv_color_t *)heap_caps_malloc(ICON_SZ * ICON_SZ * sizeof(lv_color_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    if (g_icon_buf[id])
    {
        lv_canvas_set_buffer(icon_obj, g_icon_buf[id], ICON_SZ, ICON_SZ, LV_IMG_CF_TRUE_COLOR);
        draw_icon(icon_obj, icon);
    }
    else ESP_LOGE(TAG, "icon buffer alloc failed");

    lv_obj_t * name = lv_label_create(card);
    lv_label_set_text(name, title);
    lv_obj_set_style_text_color(name, ui_col(C_TXT_PRI), 0);
    lv_obj_set_style_text_font(name, &lv_font_dot_16, 0);

    lv_obj_t * sub = lv_label_create(card);
    lv_label_set_text(sub, " ");
    lv_obj_set_style_text_color(sub, ui_col(C_TXT_SEC), 0);
    lv_obj_set_style_text_font(sub, &lv_font_dot_16, 0);
    return card;
}

/* 主界面：状态栏 + 摄像头画面卡（含四角取景角标）+ 状态胶囊 + 底部日期 */
static void build_home(void)
{
    lv_obj_t * scr = ui_scr_new();
    ui_status_bar(scr, "智能门禁系统", C_ACCENT);

    int cam_x = (SCR_W - CAM_W) / 2;

    /* 摄像头画面卡：4:3 canvas（缓冲在 PSRAM）+ 圆角 + 琥珀描边 */
    if (g_cam_canvas_buf == NULL)
        g_cam_canvas_buf = (lv_color_t *)heap_caps_malloc(CAM_W * CAM_H * sizeof(lv_color_t), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    if (g_cam_canvas_buf)
    {
        g_cam_canvas = lv_canvas_create(scr);
        lv_canvas_set_buffer(g_cam_canvas, g_cam_canvas_buf, CAM_W, CAM_H, LV_IMG_CF_TRUE_COLOR);
        lv_obj_set_pos(g_cam_canvas, cam_x, CAM_POS_Y);
        lv_obj_set_style_radius(g_cam_canvas, 8, 0);
        lv_obj_set_style_clip_corner(g_cam_canvas, true, 0);
        lv_obj_set_style_border_width(g_cam_canvas, 2, 0);
        lv_obj_set_style_border_color(g_cam_canvas, ui_col(C_ACCENT), 0);
    }
    else ESP_LOGE(TAG, "cam canvas buffer alloc failed");

    /* 取景框四角（L 形角标，人脸识别终端标志性外观）：压在画面四角内侧 */
    ui_corner(scr, cam_x, CAM_POS_Y, true, true, false, false);                                            /* 左上：上+左 */
    ui_corner(scr, cam_x + CAM_W - CORNER_SZ, CAM_POS_Y, true, false, true, false);                         /* 右上：上+右 */
    ui_corner(scr, cam_x, CAM_POS_Y + CAM_H - CORNER_SZ, false, true, false, true);                         /* 左下：下+左 */
    ui_corner(scr, cam_x + CAM_W - CORNER_SZ, CAM_POS_Y + CAM_H - CORNER_SZ, false, false, false, true);    /* 右下：下+右 */

    /* 状态胶囊（g_status 由 gui_update_status 更新） */
    lv_obj_t * pill = lv_obj_create(scr);
    lv_obj_set_size(pill, PANEL_W, 26);
    lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, CAM_POS_Y + CAM_H + 8);
    lv_obj_set_style_bg_color(pill, ui_col(C_BG_ELEV), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pill, 13, 0);
    lv_obj_set_style_border_opa(pill, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    g_status = lv_label_create(pill);
    lv_label_set_text(g_status, "请正对摄像头");
    lv_obj_set_style_text_color(g_status, ui_col(C_TXT_PRI), 0);
    lv_obj_set_style_text_font(g_status, &lv_font_dot_16, 0);
    lv_obj_center(g_status);

    /* 底部实时时间（居中；不再显示按键操作提示） */
    lv_obj_t * footer = lv_obj_create(scr);
    lv_obj_set_size(footer, PANEL_W, 24);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -PAD);
    lv_obj_set_style_bg_opa(footer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_opa(footer, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(footer, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t * date_label = lv_label_create(footer);
    lv_label_set_text(date_label, "---- -- -- --:--:--");
    lv_obj_set_style_text_color(date_label, ui_col(C_TXT_SEC), 0);
    lv_obj_set_style_text_font(date_label, &lv_font_dot_16, 0);
    lv_obj_center(date_label);
    if (g_date_cnt < SC_CNT) g_date_labels[g_date_cnt++] = date_label;

    g_screens[SC_HOME] = scr;
}

static void build_success(void)
{
    lv_obj_t * scr = ui_scr_new();
    lv_obj_set_style_bg_color(scr, ui_col(C_OK_DK), 0);   /* 深绿底，一眼区分 */
    ui_status_bar(scr, "已验证", C_OK);
    lv_obj_t * card = ui_result_card(scr, "张三", C_OK, SC_SUCCESS, ICON_CHECK);
    g_success_name = lv_obj_get_child(card, 1);           /* 姓名 label（child1） */
    lv_obj_t * sub = lv_obj_get_child(card, 2);
    lv_label_set_text(sub, "欢迎回家");
    lv_obj_set_style_text_color(sub, ui_col(C_TXT_SEC), 0);
    g_screens[SC_SUCCESS] = scr;
}

static void build_stranger(void)
{
    lv_obj_t * scr = ui_scr_new();
    lv_obj_set_style_bg_color(scr, ui_col(C_ERR_DK), 0);  /* 深红底，一眼区分 */
    ui_status_bar(scr, "陌生人告警", C_ERR);
    lv_obj_t * card = ui_result_card(scr, "陌生人", C_ERR, SC_STRANGER, ICON_CROSS);
    lv_obj_t * sub = lv_obj_get_child(card, 2);
    lv_label_set_text(sub, "禁止通行");
    lv_obj_set_style_text_color(sub, ui_col(C_TXT_SEC), 0);
    g_screens[SC_STRANGER] = scr;
}

static void build_enroll(void)
{
    lv_obj_t * scr = ui_scr_new();
    lv_obj_set_style_bg_color(scr, ui_col(C_ACC_DK), 0);  /* 深琥珀底 */
    ui_status_bar(scr, "注册新成员", C_ACCENT);
    lv_obj_t * card = ui_result_card(scr, "注册成功", C_ACCENT, SC_ENROLL, ICON_PERSON);
    g_enroll_name = lv_obj_get_child(card, 2);            /* 信息 label（child2） */
    lv_label_set_text(g_enroll_name, "已录入：Person_1");
    lv_obj_set_style_text_color(g_enroll_name, ui_col(C_TXT_SEC), 0);
    g_screens[SC_ENROLL] = scr;
}

static void gui_build_ui(void)
{
    build_home();
    build_success();
    build_stranger();
    build_enroll();
    lv_scr_load(g_screens[SC_HOME]);
}

static void gui_update_status(const char *text)
{
    if (g_status == NULL) return;
    if (lvgl_port_lock(0)) { lv_label_set_text(g_status, text); lvgl_port_unlock(); }
}

/* 网络(WiFi)状态：遍历各屏状态栏，在 lvgl_port_lock 下同步更新文字、颜色与信号图标。
   由 wifi_config.c 的连接回调调用（可能在系统 event-loop 任务上下文）。
   只显示"未联网 / 联网中 / 已联网"，不再显示 IP。 */
void gui_set_network_status(gui_net_state_t st)
{
    const char *txt;
    int level;
    if (st == NET_ON)
    {
        txt = "已联网"; level = 2;
    }
    else if (st == NET_CONNECTING)
    {
        txt = "联网中"; level = 1;
    }
    else
    {
        txt = "未联网"; level = 0;
    }

    for (int i = 0; i < SC_CNT; i++)
    {
        if (lvgl_port_lock(0))
        {
            if (g_net_labels[i] != NULL)
            {
                lv_label_set_text(g_net_labels[i], txt);
                lv_obj_set_style_text_color(g_net_labels[i],
                    ui_col(level >= 2 ? C_OK : C_TXT_SEC), 0);
            }
            if (g_net_icons[i] != NULL) draw_net_icon(g_net_icons[i], level);
            lvgl_port_unlock();
        }
    }
}

/* MQTT(上云)连接状态：遍历各屏状态栏，同步更新文字、颜色与上云图标。
   由 mqtt_task.c 的连接事件回调调用（可能在 MQTT 客户端 event 任务上下文）。
   只显示"未上云 / 上云中 / 已上云"，不显示 broker / 主题等调试信息。 */
void gui_set_mqtt_status(gui_mqtt_state_t st)
{
    const char *txt;
    int level;
    if (st == MQ_ON)
    {
        txt = "已上云"; level = 2;
    }
    else if (st == MQ_CONNECTING)
    {
        txt = "上云中"; level = 1;
    }
    else
    {
        txt = "未上云"; level = 0;
    }

    for (int i = 0; i < SC_CNT; i++)
    {
        if (lvgl_port_lock(0))
        {
            if (g_mqtt_labels[i] != NULL)
            {
                lv_label_set_text(g_mqtt_labels[i], txt);
                lv_obj_set_style_text_color(g_mqtt_labels[i],
                    ui_col(level >= 2 ? C_OK : C_TXT_SEC), 0);
            }
            if (g_mqtt_icons[i] != NULL) draw_mqtt_icon(g_mqtt_icons[i], level);
            lvgl_port_unlock();
        }
    }
}

void gui_update_canvas(const uint16_t *frame, int w, int h)
{
    if (g_cam_canvas == NULL || g_cam_canvas_buf == NULL || frame == NULL) return;
    if (w <= 0 || h <= 0) return;
    if (lvgl_port_lock(0))
    {
        const int bw = CAM_W, bh = CAM_H;
        if (w == bw && h == bh) memcpy(g_cam_canvas_buf, frame, (size_t)bw * bh * sizeof(lv_color_t));
        else
        {
            /* 4:3 卡 contain：等比缩放整帧（画布与帧皆 4:3 → 无裁剪，全脸可见） */
            int vis_h = (int)((long)bh * w / bw);
            if (vis_h > h) vis_h = h;
            if (vis_h <= 0) { lvgl_port_unlock(); return; }
            int top = (h - vis_h) / 2;
            for (int by = 0; by < bh; ++by)
            {
                int sy = top + (int)((long)by * vis_h / bh);
                if (sy >= h) sy = h - 1;
                for (int bx = 0; bx < bw; ++bx)
                {
                    int sx = (int)((long)bx * w / bw);
                    if (sx >= w) sx = w - 1;
                    g_cam_canvas_buf[by * bw + bx] = (lv_color_t)frame[sy * w + sx];
                }
            }
        }
        lv_obj_invalidate(g_cam_canvas);
        lvgl_port_unlock();
    }
}

/* ======================== gui_q 消费（识别事件 → 切屏） ======================== */

static void gui_msg_task(void *arg)
{
    gui_msg_t msg;
    while (true)
    {
        if (xQueueReceive(gui_q, &msg, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            switch (msg.evt)
            {
                case GUI_EVT_RECOGNIZED:
                    if (lvgl_port_lock(0))
                    {
                        if (g_success_name) lv_label_set_text(g_success_name, msg.text);
                        ui_show_screen(SC_SUCCESS);
                        g_st_vis = true; g_st_at = xTaskGetTickCount();
                        lvgl_port_unlock();
                    }
                    break;
                case GUI_EVT_UNKNOWN:
                    if (lvgl_port_lock(0)) { ui_show_screen(SC_STRANGER); g_st_vis = true; g_st_at = xTaskGetTickCount(); lvgl_port_unlock(); }
                    break;
                case GUI_EVT_ENROLL_OK:
                    if (lvgl_port_lock(0))
                    {
                        char buf[48]; snprintf(buf, sizeof(buf), "已录入：%s", msg.text);
                        if (g_enroll_name) lv_label_set_text(g_enroll_name, buf);
                        ui_show_screen(SC_ENROLL);
                        g_st_vis = true; g_st_at = xTaskGetTickCount();
                        lvgl_port_unlock();
                    }
                    break;
                case GUI_EVT_PROMPT:
                    if (msg.text[0] != '\0') break;    // 带文字提示不切屏
                    if (lvgl_port_lock(0)) { ui_show_screen(SC_HOME); g_st_vis = false; lvgl_port_unlock(); }
                    break;
                default:
                    if (lvgl_port_lock(0)) { ui_show_screen(SC_HOME); g_st_vis = false; lvgl_port_unlock(); }
                    gui_update_status("请对准人脸");
                    break;
            }
        }
        /* 瞬态屏 4s 自动回主页 */
        if (g_st_vis && g_st_at != 0 && (xTaskGetTickCount() - g_st_at) > pdMS_TO_TICKS(4000))
        {
            if (lvgl_port_lock(0)) { ui_show_screen(SC_HOME); lvgl_port_unlock(); }
            g_st_vis = false; g_st_at = 0;
        }
    }
}

/* ======================== 对外启动接口 ======================== */

esp_err_t gui_task_start(void)
{
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_port_init(&lvgl_cfg);

    g_disp = bsp_display_lcd_init();
    if (g_disp == NULL) { ESP_LOGE(TAG, "add_disp failed"); return ESP_FAIL; }

    g_indev = bsp_display_indev_init(g_disp);
    if (g_indev == NULL) ESP_LOGW(TAG, "touch not added (non-fatal)");

    lcd_set_color(0xFFFF);

    lvgl_port_lock(0);
    gui_build_ui();
    lvgl_port_unlock();

    /* 实时时钟（1s 刷新，未校时显示 --:--） */
    lv_timer_create(clock_timer_cb, 1000, NULL);

    if (xTaskCreatePinnedToCore(gui_msg_task, "gui_msg_task", 4 * 1024, NULL, 5, NULL, 1) != pdPASS)
    { ESP_LOGE(TAG, "gui_msg_task create failed"); return ESP_FAIL; }

    ESP_LOGI(TAG, "gui_task started");
    return ESP_OK;
}
