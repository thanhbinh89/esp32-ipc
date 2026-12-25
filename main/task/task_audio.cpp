#include "task_audio.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_codec_dev.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "g711.h"
#include "hal_audio.h"
#include "playout.h"
#include "voice.h"
#include "webrtc_api.h"

static const char *TAG = "audio";

/* Stereo, 16 bits. Recorded: the microphone on the left and, on the right, what the
 * loudspeaker played at that very moment, as reported by the codec itself. */
typedef int16_t frames_t[AUDIO_BLOCK_SAMPLES * 2];

/* The same, one packet's worth and one after the other, on its way to the clean-up. */
typedef struct {
    int16_t mic[AUDIO_SAMPLES_PER_PACKET];
    int16_t speaker[AUDIO_SAMPLES_PER_PACKET];
} recording_t;

static QueueHandle_t s_recordings;

static bool play(esp_codec_dev_handle_t codec, const int16_t *pcm) {
    frames_t frames;
    for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
        frames[2 * i] = frames[2 * i + 1] = pcm[i];
    }
    return esp_codec_dev_write(codec, frames, sizeof(frames)) == ESP_CODEC_DEV_OK;
}

#if CONFIG_APP_AUDIO_WELCOME_TONE
/*
 * Power-on chime, synthesised rather than embedded.
 *
 * At 8 kHz mono the alternative was a PCM asset in flash -- ~8 KB for every half
 * second -- for a sound that is three sine tones. Phase is accumulated and
 * wrapped instead of being recomputed as freq * n, so the argument to sinf()
 * stays small however long a note runs, and each note is faded in and out so the
 * DAC never sees a step edge (which the PA reproduces as a click).
 */
static void play_welcome_tone(esp_codec_dev_handle_t codec) {
    static const struct {
        float hz;
        int ms;
    } notes[] = {{523.25f, 120}, {659.25f, 120}, {783.99f, 260}};

    const float fade = (float)(AUDIO_TONE_FADE_MS * AUDIO_SAMPLE_RATE / 1000);
    int16_t block[AUDIO_BLOCK_SAMPLES];

    for (size_t n = 0; n < sizeof(notes) / sizeof(notes[0]); n++) {
        const int total = notes[n].ms * AUDIO_SAMPLE_RATE / 1000;
        const float step = 2.0f * (float)M_PI * notes[n].hz / AUDIO_SAMPLE_RATE;
        float phase = 0.0f;

        for (int done = 0; done < total; done += AUDIO_BLOCK_SAMPLES) {
            for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
                float env = fminf((float)(done + i) / fade,
                                  (float)(total - done - i) / fade);
                if (env > 1.0f) {
                    env = 1.0f;
                }
                block[i] = (int16_t)(AUDIO_TONE_AMPLITUDE * env * sinf(phase));

                phase += step;
                if (phase >= 2.0f * (float)M_PI) {
                    phase -= 2.0f * (float)M_PI;
                }
            }

            if (!play(codec, block)) {
                ESP_LOGW(TAG, "welcome tone write failed");
                return;
            }
        }
    }
}
#endif

/*
 * Fall into step with the codec: AUDIO_LEAD_BLOCKS written and not yet played, nothing
 * recorded and not yet read. One block out for each block in keeps it that way, because the
 * codec records and plays on one clock.
 */
static void get_in_step(esp_codec_dev_handle_t codec) {
    static const int16_t silence[AUDIO_BLOCK_SAMPLES] = {0};
    frames_t frames;
    for (int i = 0; i < 2 * AUDIO_DMA_BLOCKS; i++) {
        esp_codec_dev_read(codec, frames, sizeof(frames));
    }
    for (int i = 1; i < AUDIO_LEAD_BLOCKS; i++) {
        play(codec, silence);
    }
}

/* The arithmetic of the uplink, up to 3 ms in every 20 and in no hurry. */
static void voice_task(void *arg) {
    recording_t recording;
    uint8_t packet[AUDIO_SAMPLES_PER_PACKET];
    bool full = false;

    while (true) {
        xQueueReceive(s_recordings, &recording, portMAX_DELAY);
        voice_clean(recording.mic, recording.speaker, recording.mic);
        for (int i = 0; i < AUDIO_SAMPLES_PER_PACKET; i++) {
            packet[i] = g711a_encode(recording.mic[i]);
        }

        /* Said once, not every 20 ms: the peer task is half a second behind already. */
        bool was_full = full;
        full = webrtc_send_audio(packet, sizeof(packet)) < 0;
        if (full && !was_full) {
            ESP_LOGW(TAG, "no room to send, dropping the microphone");
        }
    }
}

void task_audio(void *arg) {
    esp_codec_dev_handle_t codec = hal_audio_get_handle();
    s_recordings = xQueueCreateWithCaps(AUDIO_VOICE_QUEUE_LEN, sizeof(recording_t), COLD_STACK_CAPS);
    if (!codec || !s_recordings || !voice_init() || !playout_init() ||
        xTaskCreatePinnedToCoreWithCaps(voice_task, "voice", TASK_VOICE_STACK_SIZE, NULL, TASK_PRIO_VOICE,
                                        NULL, TASK_CORE_VOICE, COLD_STACK_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "no codec, or no memory");
        vTaskDeleteWithCaps(NULL);
        return;
    }

#if CONFIG_APP_AUDIO_WELCOME_TONE
    play_welcome_tone(codec);
#endif
    get_in_step(codec);
    ESP_LOGI(TAG, "ready, both ways");

    frames_t frames;
    int16_t pcm[AUDIO_BLOCK_SAMPLES];
    recording_t recording;
    int filled = 0;     /* samples of it */
    int64_t last = esp_timer_get_time();

    while (true) {
        int ret = esp_codec_dev_read(codec, frames, sizeof(frames));
        if (ret != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "read failed: %d", ret);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        /* Held up for longer than the lead lasts, by a write to flash for one: the
         * loudspeaker has run dry, and catching up would leave it further behind for good. */
        int64_t now = esp_timer_get_time();
        if (now - last > (AUDIO_LEAD_BLOCKS + 1) * AUDIO_BLOCK_MS * 1000) {
            ESP_LOGW(TAG, "held up for %d ms", (int)((now - last) / 1000));
            get_in_step(codec);
            now = esp_timer_get_time();
        }
        last = now;

        /* The loudspeaker first: its block is due, the microphone's can wait. */
        playout_get(pcm);
        play(codec, pcm);

        for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++, filled++) {
            recording.mic[filled] = frames[2 * i];
            recording.speaker[filled] = frames[2 * i + 1];
        }
        if (filled == AUDIO_SAMPLES_PER_PACKET) {
            filled = 0;
            /* Never full in a call; a connection being set up takes core 0 for longer. */
            if (xQueueSend(s_recordings, &recording, 0) != pdTRUE && webrtc_is_streaming()) {
                ESP_LOGW(TAG, "clean-up too slow, 20 ms of the microphone dropped");
            }
        }
    }
}
