#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Camera capture + H.264 encode. Opens the MIPI-CSI capture and hardware encoder
 * devices, starts the detector and its own capture/encode sub-tasks, then stays
 * on as a 1 Hz statistics logger.
 *
 * The sensor's 30 fps are paced to H264_TARGET_FPS. A frame that is kept has the
 * latest detection boxes burned in, is H.264-encoded and pushed to the peer; one
 * that is dropped goes to the detector instead, when it is ready for one.
 *
 * Must be started after networking has an IP.
 */
void task_video(void *arg);

#ifdef __cplusplus
}
#endif
