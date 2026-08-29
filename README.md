# ESP32-S3 人脸识别门禁终端

基于 **ESP32-S3 双核 MCU** 与 **esp-who** 框架的本地人脸识别门禁终端。设备端完成实时人脸检测 / 识别，并通过 WiFi + MQTT（巴法云）实现识别结果**上行上报**与手机端**下行指令**（远程注册 / 识别 / 清空），同时接入 SNTP 在线校时，在 LVGL 界面上呈现实时画面、网络状态与走时。

## 功能特性

- **本地实时人脸识别**：基于 esp-face，使用 MSR01 人脸检测 + MNP01 关键点检测 + FaceRecognition112V1S16 识别器。
- **双通道注册人脸**：物理按键触发注册，手机通过 MQTT 下发指令亦可远程注册，二者复用同一处理分支。
- **MQTT 上行上报**：识别结果 / 陌生人告警发布到上报主题；main_ctrl 做状态去重，**仅在「无脸→陌生人→已注册人」状态切换时上报**，避免每帧刷屏。
- **MQTT 下行指令**：设备订阅指令主题，接收 `register` / `recognize` / `delete_all` 并触发本地动作。
- **SNTP 在线校时**：联网后通过 NTP 同步系统时间（北京时间 UTC+8，阿里云 NTP 主备），页脚时钟校时前显示占位、校时后自动翻为实时。
- **LVGL 状态界面**：实时画面 + WiFi/MQTT 连接状态指示 + 页脚走时。
- **双核 FreeRTOS**：关键任务通过 `xTaskCreatePinnedToCore` 绑核，识别 / 显示重活与采集 / 联网 / 控制分流到不同核心。

## 硬件平台

| 部件 | 型号 / 说明 |
|------|-------------|
| 主控 | ESP32-S3（双核 Xtensa LX7） |
| 摄像头 | OV2640（DVP 8bit 并行） |
| 显示屏 | SPI LCD 480×320 |
| 上电控制 | PCA9557（I2C IO 扩展，给摄像头上电） |
| 音频 | ES8311 + I2S（提示音，预留） |

## 软件架构

### 双核任务分工

- **CPU0（识别 / 显示重活）**：人脸识别 AI 推理、LVGL 渲染。
- **CPU1（采集 / 联网 / 控制）**：摄像头采集、WiFi、MQTT、按键控制、结果扇出。

### 通信模型

- **帧管道（who 私有，深度 1）**：`camera → xQueueAIFrame → ai → xQueueLCDFrame → lcd`。配合摄像头 `grab_mode = WHEN_EMPTY`（仅队列空时采帧），避免帧在 PSRAM 中堆积挤爆内存。
- **事件总线（app_msg 5 队列）**：`result_q / gui_q / audio_q / mqtt_out_q / cmd_q`。`main_ctrl_task` 消费 `result_q`，将识别结果统一扇出到 GUI / 音频 / MQTT。
- **同步保护**：`button_mutex` 互斥锁保护物理按键事件与远程下发指令共用的事件变量，二者互不打架。

### 关键模块

| 文件 | 职责 |
|------|------|
| `main/main.c` | 启动器：硬件依赖链初始化 + 起各 FreeRTOS 任务 |
| `main/who_human_face_recognition.cpp` | 人脸识别应用：任务创建、帧管道、识别主循环 |
| `main/main_ctrl.c` | 结果中枢：消费 `result_q`，扇出 GUI / 音频 / MQTT |
| `main/mqtt_task.c` | MQTT 上云（巴法云）+ 下行指令解析 |
| `main/gui_task.c` | LVGL 界面：画面 / 网络状态 / 时钟 |
| `main/time_sync.c` | SNTP 校时 |
| `main/wifi_config.c` | WiFi STA + 事件组门控（联网后才放行 MQTT） |
| `main/face_db.cpp` | 人脸特征库（落 esp-who storage 分区） |
| `main/app_msg.c` / `app_msg.h` | 跨任务队列与消息结构体定义 |

## 编译与烧录

依赖 **ESP-IDF v5.x**（含 esp-who 组件）：

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

`sdkconfig.defaults` 已预置 SNTP 等必要配置项，常规使用无需手工 `menuconfig`。

## Flash 分区（partitions.csv）

| 分区 | 类型 | 用途 |
|------|------|------|
| `nvs` | data/nvs | WiFi 配网信息等系统参数 |
| `phy_init` | data/phy | PHY 校准 |
| `factory` | app/factory | 固件 |
| `vfs` | data/fat | FAT 文件系统 |
| `storage` | data/spiffs | 人脸特征库（esp-who storage） |

## MQTT 配置（巴法云 Bemfa）

- **Broker**：`mqtt://bemfa.com:9501`
- **鉴权**：`client_id`（私钥，见 `mqtt_task.c` 的 `MQTT_CLIENT_ID`）
- **上报主题**：`JQGnJEmHk002`（设备 publish 识别 / 告警结果）
- **指令主题**：`MNhHux3wH001`（设备 subscribe，接收下行指令）

下行指令格式：

| 指令 | 作用 |
|------|------|
| `register:名字` | 远程注册当前人脸，命名为「名字」 |
| `recognize` | 触发一次识别并回报结果 |
| `delete_all` | 清空本地人脸库 |

> **安全提示**：`mqtt_task.c` 中的 `MQTT_CLIENT_ID` 为示例私钥，正式部署前请替换为你在巴法云申请的个人私钥。

## 已知问题与修复记录

- **屏冻**：LVGL draw buffer 由 PSRAM 改为内部 DMA-capable 内存（`disp_cfg.flags = { .buff_dma = true, .buff_spiram = false }`），根治识别峰值挤掉 SPI flush 私有缓冲导致的连续屏冻。
- **MQTT 上报风暴**：`main_ctrl` 引入 `s_last_mqtt_state` 状态去重 + `mqtt_task` 取消对上报主题的自订阅（改为只订阅独立指令主题），修复每帧刷屏与回声翻倍。

## License

个人学习 / 练手项目，代码仅供交流参考。
