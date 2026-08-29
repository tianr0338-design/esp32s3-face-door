#pragma once

/**
 * @brief 启动 SNTP 网络校时（中国时区 CST-8）。
 *
 * 非阻塞：仅初始化 SNTP 并后台轮询，不等待校时完成即返回。
 * 校时成功后 time() 即返回真实时间，主界面顶部时钟与底部页脚会自动
 * 从 "--:--" / "---- -- --" 翻成正确的走动时间。
 *
 * 依赖：必须在 WiFi 拿到 IP 之后调用（本工程在 main.c 启动 wifi_task 后调用），
 *       否则 SNTP 会在网络就绪后自行重试完成同步。
 */
void time_sync_init(void);
