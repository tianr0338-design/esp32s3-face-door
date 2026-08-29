/**
 * @file    lv_font_dot_matrix.h
 * @brief   把本地取模的点阵字库（FontDotMatrix16/32）包装成 LVGL v8 的 lv_font_t
 *
 * @note    设计要点：
 *          - LVGL 通过 lv_font_t 的 get_glyph_dsc / get_glyph_bitmap 两个回调访问字体，
 *            这里把两个回调指向本地查表函数，让 LVGL 把本地点阵字库当成普通 LVGL 字体用。
 *          - 1 bit-per-pixel（bpp=1）—— 字模只有 0/1，无抗锯齿灰像素，
 *            彻底绕开之前 ST7796 BGR + 矢量字体灰像素引发的"白字夹彩色" bug。
 *          - 仅依赖 LVGL 通用类型 (lv_font_t / lv_font_glyph_dsc_t)，不依赖任何
 *            LV_USE_FONT_MONTSERRAT_* 配置（即使 lv_conf.h 未生效也能用）。
 */

#ifndef LV_FONT_DOT_MATRIX_H
#define LV_FONT_DOT_MATRIX_H

#include "lvgl.h" /**< 需要 lv_font_t / lv_font_glyph_dsc_t 类型定义 */

/** 16x16 点阵字体：覆盖 ASCII + 中文 + 常用符号（g_font_dot_matrix_16_index 共 3891 字） */
extern const lv_font_t lv_font_dot_16;

/** 32x32 点阵字体：覆盖少量字符（g_font_dot_matrix_32_index 共 147 字，作大标题用） */
extern const lv_font_t lv_font_dot_32;

#endif /* LV_FONT_DOT_MATRIX_H */