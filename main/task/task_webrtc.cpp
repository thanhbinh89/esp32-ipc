#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_cpu.h"
#include "sdkconfig.h"

#include "peer.h"

#include "app_config.h"
#include "hal_netif.h"
#include "task_speaker.h"
#include "webrtc_api.h"
#include "whip.h"

static const char *TAG = "webrtc";

/* Private to this file — reachable only through the webrtc_* functions below. */
static PeerConnection *s_pc = nullptr;
static PeerConnectionState s_state = PEER_CONNECTION_CLOSED;

static bool s_datachannel_open = false;
static volatile bool s_keyframe_requested = false;

static void on_ice_state_change(PeerConnectionState state, void *user_data) {
    ESP_LOGI(TAG, "PeerConnectionState: %d", state);
    s_state = state;
    if (state != PEER_CONNECTION_COMPLETED) {
        s_datachannel_open = false;
    }
}

static void on_dc_message(char *msg, size_t len, void *user_data, uint16_t sid) {
    ESP_LOGD(TAG, "datachannel msg sid=%u len=%u", sid, (unsigned)len);
}

static void on_dc_open(void *user_data) {
    ESP_LOGI(TAG, "datachannel open");
    s_datachannel_open = true;
}

static void on_dc_close(void *user_data) {
    ESP_LOGI(TAG, "datachannel close");
    s_datachannel_open = false;
}

/*
 * Downlink audio: one RTP payload the remote sent us, already decrypted and
 * stripped of its RTP header by libpeer's rtp_decode_generic().
 *
 * Runs on the peer task, so it only queues -- decoding A-law and feeding the
 * DAC happens in task_speaker. Drops are counted there; nothing is logged here,
 * because at 50 packets a second a log on this path would cost more than the
 * audio does.
 */
static void on_audio_track(uint8_t *data, size_t size, void *user_data) {
    speaker_submit_g711a(data, size);
}

static void on_request_keyframe(void *user_data) {
    ESP_LOGI(TAG, "request keyframe");
    s_keyframe_requested = true;
}

bool webrtc_take_keyframe_request(void) {
    bool requested = s_keyframe_requested;
    s_keyframe_requested = false;
    return requested;
}

bool webrtc_is_streaming(void) {
    return s_pc && s_state == PEER_CONNECTION_COMPLETED;
}

/*
 * Shared body of the two senders: gate on state, hand off.
 *
 * Deliberately unlocked. Both of these only push into a per-stream ring buffer
 * (peer_connection.c hands them straight to buffer_push_tail); the RTP
 * fragmenting, SRTP encryption and UDP transmit all happen later, inside
 * peer_connection_loop(). Each ring has exactly one producer -- video here, audio
 * from the audio task -- and one consumer, that loop, so the ring is
 * single-producer/single-consumer and safe without mutual exclusion; buffer.c
 * carries the barriers that make the handover ordered.
 *
 * Serialising these against the loop meant a frame could not even be memcpy'd
 * while the previous one was being transmitted, and a 1080p IDR is 40-odd UDP
 * sends over SDIO. Measured on target: 43% of frames were dropped after a full
 * 37 ms encode.
 */
static int webrtc_send(int (*send)(PeerConnection *, const uint8_t *, size_t),
                       const uint8_t *buf, size_t len) {
    if (!webrtc_is_streaming() || len == 0) {
        return 0;
    }

    int ret = send(s_pc, buf, len);

    return ret < 0 ? ret : (int)len;
}

int webrtc_send_video(const uint8_t *buf, size_t len) {
    return webrtc_send(peer_connection_send_video, buf, len);
}

int webrtc_send_audio(const uint8_t *buf, size_t len) {
    return webrtc_send(peer_connection_send_audio, buf, len);
}

static void peer_connection_task(void *arg) {
    while (true) {
        peer_connection_loop(s_pc);
        /* Only back off once ICE has finished -- see WEBRTC_PEER_ICE_LOOP_MS for
         * why libpeer's connectivity checks cannot survive a slower loop. */
        vTaskDelay(pdMS_TO_TICKS(webrtc_is_streaming() ? WEBRTC_PEER_LOOP_MS
                                                       : WEBRTC_PEER_ICE_LOOP_MS));
    }
}

/* With a WHIP server configured the board publishes to it; otherwise it waits for
 * browsers, which find it through the signaling URL. */
static const bool s_whip = sizeof(CONFIG_APP_WHIP_URL) > 1;

/* The offer, inside the PeerConnection: valid until the next one is asked for. */
static const char *s_offer;
static SemaphoreHandle_t s_offer_ready;

/* Runs on the peer task, once the offer is complete. */
static void on_offer(char *sdp, void *user_data) {
    s_offer = sdp;
    xSemaphoreGive(s_offer_ready);
}

/* True when the board has moved from *via to another network; *via then names that one.
 * The peer takes a connection along once it hears from our new address. */
static bool follow_network(const char **via) {
    const char *now = hal_netif_active();
    if (now == *via) {
        return false;
    }
    ESP_LOGW(TAG, "network changed: %s -> %s", *via, now);
    *via = now;
    if (webrtc_is_streaming()) {
        peer_connection_network_changed(s_pc);
    }
    return true;
}

/* A handshake, unlike a running connection, does not survive a change of network. */
static bool wait_for_streaming(const char *via, int ms) {
    for (; !webrtc_is_streaming() && s_state != PEER_CONNECTION_FAILED && s_state != PEER_CONNECTION_CLOSED &&
           hal_netif_active() == via && ms > 0; ms -= 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return webrtc_is_streaming();
}

/* One session, from the offer until the stream is lost. False if it never came up. */
static bool whip_session(char *answer, char *resource) {
    peer_connection_create_offer(s_pc);
    xSemaphoreTake(s_offer_ready, portMAX_DELAY);
    if (whip_publish(CONFIG_APP_WHIP_URL, s_offer, answer, WHIP_ANSWER_MAX,
                     resource, WHIP_RESOURCE_MAX) != ESP_OK) {
        return false;
    }

    const char *via = hal_netif_active();
    peer_connection_set_remote_description(s_pc, answer);
    bool up = wait_for_streaming(via, WHIP_CONNECT_TIMEOUT_MS);
    if (up) {
        ESP_LOGI(TAG, "publishing to the WHIP server over %s", via);
        while (webrtc_is_streaming()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            follow_network(&via);
        }
        ESP_LOGW(TAG, "stream lost");
    } else {
        ESP_LOGW(TAG, "the server answered, but no media path came up");
    }
    s_state = PEER_CONNECTION_CLOSED;
    peer_connection_close(s_pc);
    return up;
}

/*
 * Publish to the WHIP server for as long as the board runs.
 *
 * Whatever goes wrong -- no network yet, server restarting, stream name still taken by
 * the session a reset cut off, media path lost -- the answer is the same: end the
 * session and start over, waiting longer each time it fails again. A different network is
 * worth trying at once.
 */
static void whip_publish_forever(void) {
    char *answer = (char *)heap_caps_malloc(WHIP_ANSWER_MAX, COLD_STACK_CAPS);
    char *resource = (char *)heap_caps_calloc(1, WHIP_RESOURCE_MAX, COLD_STACK_CAPS);
    s_offer_ready = xSemaphoreCreateBinary();
    if (!answer || !resource || !s_offer_ready) {
        ESP_LOGE(TAG, "no memory for the WHIP session");
        return;
    }
    peer_connection_onicecandidate(s_pc, on_offer);

    for (int wait_s = 1;;) {
        const char *via = hal_netif_active();
        /* The last session first. What broke the stream usually stops this message too,
         * and until it gets through the server gives the name to nobody. */
        if (whip_unpublish(CONFIG_APP_WHIP_URL, resource) == ESP_OK && whip_session(answer, resource)) {
            wait_s = 1;
            continue;
        }
        ESP_LOGI(TAG, "publishing again in %d s", wait_s);
        for (int ms = wait_s * 1000; ms > 0 && hal_netif_active() == via; ms -= 100) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        wait_s = hal_netif_active() != via ? 1
                 : wait_s * 2 < WHIP_RETRY_MAX_S ? wait_s * 2 : WHIP_RETRY_MAX_S;
    }
}

/*
 * Wait for browsers, which find the board through an MQTT broker.
 *
 * The connection to the broker belongs to the network it was made on: when the board
 * moves to another one, or the broker hangs up, connect again.
 */
static void serve_browsers_forever(void) {
    const char *via = hal_netif_active();
    while (true) {
        bool moved = false;
        if (peer_signaling_connect(CONFIG_SIGNALING_URL, CONFIG_SIGNALING_TOKEN, s_pc) == 0) {
            ESP_LOGI(TAG, "signaling URL: %s, over %s", CONFIG_SIGNALING_URL, via);
            while (peer_signaling_loop() == 0 && !(moved = follow_network(&via))) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            peer_signaling_disconnect();
        }
        ESP_LOGW(TAG, "no signaling server, trying again");
        for (int ms = SIGNALING_RETRY_MS; ms > 0 && !moved; ms -= 100) {
            vTaskDelay(pdMS_TO_TICKS(100));
            moved = follow_network(&via);
        }
    }
}

void task_webrtc(void *arg) {
    ESP_LOGI(TAG, "task_webrtc started");

    PeerConfiguration cfg = {};
    if (!s_whip) {
        cfg.ice_servers[0].urls = CONFIG_STUN_URL;
#if CONFIG_TURN
        cfg.ice_servers[1].urls = CONFIG_TURN_URL;
        cfg.ice_servers[1].username = CONFIG_TURN_USERNAME;
        cfg.ice_servers[1].credential = CONFIG_TURN_CREDENTIAL;
#endif
        cfg.datachannel = DATA_CHANNEL_BINARY;
    }

    cfg.audio_codec = CODEC_PCMA;
    cfg.video_codec = CODEC_H264;
    cfg.on_request_keyframe = on_request_keyframe;
    cfg.onaudiotrack = on_audio_track;

    peer_init();
    s_pc = peer_connection_create(&cfg);
    if (!s_pc) {
        ESP_LOGE(TAG, "peer_connection_create failed");
        peer_deinit();
        vTaskDelete(NULL);
        return;
    }

    peer_connection_oniceconnectionstatechange(s_pc, on_ice_state_change);
    if (!s_whip) {
        peer_connection_ondatachannel(s_pc, on_dc_message, on_dc_open, on_dc_close);
    }

    if (xTaskCreatePinnedToCore(peer_connection_task, "peer", TASK_PEER_STACK_SIZE, NULL,
                                TASK_PRIO_PEER, NULL, TASK_CORE_PEER) != pdPASS) {
        ESP_LOGE(TAG, "peer_connection task create failed");
        peer_connection_destroy(s_pc);
        peer_deinit();
        vTaskDelete(NULL);
        return;
    }

    if (s_whip) {
        whip_publish_forever();
    } else {
        serve_browsers_forever();
    }
    vTaskDelete(NULL);
}
