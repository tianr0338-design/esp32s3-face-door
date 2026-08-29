/**
 * @file    time_sync.c
 * @brief   网络校时（SNTP）模块
 *
 * 功能：
 *   - 设置时区为北京时间（CST-8，UTC+8）；
 *   - 以轮询模式启动 SNTP，主用 ntp.aliyun.com、备用 pool.ntp.org；
 *   - 非阻塞返回：校时在后台进行，完成后 time() 返回真实时间。
 *
 * 说明：
 *   主界面时钟（gui_task.c 的 clock_timer_cb 每 1s 刷新）依赖 time() 被校时。
 *   未校时前显示 "--:--"（顶部）/ "---- -- --"（底部）；校时成功后自动翻成真实时间，
 *   解决"死时间"问题。
 */

#include "time_sync.h"
#include "esp_log.h"
#include "lwip/apps/sntp.h"   /* sntp_setoperatingmode / sntp_setservername / sntp_init */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <time.h>              /* time / struct tm / localtime_r */
#include <stdlib.h>           /* setenv */

static const char *TAG = "time_sync";

void time_sync_init(void)
{
    /* 时区：北京时间 UTC+8（POSIX 写法 CST-8 表示比 UTC 早 8 小时） */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* 轮询模式 + NTP 服务器（sdkconfig 已开 SNTP 与 SNTP_SERVER_DNS，支持域名） */
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_setservername(0, "ntp.aliyun.com");
    sntp_setservername(1, "pool.ntp.org");
    sntp_init();

    ESP_LOGI(TAG, "SNTP started (TZ=CST-8), will sync after WiFi gets IP");
}
