#include <string.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "hal_video_init.h"
#include "detector.h"
#include "hal_h264_encoder.h"
#include "hal_video_capture.h"
#include "osd.h"
#include "task_video.h"
#include "webrtc_api.h"
#include "yuv_sample.h"

static const char *TAG = "video";

/* Detections come back in DET_* space; scale up to full frame for the overlay.
 * The factors must also be even: yuv420_sample_rgb565() steps through the frame
 * in whole pixel pairs and whole U/V row pairs. */
#define OSD_SCALE_X (CAM_WIDTH / DET_WIDTH)
#define OSD_SCALE_Y (CAM_HEIGHT / DET_HEIGHT)
static_assert(CAM_WIDTH % DET_WIDTH == 0 && OSD_SCALE_X % 2 == 0, "x scale must be exact and even");
static_assert(CAM_HEIGHT % DET_HEIGHT == 0 && OSD_SCALE_Y % 2 == 0, "y scale must be exact and even");

typedef struct {
    hal_vcap_t cap;
    hal_h264_t enc;
    QueueHandle_t cap_queue;
    const detector_iface_t *det;

    /* One-slot handover of a frame from the capture task to the detector. The flag
     * is what keeps a busy detector from sitting on a capture buffer: it is raised
     * only while the detector is waiting on the queue. */
    QueueHandle_t det_queue;
    volatile bool det_wants_frame;
    volatile TickType_t det_waiting_since;

    uint32_t stat_cap;
    uint32_t stat_cap_drop;
    uint32_t stat_cap_pace;
    uint32_t stat_loop;
    uint32_t stat_enc;
    uint32_t stat_send_ok;
    uint32_t stat_send_fail;
    uint32_t stat_bytes;

    /* Per-stage cost of the encode loop, summed over the reporting window.
     * The loop is fully serial, so these add up to the frame interval and show
     * directly which stage caps the frame rate.
     *
     * us_wait is the odd one out and the most useful: it is time spent blocked in
     * xQueueReceive with no frame to work on. A large us_wait means the camera is
     * the limit and this task is idle; a small us_wait with a large total means
     * this task is the limit. Without it the two are indistinguishable, because
     * every stage is measured in wall-clock and therefore also charges whatever
     * preempted the task mid-stage.
     *
     * us_osd is not part of the loop. The capture task draws while the encoder is
     * busy with the frame before. */
    int64_t us_wait;
    int64_t us_osd;
    int64_t us_enc;
    int64_t us_send;
} video_ctx_t;

static video_ctx_t s_ctx;

/* True for the frames that keep the pipeline at H264_TARGET_FPS, false for the
 * ones the sensor produces in between — see VIDEO_FRAME_INTERVAL_US. */
static bool on_frame_grid(void) {
    static int64_t next_us;

    int64_t now = esp_timer_get_time();
    if (now < next_us) {
        return false;
    }

    next_us += VIDEO_FRAME_INTERVAL_US;
    if (next_us <= now) {
        /* More than a whole interval late: a slow encode, or the first frame.
         * Restart the grid from here instead of letting the accumulated deficit
         * pass a burst of frames straight through. */
        next_us = now + VIDEO_FRAME_INTERVAL_US;
    }
    return true;
}

/* Dispose of a frame the encoder is not going to get: to the detector if it is
 * waiting for one, otherwise straight back to the driver. */
static void spare_frame(const hal_vcap_frame_t *frame) {
    if (s_ctx.det_wants_frame) {
        s_ctx.det_wants_frame = false;
        xQueueSend(s_ctx.det_queue, frame, 0);
    } else {
        hal_vcap_release(&s_ctx.cap, frame);
    }
}

/* True when the detector has gone DET_MAX_WAIT_MS without a spare frame. */
static bool detector_is_starved(void) {
    return s_ctx.det_wants_frame &&
           xTaskGetTickCount() - s_ctx.det_waiting_since > pdMS_TO_TICKS(DET_MAX_WAIT_MS);
}

/* Draw the latest boxes, then publish only the rows the OSD actually wrote. */
static void overlay_boxes(const hal_vcap_frame_t *frame) {
    det_box_t boxes[DET_MAX_BOX];
    int n = s_ctx.det->get_boxes(boxes, DET_MAX_BOX);

    osd_dirty_t dirty;
    osd_draw_boxes_yuv420(frame->data, CAM_WIDTH, CAM_HEIGHT, boxes, n,
                          OSD_SCALE_X, OSD_SCALE_Y, &dirty);

    for (int i = 0; i < dirty.count; i++) {
        hal_vcap_publish_rows(&s_ctx.cap, frame, dirty.range[i].first, dirty.range[i].last);
    }
}

/*
 * Drain the capture device as fast as it produces frames, handing descriptors —
 * never pixels — to the encode task. Keeping this separate means a slow encode
 * never backs up the driver's own ring.
 */
static void video_capture_task(void *arg) {
    ESP_LOGI(TAG, "video_capture_task started");

    while (true) {
        hal_vcap_frame_t frame;
        if (hal_vcap_acquire(&s_ctx.cap, &frame) != ESP_OK) {
            /* A stalled DQBUF already cost VIDEO_DQBUF_TIMEOUT_MS, but a failure
             * that returns instantly would spin this task and starve the stats
             * task that reports it. Pace the retry either way. */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* Drop before the queue, not inside the encode task, so nothing downstream
         * spends anything on a frame that was never going to be sent.
         *
         * Dropped frames are what the detector runs on. It needs no particular
         * frame, these cost the stream nothing, and no boxes have been drawn on
         * them yet. Taking one the stream did want is the fallback for a camera too
         * slow to leave any over. */
        if (!on_frame_grid() || detector_is_starved()) {
            s_ctx.stat_cap_pace++;
            spare_frame(&frame);
            continue;
        }
        s_ctx.stat_cap++;

        /* Encode is behind: drop this frame. Checked before drawing, so that a frame
         * the detector gets never has boxes on it. This task is the queue's only
         * producer, so the space cannot go away in between. */
        if (uxQueueSpacesAvailable(s_ctx.cap_queue) == 0) {
            s_ctx.stat_cap_drop++;
            spare_frame(&frame);
            continue;
        }

        /* Draw here rather than in the encode task: the encoder is still busy with
         * the previous frame, so this overlaps with it instead of adding to the one
         * stage that has no time to spare. */
        int64_t t0 = esp_timer_get_time();
        overlay_boxes(&frame);
        s_ctx.us_osd += esp_timer_get_time() - t0;
        xQueueSend(s_ctx.cap_queue, &frame, 0);
    }
}

/* det_fill_fn: runs on the detector's task, not in the video path. */
static void fill_detector_input(uint16_t *rgb565) {
    hal_vcap_frame_t frame;
    s_ctx.det_waiting_since = xTaskGetTickCount();
    s_ctx.det_wants_frame = true;
    xQueueReceive(s_ctx.det_queue, &frame, portMAX_DELAY);

    yuv420_sample_rgb565(frame.data, CAM_WIDTH, CAM_HEIGHT, rgb565, DET_WIDTH, DET_HEIGHT);
    hal_vcap_release(&s_ctx.cap, &frame);
}

/* H.264-encode each frame and push it to the peer. Nothing else belongs in this loop:
 * at 1080p the encoder needs nearly the whole frame interval -- see H264_TARGET_FPS. */
static void video_encode_task(void *arg) {
    ESP_LOGI(TAG, "video_encode_task started");

    while (true) {
        hal_vcap_frame_t frame;
        int64_t tw = esp_timer_get_time();
        if (xQueueReceive(s_ctx.cap_queue, &frame, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        int64_t t0 = esp_timer_get_time();
        s_ctx.stat_loop++;
        s_ctx.us_wait += t0 - tw;

        if (webrtc_take_keyframe_request()) {
            ESP_LOGI(TAG, "keyframe requested");
            hal_h264_force_idr(&s_ctx.enc);
        }

        hal_h264_bitstream_t bits;
        esp_err_t encoded = hal_h264_encode(&s_ctx.enc, frame.data, frame.bytesused, &bits);
        int64_t t1 = esp_timer_get_time();

        /* Hand the capture buffer back here, not at the end of the loop.
         * hal_h264_encode() dequeues its input slot before returning, so the
         * encoder has finished reading the frame and nothing below touches it.
         * Holding it across the send would keep it out of the driver's hands for
         * the whole packetise-and-transmit stage -- see CAP_BUF_COUNT for why the
         * driver running out of buffers costs whole frames rather than latency. */
        hal_vcap_release(&s_ctx.cap, &frame);

        if (encoded == ESP_OK) {
            s_ctx.stat_enc++;
            s_ctx.stat_bytes += bits.bytesused;

            int sent = webrtc_send_video(bits.data, bits.bytesused);
            if (sent > 0) {
                s_ctx.stat_send_ok++;
            } else if (sent < 0) {
                s_ctx.stat_send_fail++;
            }
            hal_h264_release(&s_ctx.enc, &bits);

            s_ctx.us_send += esp_timer_get_time() - t1;
        }
        s_ctx.us_enc += t1 - t0;
    }
}

static void log_stats(int64_t *last_us) {
    int64_t now_us = esp_timer_get_time();
    uint32_t elapsed_ms = (uint32_t)((now_us - *last_us) / 1000);
    if (elapsed_ms == 0) {
        return;
    }

    /* Per-loop, not per-encoded-frame: every stage below is accumulated once per
     * iteration, so dividing by the number of *successful* encodes inflated all of
     * them whenever hal_h264_encode() failed. enc= is printed alongside cap= so a
     * gap between the two is still visible. */
    uint32_t n = s_ctx.stat_loop ? s_ctx.stat_loop : 1;
    ESP_LOGI(TAG, "%ums: cap=%u pace_drop=%u cap_drop=%u enc=%u send_ok=%u send_fail=%u bitrate=%ukbps q_cap=%u dma_ram=%u/%u",
             elapsed_ms, s_ctx.stat_cap, s_ctx.stat_cap_pace, s_ctx.stat_cap_drop, s_ctx.stat_enc,
             s_ctx.stat_send_ok, s_ctx.stat_send_fail,
             (unsigned)((s_ctx.stat_bytes * 8ULL) / elapsed_ms),
             (unsigned)uxQueueMessagesWaiting(s_ctx.cap_queue),
             /* free / largest contiguous block: the network stack and the crypto
              * hardware compete for this, and both fail quietly when it runs out. */
             (unsigned)heap_caps_get_free_size(DMA_RAM_CAPS),
             (unsigned)heap_caps_get_largest_free_block(DMA_RAM_CAPS));
    ESP_LOGI(TAG, "  per frame: wait=%.1fms enc=%.1fms send=%.1fms busy=%.1fms (osd=%.1fms, in parallel)",
             s_ctx.us_wait / (1000.0 * n), s_ctx.us_enc / (1000.0 * n),
             s_ctx.us_send / (1000.0 * n),
             (s_ctx.us_enc + s_ctx.us_send) / (1000.0 * n), s_ctx.us_osd / (1000.0 * n));

    s_ctx.stat_cap = 0;
    s_ctx.stat_cap_drop = 0;
    s_ctx.stat_cap_pace = 0;
    s_ctx.stat_loop = 0;
    s_ctx.stat_enc = 0;
    s_ctx.stat_send_ok = 0;
    s_ctx.stat_send_fail = 0;
    s_ctx.stat_bytes = 0;
    s_ctx.us_wait = 0;
    s_ctx.us_osd = 0;
    s_ctx.us_enc = 0;
    s_ctx.us_send = 0;
    *last_us = now_us;
}

void task_video(void *arg) {
    ESP_LOGI(TAG, "task_video started");

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.det = &detector_pedestrian;

    ESP_ERROR_CHECK(hal_video_init());
    ESP_ERROR_CHECK(hal_vcap_open(&s_ctx.cap, CAM_WIDTH, CAM_HEIGHT));

    hal_h264_cfg_t enc_cfg = {
        .width = CAM_WIDTH,
        .height = CAM_HEIGHT,
        .i_period = H264_I_PERIOD,
        .bitrate = H264_BITRATE,
        .min_qp = H264_MIN_QP,
        .max_qp = H264_MAX_QP,
    };
    ESP_ERROR_CHECK(hal_h264_open(&s_ctx.enc, &enc_cfg));

    ESP_ERROR_CHECK(hal_h264_start(&s_ctx.enc));
    ESP_ERROR_CHECK(hal_vcap_start(&s_ctx.cap));

    s_ctx.cap_queue = xQueueCreate(VIDEO_QUEUE_LEN, sizeof(hal_vcap_frame_t));
    s_ctx.det_queue = xQueueCreate(1, sizeof(hal_vcap_frame_t));
    assert(s_ctx.cap_queue && s_ctx.det_queue);

    /* A failure here is not fatal: video keeps streaming. */
    if (s_ctx.det->start(fill_detector_input) != ESP_OK) {
        ESP_LOGW(TAG, "detector unavailable; streaming without detection");
    }
    ESP_LOGI(TAG, "DMA RAM after detector      : free %6u, largest block %6u",
             (unsigned)heap_caps_get_free_size(DMA_RAM_CAPS),
             (unsigned)heap_caps_get_largest_free_block(DMA_RAM_CAPS));

    xTaskCreatePinnedToCore(video_capture_task, "video_cap", TASK_CAPTURE_STACK_SIZE, NULL,
                            TASK_PRIO_VIDEO_CAP, NULL, TASK_CORE_VIDEO);
    xTaskCreatePinnedToCore(video_encode_task, "video_enc", TASK_ENCODE_STACK_SIZE, NULL,
                            TASK_PRIO_VIDEO_ENC, NULL, TASK_CORE_VIDEO);

    /* Setup is done; all this task does from here is print stats once a second,
     * so it must not outrank the tasks doing the work. */
    vTaskPrioritySet(NULL, TASK_PRIO_STATS);

    int64_t last_us = esp_timer_get_time();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        log_stats(&last_us);
    }
}
