#include "whip.h"

#include <string.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "whip";

/* The URL carries the stream's secret: never log it, or the session address either. */

typedef struct {
    char *text;
    size_t size;
} header_t;

/* esp_http_client shows response headers to its event handler only. */
static esp_err_t on_event(esp_http_client_event_t *evt) {
    header_t *location = (header_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && location &&
        strcasecmp(evt->header_key, "Location") == 0) {
        strlcpy(location->text, evt->header_value, location->size);
    }
    return ESP_OK;
}

static esp_http_client_handle_t open_client(const char *url, esp_http_client_method_t method,
                                            header_t *location) {
    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .timeout_ms = 8000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = on_event,
        .user_data = location,
        .buffer_size_tx = 1024, /* the request line holds the whole path and query */
    };
    return esp_http_client_init(&cfg);
}

esp_err_t whip_publish(const char *url, const char *offer, char *answer, size_t answer_size,
                       char *resource, size_t resource_size) {
    header_t location = {resource, resource_size};
    resource[0] = '\0';

    esp_http_client_handle_t http = open_client(url, HTTP_METHOD_POST, &location);
    if (!http) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_http_client_set_header(http, "Content-Type", "application/sdp");

    int len = (int)strlen(offer);
    int got = -1;
    esp_err_t err = esp_http_client_open(http, len);
    if (err == ESP_OK) {
        if (esp_http_client_write(http, offer, len) == len && esp_http_client_fetch_headers(http) >= 0) {
            got = esp_http_client_read_response(http, answer, (int)answer_size - 1);
        }
        answer[got > 0 ? got : 0] = '\0';

        int status = esp_http_client_get_status_code(http);
        if (got <= 0 || status != 201) {
            ESP_LOGE(TAG, "server refused the offer: HTTP %d %.120s", status, answer);
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "cannot reach the server: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(http);
    return err;
}

esp_err_t whip_unpublish(const char *url, char *resource) {
    if (resource[0] == '\0') {
        return ESP_OK;
    }
    esp_http_client_handle_t http = open_client(url, HTTP_METHOD_DELETE, NULL);
    if (!http) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Usually a path; this keeps the host of `url` then. */
    esp_err_t err = esp_http_client_set_url(http, resource);
    if (err == ESP_OK) {
        err = esp_http_client_perform(http);
    }
    esp_http_client_cleanup(http);

    /* Any answer will do: if it is not "ended", there was no such session any more. */
    if (err == ESP_OK) {
        resource[0] = '\0';
    } else {
        ESP_LOGW(TAG, "could not end the session: %s", esp_err_to_name(err));
    }
    return err;
}
