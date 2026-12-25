#pragma once

#include <stdint.h>
#include "esp_err.h"

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A detection, in the detector's own input coordinate space (DET_WIDTH x DET_HEIGHT). */
typedef struct {
    int x1;
    int y1;
    int x2;
    int y2;
    float score;
} det_box_t;

/*
 * Supplies the detector with its next image: DET_WIDTH x DET_HEIGHT little-endian
 * RGB565. Called on the detector's own task whenever it is ready for more, and
 * blocks until there is a frame.
 *
 * Pulling rather than being pushed to is what keeps detection out of the video
 * path: the work of producing the image happens on the detector's core, at the
 * detector's pace, and a slow inference simply asks less often.
 */
typedef void (*det_fill_fn)(uint16_t *rgb565);

/*
 * A detector consumes downscaled RGB565 frames and produces boxes.
 *
 * It deliberately knows nothing about the pixel format the encoder wants, or
 * about drawing: the video task reads boxes back and renders them itself, so
 * swapping the model never touches pixel-layout code.
 */
typedef struct {
    /* Bring up the model and its task, which calls `fill` for every image it
     * looks at. Returns ESP_OK when boxes will follow. */
    esp_err_t (*start)(det_fill_fn fill);

    /* Copy the most recent boxes into out. Returns how many were copied. */
    int (*get_boxes)(det_box_t *out, int max);
} detector_iface_t;

/* The pedestrian detector (esp-dl Pico s8 v1). */
extern const detector_iface_t detector_pedestrian;

#ifdef __cplusplus
}
#endif
