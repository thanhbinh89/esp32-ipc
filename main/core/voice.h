#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Clean up the microphone for the uplink: take out what the loudspeaker played, take out
 * steady noise, and bring the voice to an even level.
 *
 * Works on one packet, AUDIO_SAMPLES_PER_PACKET, at a time and keeps state between calls,
 * so there is one caller. The output is one packet late.
 */
bool voice_init(void);

/* `speaker` is what was played while `mic` was recorded, sample for sample. `out` may be
 * the same buffer as `mic`. */
void voice_clean(const int16_t *mic, const int16_t *speaker, int16_t *out);

#ifdef __cplusplus
}
#endif
