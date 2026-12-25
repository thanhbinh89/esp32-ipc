#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The far end's voice, on its way from the network to the loudspeaker.
 *
 * Packets come in bursts, out of order, twice or not at all, while the codec wants a block
 * every 10 ms. Each sample goes to the place its RTP timestamp names, so order and
 * duplicates take care of themselves and a gap is known for what it is. The rest is about
 * how far behind the network to play:
 *
 *  - when nothing is left to play, wait, and play what comes late rather than drop it;
 *  - when even the latest packet of the last few seconds was early, drop the surplus, one
 *    cycle of the voice at a time, which is not heard.
 *
 * So the delay follows the network both ways, and the two ends' clocks, which are never
 * quite equal, need no care of their own.
 */
bool playout_init(void);

/* One G.711 A-law payload. Called by the peer task; never waits for the loudspeaker. */
void playout_put(const uint8_t *alaw, size_t len, uint32_t timestamp);

/* The next AUDIO_BLOCK_SAMPLES to play: exact zeros while nobody talks. */
void playout_get(int16_t *pcm);

#ifdef __cplusplus
}
#endif
