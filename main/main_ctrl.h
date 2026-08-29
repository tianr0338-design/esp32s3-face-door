#pragma once

/* main_ctrl：系统中枢任务
 * - 消费 result_q（face_task 识别结果）与 cmd_q（voice / button 命令）
 * - 把识别结果统一扇出到 gui_q / audio_q / mqtt_out_q，由对应 task 消费
 * - 由 main.c 在 app_msg_init + face_db_init 之后调用启动
 */
void main_ctrl_start(void);
