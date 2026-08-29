# 递归搜索所有源文件（.c 与 .cpp，人脸识别模块为 C++ 实现，依赖本地组件 esp-dl）
file(GLOB_RECURSE ALL_SRCS "camera.c" "gui_task.c" "main.c" "lcd.c" "who_human_face_recognition.cpp" "./*.c" "./*.cpp")

# 注册组件
# SRCS: 源文件列表
# INCLUDE_DIRS: 头文件目录列表（"." 为本目录，"font" 为点阵字库目录）
# EMBED_FILES: 嵌入的文件列表
# REQUIRES: 显式声明本组件直接依赖的其它组件（保证链接符号可见，
#           且让 lvgl 在本组件之前完成注册，下面的 LV_CONF_PATH 注入才能查到它的 target）
idf_component_register(SRCS ${ALL_SRCS}
                       INCLUDE_DIRS "." "font"
                       EMBED_FILES "open.pcm" "re.pcm" "leave.pcm"
                       REQUIRES lvgl__lvgl
                                espressif__esp_lvgl_port
                                esp_lcd
                                espressif__esp_lcd_st7796
                                espressif__esp_lcd_touch
                                cfscn__esp_lcd_touch_ft6x36
                                esp-dl
                                espressif__esp32-camera
                                espressif__esp_jpeg
                                espressif__es8311
                                esp_wifi
                                esp_netif
                                esp_event
                                nvs_flash
                                mqtt)

# 让 LVGL 库编译时加载本工程的 main/lv_conf.h（覆盖 LVGL 默认的 LV_CONF_INCLUDE_SIMPLE）
# 不加这一行，LVGL 库会用自己的默认配置，我们在 lv_conf.h 里写的颜色字节序 /
# 内存大小 / 字体开关都生效不了。
# 注意：ESP-IDF v5.5 已删除 idf_component_get_target，改用 idf_component_get_property
#       取其 COMPONENT_LIB 属性拿到库 target 名。
idf_component_get_property(__lvgl_target lvgl__lvgl COMPONENT_LIB)
target_compile_definitions(${__lvgl_target} PUBLIC
    "-DLV_CONF_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/lv_conf.h\"")
