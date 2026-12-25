#pragma once

#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * WHIP, RFC 9725: one HTTPS request that trades our SDP offer for the server's
 * answer, and one that ends the session. Everything after that is ordinary WebRTC.
 */

/* Post the offer. On success `answer` holds the server's SDP and `resource` the
 * address of the new session, empty if the server gave none. */
esp_err_t whip_publish(const char *url, const char *offer, char *answer, size_t answer_size,
                       char *resource, size_t resource_size);

/* End the session, so that the server frees the stream name at once instead of after
 * its own timeout. Empties `resource` once the server knows; does nothing if it is empty. */
esp_err_t whip_unpublish(const char *url, char *resource);

#ifdef __cplusplus
}
#endif
