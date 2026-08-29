#include "face_recognition_112_v1_s16.hpp"  // FaceRecognition112V1S16：S16量化识别器
#include "face_recognition_tool.hpp"        // face_info_t 等工具类型
#include "dl_image.hpp"                     // 图像处理基础类型（与 who 文件保持一致）
#include "esp_partition.h"                  // ESP_PARTITION_TYPE_DATA / SUBTYPE_ANY
#include "app_msg.h"                        // face_db_* 声明 + FreeRTOS/队列头
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"                // 互斥量：xSemaphoreCreateMutex / Take / Give
#include "esp_log.h"
#include <vector>
#include <string.h>

static const char* FACE_DB_TAG = "face_db";

// 人脸识别器实例：由 face_db 模块独占持有（原 who_human_face_recognition.cpp 的 static recognizer 已迁出）
static FaceRecognition112V1S16* recognizer = NULL;

// 互斥量：串行化对人脸库的所有访问
//   - ai_task 调用 face_db_recognize() 做识别
//   - button_task 调用 face_db_enroll() / face_db_delete_all()
//   - 后续 main_ctrl 也会并发访问
// 同一把锁保证多线程/多任务下不会同时读写识别器内部状态
static SemaphoreHandle_t face_db_mutex = NULL;

extern "C" {

esp_err_t face_db_init(void)
{
    if (recognizer != NULL)
    {
        // 已初始化则跳过，避免重复 new / 重复从 Flash 加载
        return ESP_OK;
    }

    recognizer = new FaceRecognition112V1S16();
    if (recognizer == NULL)
    {
        ESP_LOGE(FACE_DB_TAG, "创建人脸识别器失败（内存不足？）");
        return ESP_ERR_NO_MEM;
    }

    // 挂载 Flash 上的 "storage" 分区（对应 partitions.csv 中的标签）
    recognizer->set_partition(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");
    int enrolled_num = recognizer->set_ids_from_flash();
    ESP_LOGI(FACE_DB_TAG, "从Flash加载了 %d 个人脸ID", enrolled_num);

    face_db_mutex = xSemaphoreCreateMutex();
    if (face_db_mutex == NULL)
    {
        ESP_LOGE(FACE_DB_TAG, "创建 face_db 互斥量失败");
        return ESP_FAIL;
    }

    return ESP_OK;
}

int face_db_enroll(const uint16_t *frame, int h, int w,
                   const int *landmarks, int lmk_num, const char *name)
{
    if (recognizer == NULL || frame == NULL || name == NULL)
    {
        return -1;
    }

    // 还原 esp-who 期望的入参：shape = {高, 宽, 通道数(3)}，landmarks = 关键点向量
    std::vector<int> shape = {h, w, 3};
    std::vector<int> lmk(landmarks, landmarks + lmk_num);

    int id = -1;
    if (xSemaphoreTake(face_db_mutex, portMAX_DELAY) == pdTRUE)
    {
        // esp-who 的 enroll_id 形参是非 const uint16_t*；识别/注册只读帧数据不改写，
        // 故用 const_cast 桥接，保持本模块对外接口的 const 正确性
        id = recognizer->enroll_id(const_cast<uint16_t*>(frame), shape, lmk, name, true);
        xSemaphoreGive(face_db_mutex);
    }
    return id;
}

int face_db_recognize(const uint16_t *frame, int h, int w,
                      const int *landmarks, int lmk_num,
                      int *out_id, float *out_sim, char *out_name, int name_len)
{
    if (recognizer == NULL || frame == NULL)
    {
        return -1;
    }

    std::vector<int> shape = {h, w, 3};
    std::vector<int> lmk(landmarks, landmarks + lmk_num);

    face_info_t result;
    if (xSemaphoreTake(face_db_mutex, portMAX_DELAY) == pdTRUE)
    {
        // esp-who 的 recognize 形参也是非 const uint16_t*，同样用 const_cast 桥接
        result = recognizer->recognize(const_cast<uint16_t*>(frame), shape, lmk);
        xSemaphoreGive(face_db_mutex);
    }
    else
    {
        result.id = -1;
        result.similarity = 0.0f;
        result.name.clear();
    }

    if (out_id != NULL)
    {
        *out_id = result.id;
    }
    if (out_sim != NULL)
    {
        *out_sim = result.similarity;
    }
    if (out_name != NULL && name_len > 0)
    {
        // face_info_t::name 是 std::string，拷出时用 .c_str()
        strncpy(out_name, result.name.c_str(), (size_t)(name_len - 1));
        out_name[name_len - 1] = '\0';
    }
    return result.id;
}

int face_db_delete_all(void)
{
    if (recognizer == NULL)
    {
        return 0;
    }

    int deleted = 0;
    if (xSemaphoreTake(face_db_mutex, portMAX_DELAY) == pdTRUE)
    {
        // 获取全部已注册人脸 → 逐个删除（不立即写盘）→ 最后统一写入 Flash
        std::vector<face_info_t> ids = recognizer->get_enrolled_ids();
        for (auto& info : ids)
        {
            recognizer->delete_id(info.id, false);
        }
        recognizer->write_ids_to_flash();
        deleted = (int)ids.size();
        xSemaphoreGive(face_db_mutex);
    }
    ESP_LOGI(FACE_DB_TAG, "已清空 %d 个人脸数据并更新Flash", deleted);
    return deleted;
}

int face_db_count(void)
{
    if (recognizer == NULL)
    {
        return 0;
    }

    int n = 0;
    if (xSemaphoreTake(face_db_mutex, portMAX_DELAY) == pdTRUE)
    {
        n = recognizer->get_enrolled_id_num();
        xSemaphoreGive(face_db_mutex);
    }
    return n;
}

}  // extern "C"
