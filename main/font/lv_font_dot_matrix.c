/**
 * @file    lv_font_dot_matrix.c
 * @brief   把本地取模的点阵字库（FontDotMatrix16/32）适配为 LVGL v8 的 lv_font_t
 *
 * @note    工作原理：
 *          - LVGL 调用 get_glyph_dsc(...) 询问某个 Unicode 码点的字形描述符；
 *            我们把 unicode 转 UTF-8 字节，再去 g_font_dot_matrix_XX_index[] 表里查表匹配。
 *          - 命中则填写 adv_w / box_w / box_h / bpp=1，返回 true；
 *          - 调用 get_glyph_bitmap(...) 时直接返回对应行（g_font_dot_matrix_XX[idx]）的裸字节首地址。
 *          - bpp=1（每像素 1 bit）意味着 0=背景色、1=前景色，无抗锯齿灰像素，
 *            完全免疫 ST7796 MADCTL BGR 位带来的 R/B 通道互换——之前"白字夹彩色"的
 *            根因就是矢量字体边缘灰像素被字节序错位解释成彩色，本字库无此问题。
 */

#include "lv_font_dot_matrix.h"      /**< 自身对外接口 */
#include "FontDotMatrix16.h"          /**< 16x16 点阵字库：索引 + 位图数据 */
#include "FontDotMatrix32.h"          /**< 32x32 点阵字库：索引 + 位图数据 */
#include <string.h>                   /**< strncmp 索引匹配 */
#include "esp_log.h"                  /**< ESP_LOGE / ESP_LOGW 调试输出 */

static const char *TAG = "font_dot";  /**< 本模块日志 TAG */

/* ============ 通用辅助 ============ */

/**
 * @brief 将 Unicode 码点编码成 UTF-8 字节序列（与 FontDotMatrix*.c 的 GetUtf8CharLength 语义对齐）
 * @param unicode LVGL 传入的 Unicode 码点
 * @param utf8    输出缓冲区（至少 4 字节）
 * @return        UTF-8 字节长度（1~4）
 */
static int dot_unicode_to_utf8(uint32_t unicode, uint8_t utf8[4])
{
    if (unicode < 0x80)
    {
        /* 单字节 UTF-8 (0xxxxxxx) */
        utf8[0] = (uint8_t)unicode;
        return 1;
    }
    if (unicode < 0x800)
    {
        /* 双字节 UTF-8 (110xxxxx 10xxxxxx) */
        utf8[0] = (uint8_t)(0xC0 | (unicode >> 6));
        utf8[1] = (uint8_t)(0x80 | (unicode & 0x3F));
        return 2;
    }
    if (unicode < 0x10000)
    {
        /* 三字节 UTF-8 (1110xxxx 10xxxxxx 10xxxxxx)——汉字主要落在这里 */
        utf8[0] = (uint8_t)(0xE0 | (unicode >> 12));
        utf8[1] = (uint8_t)(0x80 | ((unicode >> 6) & 0x3F));
        utf8[2] = (uint8_t)(0x80 | (unicode & 0x3F));
        return 3;
    }
    /* 四字节 UTF-8 (11110xxx ... ) */
    utf8[0] = (uint8_t)(0xF0 | (unicode >> 18));
    utf8[1] = (uint8_t)(0x80 | ((unicode >> 12) & 0x3F));
    utf8[2] = (uint8_t)(0x80 | ((unicode >> 6) & 0x3F));
    utf8[3] = (uint8_t)(0x80 | (unicode & 0x3F));
    return 4;
}

/**
 * @brief 在点阵字库的索引表里按 UTF-8 字节序列查表，返回位图行号；查不到返回 -1
 */
static int dot_find_index(const char *index_table[], int table_size,
                          const uint8_t *utf8, int utf8_len)
{
    for (int i = 0; i < table_size; i++)
    {
        if (strncmp(index_table[i], (const char *)utf8, (size_t)utf8_len) == 0)
        {
            return i;
        }
    }
    return -1;
}

/**
 * @brief 反转一个字节的位序（bit 7 ↔ bit 0）
 *
 * @note  本地点阵字库是"取模走向：低位在前"（最左像素 = 字节 bit 0），
 *        但 LVGL 在 bpp=1 时从 bitmask=0x80 开始右移读像素（最左像素 = bit 7）。
 *        直接喂数据会左右镜像，所以要在 get_glyph_bitmap 里逐字节位反转。
 */
static uint8_t reverse_bits_8(uint8_t b)
{
    /* 标准位反转算法 */
    b = (uint8_t)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = (uint8_t)((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = (uint8_t)((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

/* 位反转输出缓冲：按最大字形 32x32=128 字节分配。
 * LVGL 渲染上下文单线程（lv_timer_handler 内部串行执行），
 * 在 get_glyph_bitmap 把位反转后的数据写入此缓冲返回给 LVGL，
 * LVGL 当帧读完即用，不会跨调用持有旧指针，因此静态缓冲安全。 */
static uint8_t s_bitmap_buf[128];

/* ============ 16x16 字库 ============ */

static bool font16_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc,
                                 uint32_t letter, uint32_t letter_next)
{
    (void)letter_next; /* 点阵字库无 kerning */

    uint8_t utf8[4];
    int len = dot_unicode_to_utf8(letter, utf8);
    int table_size = (int)(sizeof(g_font_dot_matrix_16_index) / sizeof(g_font_dot_matrix_16_index[0]));
    int idx = dot_find_index(g_font_dot_matrix_16_index, table_size, utf8, len);

    /* 限频调试：前 8 次调用打印 letter/utf8/idx，便于诊断"是否找到了字" */
    static int log_count = 0;
    if (log_count < 8)
    {
        ESP_LOGW(TAG, "font16 letter=0x%X utf8=[%02X %02X %02X] len=%d idx=%d/%d",
                 letter, utf8[0], utf8[1], utf8[2], len, idx, table_size);
        log_count++;
    }

    /* 找不到字时返回 placeholder（白方块）—— 让 label 一定有可见内容，便于诊断"字找不到"vs"回调被绕过" */
    if (idx < 0)
    {
        dsc->resolved_font   = font;
        dsc->adv_w           = 16;  /* LVGL 的 dsc->adv_w 是"像素"单位（非 4.4 定点）；参考可跑通工程用 16 */
        dsc->box_w           = 16;
        dsc->box_h           = 16;
        dsc->ofs_x           = 0;
        dsc->ofs_y           = -13; /* 配合 line_height=16/base_line=13 顶部对齐，参考工程同款 */
        dsc->bpp             = 1;
        dsc->is_placeholder  = 0;  /* 不设 1，避免 LVGL 自己画默认方框覆盖我们的全 0xFF */
        return true;
    }

    dsc->resolved_font   = font;
    dsc->adv_w           = 16;  /* LVGL 的 dsc->adv_w 是"像素"单位（非 4.4 定点）；参考可跑通工程用 16 */
    dsc->box_w           = 16;
    dsc->box_h           = 16;
    dsc->ofs_x           = 0;
    dsc->ofs_y           = -13; /* 配合 line_height=16/base_line=13 顶部对齐，参考工程同款 */
    dsc->bpp             = 1;  /* 1 bit per pixel，点阵字体 */
    dsc->is_placeholder  = 0;

    return true;
}

static const uint8_t *font16_get_glyph_bitmap(const lv_font_t *font, uint32_t letter)
{
    (void)font;

    uint8_t utf8[4];
    int len = dot_unicode_to_utf8(letter, utf8);
    int idx = dot_find_index(g_font_dot_matrix_16_index,
                             (int)(sizeof(g_font_dot_matrix_16_index) / sizeof(g_font_dot_matrix_16_index[0])),
                             utf8, len);
    if (idx < 0)
    {
        /* placeholder：返回全 0xFF（16×16 全白方块） */
        memset(s_bitmap_buf, 0xFF, 32);
        return s_bitmap_buf;
    }
    /* 位反转：本地点阵字库 LSB-first，LVGL bpp=1 期望 MSB-first */
    const uint8_t *src = (const uint8_t *)g_font_dot_matrix_16[idx];
    for (int i = 0; i < 32; i++)
    {
        s_bitmap_buf[i] = reverse_bits_8(src[i]);
    }
    return s_bitmap_buf;
}

const lv_font_t lv_font_dot_16 = {
    .get_glyph_dsc    = font16_get_glyph_dsc,
    .get_glyph_bitmap = font16_get_glyph_bitmap,
    .line_height      = 16,
    .base_line        = 13,    /* 配合 ofs_y=-13 让 16x16 字形顶部对齐（参考可跑通工程同款） */
    .subpx            = LV_FONT_SUBPX_NONE,
    .underline_position  = 0,
    .underline_thickness = 0,
    .dsc              = NULL,
    .fallback         = NULL,
};

/* ============ 32x32 字库 ============ */

static bool font32_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc,
                                 uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;

    uint8_t utf8[4];
    int len = dot_unicode_to_utf8(letter, utf8);
    int idx = dot_find_index(g_font_dot_matrix_32_index,
                             (int)(sizeof(g_font_dot_matrix_32_index) / sizeof(g_font_dot_matrix_32_index[0])),
                             utf8, len);
    if (idx < 0)
    {
        return false;
    }

    dsc->resolved_font   = font;
    dsc->adv_w           = 32;  /* LVGL 的 dsc->adv_w 是"像素"单位（非 4.4 定点）；参考工程同理 */
    dsc->box_w           = 32;
    dsc->box_h           = 32;
    dsc->ofs_x           = 0;
    dsc->ofs_y           = -29; /* 配合 line_height=32/base_line=29 顶部对齐（参考工程 16 字号用 -13） */
    dsc->bpp             = 1;
    dsc->is_placeholder  = 0;

    return true;
}

static const uint8_t *font32_get_glyph_bitmap(const lv_font_t *font, uint32_t letter)
{
    (void)font;

    uint8_t utf8[4];
    int len = dot_unicode_to_utf8(letter, utf8);
    int idx = dot_find_index(g_font_dot_matrix_32_index,
                             (int)(sizeof(g_font_dot_matrix_32_index) / sizeof(g_font_dot_matrix_32_index[0])),
                             utf8, len);
    if (idx < 0)
    {
        /* placeholder：返回全 0xFF（32×32 全白方块） */
        memset(s_bitmap_buf, 0xFF, 128);
        return s_bitmap_buf;
    }
    /* 位反转：本地点阵字库 LSB-first，LVGL bpp=1 期望 MSB-first */
    const uint8_t *src = (const uint8_t *)g_font_dot_matrix_32[idx];
    for (int i = 0; i < 128; i++)
    {
        s_bitmap_buf[i] = reverse_bits_8(src[i]);
    }
    return s_bitmap_buf;
}

const lv_font_t lv_font_dot_32 = {
    .get_glyph_dsc    = font32_get_glyph_dsc,
    .get_glyph_bitmap = font32_get_glyph_bitmap,
    .line_height      = 32,
    .base_line        = 29,    /* 配合 ofs_y=-29 让 32x32 字形顶部对齐（参考工程 16 字号用 13） */
    .subpx            = LV_FONT_SUBPX_NONE,
    .underline_position  = -2,
    .underline_thickness = 1,
    .dsc              = NULL,
    .fallback         = NULL,
};