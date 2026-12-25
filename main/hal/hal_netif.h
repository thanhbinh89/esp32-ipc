#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bring up the network the build selected -- Ethernet, Wi-Fi via the esp_wifi_remote
 * co-processor, or both -- and block until DHCP hands us an address.
 *
 * Callers just need "the network is usable now", so the difference is hidden here.
 */
esp_err_t hal_netif_start_and_wait_ip(void);

/*
 * The interface that carries the traffic right now: "eth", "sta", or "none".
 *
 * It changes when a cable goes in or out, and a connection made over the old one is then
 * dead or on the wrong path. Remember the pointer when opening one; once it differs, open
 * it again or move it along.
 */
const char *hal_netif_active(void);

#ifdef __cplusplus
}
#endif
