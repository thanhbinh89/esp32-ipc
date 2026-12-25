#include "playout.h"

#include <limits.h>
#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "g711.h"

#define BLOCK       AUDIO_BLOCK_SAMPLES
#define MS(ms)      ((ms) * AUDIO_SAMPLE_RATE / 1000)

#define RING        4096        /* samples, half a second; a power of two, timestamps wrap */
#define MISSING     INT16_MIN   /* no A-law code decodes to this */

#define SHORTEST    20          /* samples to drop at once, or to repeat: 400 Hz ... */
#define LONGEST     160         /* ... to 50 Hz, the range of a voice */
#define PAST        256         /* played samples kept for repeating; at least LONGEST + BLOCK */

static const char *TAG = "playout";

/* Between the peer task and the audio task, on different cores. Held for microseconds, or
 * for a millisecond when a gap begins. */
static SemaphoreHandle_t s_lock;

static int16_t *s_ring;         /* by timestamp */
static bool s_active;
static uint32_t s_next;         /* timestamp of the next sample to play */
static uint32_t s_end;          /* one past the newest sample received */
static int s_waiting;           /* samples covered since then, for want of anything newer */

static int s_least_early;       /* of the packets since the window began, how early the latest was */
static int s_window_blocks;
static int s_surplus;           /* samples to drop */
static int s_rest_blocks;       /* before the next drop */

static int16_t s_past[PAST];    /* what was played last, a circle */
static unsigned s_played;
static int16_t s_cycle[LONGEST];/* the last cycle of the voice, repeated over a gap */
static int s_cycle_len;
static int s_gap;               /* samples of the gap covered so far */
static int s_blend;             /* samples left in which the voice takes over again */

static unsigned s_lost;         /* samples, since the last report */

bool playout_init(void) {
    s_lock = xSemaphoreCreateMutex();
    s_ring = (int16_t *)heap_caps_malloc(RING * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    return s_lock && s_ring;
}

/* First packet, or the sender's clock jumped: begin anew at this one. */
static void restart(uint32_t timestamp) {
    for (int i = 0; i < RING; i++) {
        s_ring[i] = MISSING;
    }
    s_next = timestamp - MS(AUDIO_PLAYOUT_START_MS);
    s_end = timestamp;
    s_waiting = 0;
    s_lost = 0;
    s_least_early = INT_MAX;
    s_window_blocks = AUDIO_PLAYOUT_WINDOW_MS / AUDIO_BLOCK_MS;
    s_surplus = 0;
    s_active = true;
}

void playout_put(const uint8_t *alaw, size_t len, uint32_t timestamp) {
    if (!s_ring || len == 0 || len > RING / 2) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int early = (int32_t)(timestamp - s_next);
    if (!s_active || early < -RING || early + (int)len > RING) {
        restart(timestamp);
        early = MS(AUDIO_PLAYOUT_START_MS);
    } else if ((int32_t)(s_end - s_next) <= 0 && early > MS(AUDIO_PLAYOUT_START_MS)) {
        /* Everything played, and what comes next was lost: do not sit out its time too. */
        s_next = timestamp - MS(AUDIO_PLAYOUT_START_MS);
        early = MS(AUDIO_PLAYOUT_START_MS);
    }
    for (int i = early < 0 ? -early : 0; i < (int)len; i++) {
        s_ring[(timestamp + i) % RING] = g711a_decode(alaw[i]);
    }
    if ((int32_t)(timestamp + len - s_end) > 0) {
        s_end = timestamp + len;
    }
    if (early < s_least_early) {
        s_least_early = early;
    }

    xSemaphoreGive(s_lock);
}

/* How alike two stretches of one block are, -1 to 1. */
static float likeness(const int16_t *a, const int16_t *b) {
    float ab = 0, aa = 1, bb = 1;
    for (int i = 0; i < BLOCK; i++) {
        ab += (float)a[i] * b[i];
        aa += (float)a[i] * a[i];
        bb += (float)b[i] * b[i];
    }
    return ab / sqrtf(aa * bb);
}

/* The gap in the voice begins: find its last cycle. */
static void find_cycle(void) {
    int16_t past[LONGEST + BLOCK];
    for (int i = 0; i < LONGEST + BLOCK; i++) {
        past[i] = s_past[(s_played - (LONGEST + BLOCK) + i) % PAST];
    }
    float best = -1;
    for (int lag = SHORTEST; lag <= LONGEST; lag++) {
        float l = likeness(past + LONGEST, past + LONGEST - lag);
        if (l > best) {
            best = l;
            s_cycle_len = lag;
        }
    }
    memcpy(s_cycle, past + LONGEST + BLOCK - s_cycle_len, s_cycle_len * sizeof(int16_t));
}

/* The next sample over a gap: the last cycle of the voice again and again, fading out. */
static int16_t cover(void) {
    if (s_gap == 0) {
        find_cycle();
    }
    int left = MS(AUDIO_PLAYOUT_COVER_MS) - s_gap;
    int16_t pcm = left > 0 ? s_cycle[s_gap % s_cycle_len] * left / MS(AUDIO_PLAYOUT_COVER_MS) : 0;
    s_gap++;
    return pcm;
}

static int16_t play(int16_t pcm) {
    if (pcm == MISSING) {
        pcm = cover();
        s_blend = MS(AUDIO_PLAYOUT_BLEND_MS);
    } else if (s_blend > 0) {
        pcm = (cover() * s_blend + pcm * (MS(AUDIO_PLAYOUT_BLEND_MS) - s_blend)) / MS(AUDIO_PLAYOUT_BLEND_MS);
        s_blend--;
    } else {
        s_gap = 0;
    }
    s_past[s_played++ % PAST] = pcm;
    return pcm;
}

/*
 * Drop part of the surplus: find how far ahead the voice sounds the same, and cross over to
 * there in the course of this block. Returns the samples dropped, 0 if this is no place for
 * it: a gap ahead, or a sound without a cycle.
 */
static int shorten(int16_t *block) {
    int16_t ahead[BLOCK + LONGEST];
    int most = s_surplus < LONGEST ? s_surplus : LONGEST;
    if (most < SHORTEST || s_rest_blocks-- > 0) {
        return 0;
    }
    int loudest = 0;
    for (int i = 0; i < BLOCK + most; i++) {
        ahead[i] = s_ring[(s_next + i) % RING];
        if (ahead[i] == MISSING) {
            return 0;
        }
        loudest = ahead[i] > loudest ? ahead[i] : -ahead[i] > loudest ? -ahead[i] : loudest;
    }

    int drop = most;
    if (loudest > AUDIO_PLAYOUT_QUIET) {
        float best = 0.7f;
        drop = 0;
        for (int lag = SHORTEST; lag <= most; lag++) {
            float l = likeness(ahead, ahead + lag);
            if (l > best) {
                best = l;
                drop = lag;
            }
        }
        s_rest_blocks = 2;
    }
    for (int i = 0; drop && i < BLOCK; i++) {
        block[i] = (ahead[i] * (BLOCK - i) + ahead[i + drop] * i) / BLOCK;
    }
    return drop;
}

/* At the end of a window: is even the latest packet earlier than it need be? */
static void check_delay(void) {
    if (--s_window_blocks > 0) {
        return;
    }
    if (s_least_early != INT_MAX && s_least_early > MS(AUDIO_PLAYOUT_MARGIN_MS + AUDIO_BLOCK_MS)) {
        s_surplus = s_least_early - MS(AUDIO_PLAYOUT_MARGIN_MS);
    }
    if (s_lost) {
        ESP_LOGW(TAG, "%u ms of the far end's voice lost in %d s",
                 s_lost * 1000 / AUDIO_SAMPLE_RATE, AUDIO_PLAYOUT_WINDOW_MS / 1000);
        s_lost = 0;
    }
    s_least_early = INT_MAX;
    s_window_blocks = AUDIO_PLAYOUT_WINDOW_MS / AUDIO_BLOCK_MS;
}

void playout_get(int16_t *pcm) {
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int dropped = s_active ? shorten(pcm) : 0;
    if (dropped) {
        for (int i = 0; i < BLOCK + dropped; i++) {
            s_ring[(s_next + i) % RING] = MISSING;
        }
        for (int i = 0; i < BLOCK; i++) {
            pcm[i] = play(pcm[i]);
        }
        s_next += BLOCK + dropped;
        s_surplus -= dropped;
        s_least_early -= s_least_early == INT_MAX ? 0 : dropped;
        check_delay();
    } else if (s_active) {
        for (int i = 0; i < BLOCK; i++) {
            if ((int32_t)(s_end - s_next) > 0) {
                int16_t *sample = &s_ring[s_next++ % RING];
                s_lost += *sample == MISSING;
                pcm[i] = play(*sample);
                *sample = MISSING;
                s_waiting = 0;
            } else {
                pcm[i] = play(MISSING);
                s_waiting++;
            }
        }
        if (s_waiting < MS(AUDIO_PLAYOUT_GIVE_UP_MS)) {
            check_delay();
        } else {
            s_active = false;   /* gone, not late */
        }
    } else {
        memset(pcm, 0, BLOCK * sizeof(int16_t));
    }

    xSemaphoreGive(s_lock);
}
