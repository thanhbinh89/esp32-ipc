#include "voice.h"

#include <string.h>

#include "speex/speex_echo.h"
#include "speex/speex_preprocess.h"

#include "app_config.h"

static SpeexEchoState *s_echo;
static SpeexPreprocessState *s_post;

bool voice_init(void) {
    s_echo = speex_echo_state_init(AUDIO_SAMPLES_PER_PACKET, AUDIO_ECHO_TAIL_PACKETS * AUDIO_SAMPLES_PER_PACKET);
    s_post = speex_preprocess_state_init(AUDIO_SAMPLES_PER_PACKET, AUDIO_SAMPLE_RATE);
    if (!s_echo || !s_post) {
        return false;
    }

    int on = 1;
    int echo_db = AUDIO_ECHO_SUPPRESS_DB;
    float level = AUDIO_AGC_LEVEL;
    int rise_db = AUDIO_AGC_RISE_DB;
    speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &echo_db);
    speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS_ACTIVE, &echo_db);
    speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_AGC, &on);
    speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_AGC_LEVEL, &level);
    speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_AGC_INCREMENT, &rise_db);
    return true;
}

static bool is_silent(const int16_t *pcm) {
    for (int i = 0; i < AUDIO_SAMPLES_PER_PACKET; i++) {
        if (pcm[i] > AUDIO_SILENCE || pcm[i] < -AUDIO_SILENCE) {
            return false;
        }
    }
    return true;
}

void voice_clean(const int16_t *mic, const int16_t *speaker, int16_t *out) {
    /* The canceller is most of the work, and there is no echo while nobody talks back. It
     * goes on until its own memory of the loudspeaker holds only silence. */
    static int s_echo_left;
    if (!is_silent(speaker)) {
        s_echo_left = AUDIO_ECHO_TAIL_PACKETS + 1;
    }

    int16_t clean[AUDIO_SAMPLES_PER_PACKET];
    if (s_echo_left > 0) {
        s_echo_left--;
        speex_echo_cancellation(s_echo, mic, speaker, clean);
        speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_ECHO_STATE, s_echo);
    } else {
        memcpy(clean, mic, sizeof(clean));
        speex_preprocess_ctl(s_post, SPEEX_PREPROCESS_SET_ECHO_STATE, NULL);
    }
    speex_preprocess_run(s_post, clean);
    memcpy(out, clean, sizeof(clean));
}
