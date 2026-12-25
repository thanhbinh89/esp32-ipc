#include "sdkconfig.h"
#include "esp_err.h"

#include "app_config.h"
#include "detector.h"

#if CONFIG_APP_ENABLE_AI

#include <string.h>
#include <new>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "pedestrian_detect.hpp"
#include "dl_image_define.hpp"

static const char *TAG = "ped_detect";

static SemaphoreHandle_t s_box_mutex = NULL;
static det_box_t s_boxes[DET_MAX_BOX];
static int s_box_count = 0;

/* Constructed in start(), not statically: the esp-dl model claims internal RAM on
 * construction, and a file-scope instance would do that from a global constructor
 * — before app_main and before other components' constructors (esp_hosted
 * allocates its DMA mempool from one), leaving them to fail at boot. */
static PedestrianDetect *s_detect = NULL;
static uint16_t *s_input = NULL;
static det_fill_fn s_fill = NULL;

static void store_results(const std::list<dl::detect::result_t> &results) {
    int n = 0;
    xSemaphoreTake(s_box_mutex, portMAX_DELAY);
    for (const auto &res : results) {
        if (n >= DET_MAX_BOX) {
            break;
        }
        if (res.box.size() < 4) {
            continue;
        }

        s_boxes[n].x1 = res.box[0];
        s_boxes[n].y1 = res.box[1];
        s_boxes[n].x2 = res.box[2];
        s_boxes[n].y2 = res.box[3];
        s_boxes[n].score = res.score;
        n++;
    }
    s_box_count = n;
    xSemaphoreGive(s_box_mutex);

    ESP_LOGD(TAG, "pedestrians: %d", n);
    for (int i = 0; i < n; i++) {
        ESP_LOGD(TAG, "[%d] (%d,%d)-(%d,%d) score=%.2f", i,
                 s_boxes[i].x1, s_boxes[i].y1, s_boxes[i].x2, s_boxes[i].y2, s_boxes[i].score);
    }
}

static void detect_task(void *arg) {
    ESP_LOGI(TAG, "pedestrian detection task started");

    int64_t acc_us = 0;
    int acc_n = 0;

    dl::image::img_t img;
    img.data = s_input;
    img.width = DET_WIDTH;
    img.height = DET_HEIGHT;
    img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565;

    while (true) {
        s_fill(s_input);

        int64_t t0 = esp_timer_get_time();
        store_results(s_detect->run(img));
        int64_t t1 = esp_timer_get_time();

        /* Averaged over a window rather than logged per frame: this is the number
         * to watch when changing the feed resolution or the esp-dl preprocessor
         * caps, and a per-inference line would drown the rest of the log. */
        acc_us += t1 - t0;
        if (++acc_n == DET_TIMING_WINDOW) {
            ESP_LOGI(TAG, "inference avg %.1f ms over %d frames",
                     acc_us / (1000.0 * DET_TIMING_WINDOW), DET_TIMING_WINDOW);
            acc_us = 0;
            acc_n = 0;
        }

        /* Yield one tick even though s_fill() above can block. If a frame is
         * always ready by the time we ask, this task never leaves the CPU and
         * IDLE1 stops feeding the task watchdog. At 1 ms a tick against a
         * ~100 ms inference the cost is noise. */
        vTaskDelay(1);
    }
}

static esp_err_t ped_start(det_fill_fn fill) {
    s_fill = fill;
    s_input = (uint16_t *)heap_caps_malloc(DET_WIDTH * DET_HEIGHT * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!s_input) {
        ESP_LOGE(TAG, "Input image alloc failed");
        return ESP_ERR_NO_MEM;
    }

    s_box_mutex = xSemaphoreCreateMutex();
    if (!s_box_mutex) {
        ESP_LOGE(TAG, "Mutex alloc failed");
        return ESP_ERR_NO_MEM;
    }

    s_detect = new (std::nothrow) PedestrianDetect();
    if (!s_detect) {
        ESP_LOGE(TAG, "Detector alloc failed");
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(detect_task, "detect", TASK_DETECT_STACK_SIZE, NULL,
                               TASK_PRIO_DETECT, NULL, TASK_CORE_DETECT) != pdPASS) {
        ESP_LOGE(TAG, "Detect task create failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static int ped_get_boxes(det_box_t *out, int max) {
    if (!s_box_mutex) {
        return 0;
    }
    xSemaphoreTake(s_box_mutex, portMAX_DELAY);
    int n = s_box_count < max ? s_box_count : max;
    memcpy(out, s_boxes, n * sizeof(det_box_t));
    xSemaphoreGive(s_box_mutex);
    return n;
}

const detector_iface_t detector_pedestrian = {
    .start = ped_start,
    .get_boxes = ped_get_boxes,
};

#else /* !CONFIG_APP_ENABLE_AI: a detector that never finds anything, so callers
       * need no conditional compilation of their own. */

static esp_err_t ped_start(det_fill_fn fill) { (void)fill; return ESP_ERR_NOT_SUPPORTED; }
static int ped_get_boxes(det_box_t *out, int max) { (void)out; (void)max; return 0; }

const detector_iface_t detector_pedestrian = {
    .start = ped_start,
    .get_boxes = ped_get_boxes,
};

#endif /* CONFIG_APP_ENABLE_AI */
