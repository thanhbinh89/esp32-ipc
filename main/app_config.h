#pragma once

/*
 * Every tunable in the application lives here, so a change of resolution, bitrate
 * or scheduling can be reasoned about in one place instead of being hunted across
 * task headers.
 */

#include "sdkconfig.h"
#include "libpeer_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The internal RAM worth watching: what DMA can reach.
 *
 * MALLOC_CAP_INTERNAL on its own also counts ~38 KB of RTC RAM and TCM, which
 * SDIO, AES and SHA cannot use. It still read 30 KB free while every AES operation
 * was failing for want of a descriptor.
 */
#define DMA_RAM_CAPS        (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)

/*
 * Otherwise malloc() never touches PSRAM, and the detector's small allocations land in
 * the RAM above. With the Wi-Fi driver in there too, 12 bytes were left and the stream
 * hung. sdkconfig.defaults sets the option, but an sdkconfig that already exists keeps
 * its old value.
 */
#if CONFIG_APP_ENABLE_AI && !CONFIG_APP_NETIF_ETH && !CONFIG_SPIRAM_USE_MALLOC
#error "Detection next to Wi-Fi needs CONFIG_SPIRAM_USE_MALLOC=y (ESP PSRAM, SPI RAM access method); see README, Choosing the network"
#endif

/* ---------------------------------------------------------------- video ---- */

#define CAM_WIDTH           1920
#define CAM_HEIGHT          1080

/*
 * Capture buffers held by the V4L2 driver, and the depth of the queue that hands
 * their descriptors from the capture task to the encode task.
 *
 * The driver must always keep at least one buffer to DMA into. The application
 * can hold, at once: one in the capture task between DQBUF and handing it on,
 * VIDEO_QUEUE_LEN in the queue, one in the encode task and one in the detector.
 * Any fewer than + 4 lets the application own every buffer at the same time, which
 * is the steady state as soon as encode is slower than the sensor.
 *
 * Getting this wrong does not fail loudly. With
 * CONFIG_ESP_VIDEO_DISABLE_MIPI_CSI_DRIVER_BACKUP_BUFFER=y,
 * csi_video_on_get_new_trans() answers an empty queued list by pointing the DMA
 * at the buffer it just filled, and csi_video_on_trans_finished() then skips the
 * done-list insert because the two pointers match. The frame is dropped inside
 * the driver with no counter and no log -- cap_drop stays 0 while cap falls.
 *
 * Cost is CAM_WIDTH * CAM_HEIGHT * 1.5 = 3,110,400 B of PSRAM per buffer.
 */
#define VIDEO_QUEUE_LEN     1
#define CAP_BUF_COUNT       (VIDEO_QUEUE_LEN + 4)

/*
 * Bitstream buffers on the encoder's capture queue. One is enough, and a second
 * one buys nothing measurable.
 *
 * This driver is synchronous. VIDIOC_DQBUF is what triggers the encode at all
 * (esp_video.c notifies ESP_VIDEO_M2M_TRIGGER on the way in, and
 * esp_video_h264_device.c runs h264_video_m2m_process inline), and
 * esp_video_m2m_process() needs one queued element from each side only at that
 * instant. By then hal_h264_release() has already returned the previous buffer,
 * because the encode loop is straight-line code: encode, send, release, repeat.
 * So there is never a moment when the driver wants a buffer and the application
 * is holding the only one.
 *
 * It was 2 on the assumption that the encoder could start the next frame while
 * the previous one was being sent. It cannot, and the buffers are not cheap:
 * esp_video sizes an H.264 capture buffer as width * height * bpp / 8 with bpp =
 * 8 and no sizeimage set (esp_video.c:2164), i.e. 2,073,600 B each -- to hold
 * frames that actually measure 15-100 KB. Dropping the second one returned ~2 MB
 * of PSRAM.
 *
 * What 2 did cover was a leaked buffer, if hal_h264_release()'s QBUF ever failed;
 * at 1 the next encode fails with "no valid buffer" instead. Both paths log.
 */
#define ENC_OUT_BUF_COUNT   1

/*
 * How long VIDIOC_DQBUF may wait before the HAL treats the stage as stalled.
 *
 * esp_video defaults this to portMAX_DELAY, which turns any hardware stall into a
 * silent permanent stop: the capture task blocks holding nothing, the encode task
 * blocks holding a capture buffer, and with CAP_BUF_COUNT buffers the driver then
 * has none left to fill. Nothing crashes and nothing is logged -- the stats line
 * just prints zeros forever.
 *
 * A frame legitimately takes up to a few sensor periods when the encoder is the
 * slower stage, so this only has to be well clear of that; it is a stall detector,
 * not a deadline.
 */
#define VIDEO_DQBUF_TIMEOUT_MS 1000

/*
 * H264_I_PERIOD is not a free choice, for two reasons that both come from the
 * esp_video driver rather than from H.264:
 *
 * 1. The driver passes this one value as BOTH the GOP length and the assumed
 *    frame rate (`.gop = h264_video->gop, .fps = h264_video->gop`), so it also
 *    sets how the rate controller divides H264_BITRATE across a second. Setting
 *    it far above the rate we really deliver starves every frame of bits; far
 *    below, and frames overshoot the link.
 * 2. It is the *only* way to get an IDR. The driver implements no
 *    FORCE_KEY_FRAME control, and it reads `gop` only when it builds the encoder
 *    at STREAMON, so it cannot be nudged at runtime either. A joining browser
 *    therefore waits up to one period for its first decodable frame.
 *
 * 25 is the most this chip sustains at 1080p with the detector running, and PSRAM
 * bandwidth is what sets it. The encoder takes 32.7 ms per frame with the memory
 * to itself, 37.2 ms while the camera writes to it and 39.2 ms with inference on
 * top, against a 40 ms frame interval. Falling short is graceful: the encode task
 * drops frames, and RTP timestamps come from the clock rather than from this
 * number (patches/sepfy__libpeer.patch), so the receiver's timeline stays right.
 *
 * QP bigger -> compress higher
 */
#define H264_TARGET_FPS     25
#define H264_I_PERIOD       H264_TARGET_FPS
#define H264_BITRATE        2000000
/* Back to the values chosen for picture quality. They were raised to 35/40 while
 * the capture side was un-paced and the encoder was being fed ~24 fps against a
 * 12 fps budget, i.e. to hold the bitrate down by force; VIDEO_FRAME_INTERVAL_US
 * fixes that at the source. MIN_QP is the real quality knob here -- H264_BITRATE
 * barely moves the picture by comparison. Raise them again only if the measured
 * bitrate overshoots with pacing in place. */
#define H264_MIN_QP         22
#define H264_MAX_QP         51

/*
 * Size of one bitstream buffer, i.e. the largest encoded frame the driver may hand back.
 *
 * A frame that does not fit stops the video for good: the encoder times out, its rate
 * control never hears about it, and the next attempt fails the same way until the board is
 * restarted. It happened once, on a start in a dark room. There the first picture is black,
 * the exposure then opens up in one step, and the second frame is a full picture of sensor
 * noise at the quality chosen for black: 580 KB as a rule, which a buffer of 640 KB only
 * just held.
 *
 * So this is the driver's own default, one byte per pixel, three and a half times the
 * largest frame seen. It costs PSRAM and nothing else.
 */
#define H264_MAX_FRAME_BYTES (CAM_WIDTH * CAM_HEIGHT)

/*
 * Frame interval the capture task resamples the sensor to, so the pipeline never
 * delivers more than H264_TARGET_FPS.
 *
 * Nothing else paces it: the rate that reaches the encoder is otherwise set by how
 * fast a buffer comes back round, which moves with load, not with any target. The
 * encoder's rate controller budgets H264_BITRATE across H264_TARGET_FPS frames, so
 * twice the frames is twice the bitrate (measured, when it ran free against a
 * 12 fps target: 2.4-6.3 Mbps instead of 1.5).
 */
#define VIDEO_FRAME_INTERVAL_US (1000000 / H264_TARGET_FPS)

/* ------------------------------------------------------------- detector ---- */

/*
 * RGB565 image the detector works on, sampled from the full frame on the
 * detector's core. The factors (8 across, 4 down) must be exact and even; see
 * yuv_sample.h. The image is not 16:9, and need not be: the model squashes
 * whatever it gets to 224x224, so columns beyond that are only extra work.
 */
#define DET_WIDTH           240
#define DET_HEIGHT          270
#define DET_MAX_BOX         5

/*
 * How long the detector waits for a frame the stream does not need before taking
 * one it does.
 *
 * Pacing 30 fps down to 25 leaves five spare frames a second, which is what the
 * detector runs on, plus any the encoder is too busy for. This is the backstop for
 * when there are none -- a camera that delivers no more than H264_TARGET_FPS --
 * and without it detection would simply stop, with nothing in the log to say so.
 */
#define DET_MAX_WAIT_MS     500

/* Inferences averaged per timing log line. At five inferences a second that is a
 * line every ~3 s: enough to compare settings without flooding the log. */
#define DET_TIMING_WINDOW   16

/* OSD marks: colour in YUV (red), stroke thickness and corner-arm length in luma
 * pixels. Detections are drawn as four corner brackets rather than a closed
 * rectangle, because a closed rectangle's side edges dirty every row of the box
 * and force a full-height cache write-back to publish a few bytes per row — on a
 * tall box that measured ~20 ms per frame. Corners dirty two thin bands instead. */
#define OSD_Y               76
#define OSD_U               84
#define OSD_V               255
#define OSD_THICKNESS       4
#define OSD_CORNER_LEN      48

/* ---------------------------------------------------------------- audio ---- */

/* One RTP packet of G.711, one byte per sample. Derived rather than hardcoded because
 * libpeer advances the RTP timestamp by exactly this much per packet. */
#define AUDIO_SAMPLE_RATE   8000
#define AUDIO_SAMPLES_PER_PACKET (CONFIG_AUDIO_DURATION * AUDIO_SAMPLE_RATE / 1000)

/* G.711 is defined at 8 kHz, and libpeer stamps PCMA timestamps at 8 kHz
 * unconditionally (rtp.c: CONFIG_AUDIO_DURATION * 8000 / 1000 per packet).
 * CONFIG_APP_AUDIO_SAMPLE_RATE can still be pointed elsewhere, which would
 * transpose the audio in both directions and skew every RTP timestamp with
 * nothing in the log to say so. */
#if CONFIG_APP_AUDIO_SAMPLE_RATE != AUDIO_SAMPLE_RATE
#error "CONFIG_APP_AUDIO_SAMPLE_RATE must be 8000: G.711/PCMA is an 8 kHz codec"
#endif

/*
 * The audio task handles one block of each direction at a time, a fraction of a packet. The
 * I2S driver's DMA buffers are of the same size: with any other, blocks come in fits and
 * starts, and after a pause playback resumes in the middle of a buffer that has gone out
 * already. Six of them ride out 50 ms without the task; how many are filled ahead of the
 * loudspeaker is delay, so only as many as it takes to be in time.
 */
#define AUDIO_BLOCK_MS      10
#define AUDIO_BLOCK_SAMPLES (AUDIO_BLOCK_MS * AUDIO_SAMPLE_RATE / 1000)
#define AUDIO_DMA_BLOCKS    6
#define AUDIO_LEAD_BLOCKS   2

/*
 * The voice from the far end. It starts out START_MS behind the network and settles where
 * the latest packet of each WINDOW_MS is still MARGIN_MS early; see playout.h. A gap is
 * covered by repeating the voice's last cycle, fading out over COVER_MS, and the voice
 * takes over again in BLEND_MS. Where it stays below QUIET, any sample can go unnoticed.
 */
#define AUDIO_PLAYOUT_START_MS   40
#define AUDIO_PLAYOUT_MARGIN_MS  10
#define AUDIO_PLAYOUT_WINDOW_MS  2000
#define AUDIO_PLAYOUT_GIVE_UP_MS 1000
#define AUDIO_PLAYOUT_COVER_MS   60
#define AUDIO_PLAYOUT_BLEND_MS   5
#define AUDIO_PLAYOUT_QUIET      300

/*
 * The microphone's clean-up, one packet at a time. The filter covers 140 ms of echo, a
 * living room; in simulated rooms 120 ms already let some through now and then. What it
 * leaves is pushed down by up to SUPPRESS_DB. The gain control aims for voices around -20
 * dBFS (LEVEL, on a scale of its own) and rises by RISE_DB per second at most: slower, and
 * the first words after a start are faint. Playback below SILENCE leaves no echo to speak of.
 */
#define AUDIO_ECHO_TAIL_PACKETS  7
#define AUDIO_ECHO_SUPPRESS_DB   (-50)
#define AUDIO_AGC_LEVEL          11000
#define AUDIO_AGC_RISE_DB        40
#define AUDIO_SILENCE            32

/* Packets that may wait for the clean-up while the peer task sends a large frame. */
#define AUDIO_VOICE_QUEUE_LEN    4

/* Power-on chime. Amplitude is a third of full scale: the tone is a pure sine,
 * which at full scale is far louder than the speech that follows it at the same
 * CONFIG_APP_AUDIO_VOLUME. The fade is applied to both ends of every note so the
 * PA never sees a step edge. */
#define AUDIO_TONE_AMPLITUDE   11000
#define AUDIO_TONE_FADE_MS     10

/* --------------------------------------------------------------- webrtc ---- */

/*
 * How long peer_connection_task() sleeps between iterations, before and after
 * the connection is up.
 *
 * These cannot be one number, because libpeer paces ICE by *iterations* of that
 * loop rather than by time: agent.c retransmits a STUN binding request every
 * AGENT_CONNCHECK_PERIOD (100) passes and abandons a candidate pair after
 * AGENT_CONNCHECK_MAX (1000). Slowing the loop rescales every ICE timeout with
 * it -- measured on target, a uniform 5 ms stretched the retransmit interval
 * from ~200 ms to ~600 ms and turned an 18 s connectivity check into a 54 s
 * failure ("select candidate pair failed local=3 remote=2 pairs=4"). So ICE
 * keeps the cadence it was written against.
 *
 * Once COMPLETED, no iteration counter is running any more and the loop is only
 * draining the media rings, where the deadlines are the 40 ms frame interval and
 * the 20 ms audio packet -- so a pass every 5 ms is still far more often than
 * anything needs.
 *
 * The original reason for backing off was that the loop held a lock across its
 * 1 ms select() and was timing out four video sends in five. That lock is gone
 * (webrtc_send() is lock-free now, see task_webrtc.cpp), so what is left is only
 * the wakeup cost. 1 ms has not been re-measured since; if this ever needs to be
 * tight for RTP pacing, it is safe to try, and send_fail= is no longer the signal
 * to watch because there is nothing left to fail.
 */
#define WEBRTC_PEER_ICE_LOOP_MS 1
#define WEBRTC_PEER_LOOP_MS     5

/*
 * WHIP publishing. SRS answers in 1.1 KB; its session address repeats the query of the
 * URL, secret included. The connect timeout spans ICE and the DTLS handshake, both of
 * which retransmit on a bad link. After a reset SRS refuses the stream name ("409
 * StreamBusy") until it gives up on the old session, 30 s; the longest wait between
 * attempts adds to that.
 */
#define WHIP_ANSWER_MAX         8192
#define WHIP_RESOURCE_MAX       512
#define WHIP_CONNECT_TIMEOUT_MS 15000
#define WHIP_RETRY_MAX_S        10

/* Without a WHIP server: the pause before the next attempt to reach the signaling server. */
#define SIGNALING_RETRY_MS      5000

/* ------------------------------------------------------------ scheduling ---- */

/* Where the stacks of the audio and stats tasks live: internal RAM is better spent on DMA
 * and the detector. Such a task must not write to flash (NVS included): the cache, and its
 * stack with it, is off meanwhile. The signaling task would do as well, but it does TLS,
 * and that has not been tried from a PSRAM stack. */
#define COLD_STACK_CAPS         MALLOC_CAP_SPIRAM

#define TASK_AUDIO_STACK_SIZE   5120
#define TASK_VOICE_STACK_SIZE   5120
#define TASK_VIDEO_STACK_SIZE   4096
#define TASK_WEBRTC_STACK_SIZE  5120    /* 2.8 KB used, checking the WHIP server's certificate */
#define TASK_CAPTURE_STACK_SIZE 4096
#define TASK_ENCODE_STACK_SIZE  4096
#define TASK_PEER_STACK_SIZE    8192
#define TASK_DETECT_STACK_SIZE  8192

/*
 * Priorities.
 *
 * Capture and encode come first, although their deadline is not the hardest,
 * because of what a delay costs. The encode task spends 39 of every 40 ms asleep,
 * waiting for hardware, and needs the CPU for under 2 ms per frame -- but it needs
 * it at once: until it runs, the encoder sits idle and the whole pipeline with it.
 * Below the peer task it waited out whatever RTP burst was in progress, 3.4 ms on
 * average and 48 ms per frame all told, which cost 25 fps -> 20. Above it, 0.06 ms.
 * The peer task gives up almost nothing in return.
 *
 * The peer loop is next: it drives ICE, the DTLS handshake and the RTP drain, and a
 * late RTP burst shows up at the far end as jitter. It outranks the signaling loop,
 * which only polls MQTT every 10 ms and has no deadline at all.
 *
 * Recording and playing has the only hard deadline, every 10 ms, and shares core 1 with the
 * detector, which has none. The unpinned system tasks (lwIP, esp_hosted) should win over
 * both. The microphone's clean-up takes 3 ms per packet but may wait for several packets, so
 * it comes after the peer task, on whose time its result goes out anyway.
 */
#define TASK_PRIO_PEER          6   /* peer loop */
#define TASK_PRIO_VIDEO_CAP     7
#define TASK_PRIO_VIDEO_ENC     7
#define TASK_PRIO_VIDEO_INIT    4   /* lowered to TASK_PRIO_STATS once set up */
#define TASK_PRIO_AUDIO         5   /* core 1 */
#define TASK_PRIO_VOICE         5
#define TASK_PRIO_DETECT        4   /* core 1 */
#define TASK_PRIO_WEBRTC        3   /* signaling loop */
#define TASK_PRIO_STATS         1

/*
 * Core 0 runs the video path, the network and the microphone's clean-up; core 1 runs the
 * detector, including the work of making its images, and the few instructions it takes to
 * keep the codec fed.
 *
 * Core 0 has room for it, because the expensive stages are hardware: with a 2 Mbps
 * stream going out it is still more than half idle. Even so, attaching a browser over
 * Wi-Fi once added ~70 ms per frame to the encode loop, while Ethernet showed
 * nothing. Two likely causes have been found and fixed since, though not yet
 * confirmed on a radio: the encode task ranked below the peer task (see above), and
 * DMA-capable RAM ran out, after which the peer task did little but print AES errors.
 *
 * Pinning is kept rather than leaving tasks unpinned because it is what makes the
 * per-stage timings in the 1 Hz stats line comparable between runs.
 */
#define TASK_CORE_VIDEO         0   /* capture, OSD, encode */
#define TASK_CORE_AUDIO         1
#define TASK_CORE_VOICE         0
#define TASK_CORE_WEBRTC        0   /* signaling only: prio 3, polls MQTT at 10 ms */
#define TASK_CORE_PEER          0   /* peer loop */
#define TASK_CORE_DETECT        1

#ifdef __cplusplus
}
#endif
