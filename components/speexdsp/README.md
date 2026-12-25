# SpeexDSP: echo canceller and noise suppressor

The files of [SpeexDSP 1.2.1](https://downloads.xiph.org/releases/speex/) (Xiph.Org, BSD
licence, see [COPYING](COPYING)) that `main/core/voice.c` needs, and the KISS FFT that comes
with it, 10 % faster here than its default one. `config.h`, `speex/speexdsp_config_types.h`
and `CMakeLists.txt` are ours; everything else is as released, except `mdf.c`.

## What is different in `mdf.c`

All of it is marked `esp32-ipc`.

- **`speex_echo_get_residual()` is written anew.** It tells the noise suppressor how much echo
  the canceller has left. The original underrates that by far, and says nothing at all when
  the filter converges well: it waits for a flag that is then never set. The new one learns
  the leak per band and per loudness; the comment above it has the details.
- **The echo estimate it works on comes straight from the filter.** It was the difference
  between input and output, which also contains part of the near end's voice.
- **The far end's history slides through a buffer** instead of being copied by one place every
  time, 9 KB per frame in PSRAM, and one block of the filter is constrained per frame instead
  of two, which takes 7 % off the total.

What the new estimate is worth, on identical signals in three simulated rooms. Both ran with
the settings `voice.c` uses. "Clarity" is STOI, 1 being perfect:

| | Echo as it reaches the microphone, against the voice | as released | with this change |
| --- | --- | --- | --- |
| loudspeaker next to the microphone | 26 dB louder | 23 dB below | **67 dB below** |
| loudspeaker 40 cm away | 13 dB louder | 10 dB below | **73 dB below** |
| next to it, and distorting | 27 dB louder | 4 dB below | **41 dB below** |
| clarity of the voice while both talk | 0.37 - 0.61 | 0.51 - 0.89 | 0.55 - 0.80 |
| clarity of the voice alone | 0.97 | 0.91 - 0.93 | 0.93 |

In 48 random situations (rooms, voices, levels, distortion) the echo stayed at least 43 dB
below the voice. The two that still defeat it: a microphone that clips, hence the low
`APP_AUDIO_MIC_GAIN`, and a loudspeaker that is moved, for two to three seconds.
