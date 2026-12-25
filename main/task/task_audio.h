#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Both directions of the audio: playout buffer -> loudspeaker, and microphone -> clean-up ->
 * G.711 -> peer.
 *
 * One task records and plays, because the codec does both on one clock. For every block that
 * comes in one goes out, so the write never has to wait, playback stays the same few
 * milliseconds ahead of the loudspeaker, and the echo canceller gets the microphone and the
 * loudspeaker side by side. The rest of the uplink takes longer and may wait, so it runs in a
 * second task, "voice", on the other core: next to the detector it cost that 40 ms per frame,
 * and left it 11 of its 200 to spare.
 */
void task_audio(void *arg);

#ifdef __cplusplus
}
#endif
