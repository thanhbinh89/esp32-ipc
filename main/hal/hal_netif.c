#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "sdkconfig.h"

#define USE_ETH  (CONFIG_APP_NETIF_ETH || CONFIG_APP_NETIF_AUTO)
#define USE_WIFI (CONFIG_APP_NETIF_WIFI || CONFIG_APP_NETIF_AUTO)

#if USE_ETH
#include "esp_eth.h"
#include "esp_eth_driver.h"
#endif
#if USE_WIFI
#include "esp_wifi.h"
#endif
#if CONFIG_APP_NETIF_AUTO
#include "esp_netif_net_stack.h"
#include "lwip/netif.h"
#endif

#include "hal_netif.h"

#define GOT_IP_BIT BIT0

static const char *TAG = "hal_netif";

static EventGroupHandle_t s_event_group;

#if CONFIG_APP_NETIF_AUTO
static esp_netif_t *s_eth_netif;

/* For an address inside a local network lwIP takes the first interface in its list that
 * is in that network, whatever the default route says. With cable and Wi-Fi on the same
 * network, which is the usual case, that decides who talks to the router and its DNS
 * server. Whoever started last is first; put Ethernet there. Runs on the lwIP task. */
static esp_err_t list_ethernet_first(void *arg) {
    struct netif *netif = (struct netif *)esp_netif_get_netif_impl(s_eth_netif);
    for (struct netif **p = &netif_list; *p; p = &(*p)->next) {
        if (*p == netif) {
            *p = netif->next;
            netif->next = netif_list;
            netif_list = netif;
            break;
        }
    }
    return ESP_OK;
}

/* An interface that starts DHCP makes esp_netif clear the DNS servers, the other
 * interface's too, and they come back only once it has an address: never, if the cable
 * leads nowhere. Put back those of the interface in use. Has to run after esp_netif's own
 * handler for the event, so register it later, and for that event alone: handlers for
 * any event go first. */
static void restore_dns(void *arg, esp_event_base_t base, int32_t id, void *data) {
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_netif_dns_info_t dns;
    for (int type = ESP_NETIF_DNS_MAIN; netif && type < ESP_NETIF_DNS_MAX; type++) {
        if (esp_netif_get_dns_info(netif, type, &dns) == ESP_OK) {
            esp_netif_set_dns_info(netif, type, &dns);
        }
    }
}
#endif

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data) {
    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
    const esp_netif_ip_info_t *ip = &event->ip_info;

    ESP_LOGI(TAG, "%s IP:" IPSTR " Mask:" IPSTR " GW:" IPSTR, esp_netif_get_desc(event->esp_netif),
             IP2STR(&ip->ip), IP2STR(&ip->netmask), IP2STR(&ip->gw));
#if CONFIG_APP_NETIF_AUTO
    esp_netif_tcpip_exec(list_ethernet_first, NULL);
#endif
    xEventGroupSetBits(s_event_group, GOT_IP_BIT);
}

const char *hal_netif_active(void) {
    esp_netif_t *netif = esp_netif_get_default_netif();
    return netif ? esp_netif_get_desc(netif) : "none";
}

#if USE_ETH

#define ETH_PHY_ADDR     CONFIG_ESP_ETH_PHY_ADDR
#define ETH_PHY_RST_GPIO CONFIG_ESP_ETH_PHY_RST_GPIO
#define ETH_MDC_GPIO     CONFIG_ESP_ETH_MDC_GPIO
#define ETH_MDIO_GPIO    CONFIG_ESP_ETH_MDIO_GPIO

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    uint8_t mac[6] = {0};
    esp_eth_handle_t handle = *(esp_eth_handle_t *)data;

    switch (id) {
    case ETHERNET_EVENT_CONNECTED:
        esp_eth_ioctl(handle, ETH_CMD_G_MAC_ADDR, mac);
        ESP_LOGI(TAG, "link up, HW addr %02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        break;
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "link down");
        break;
    default:
        break;
    }
}

static esp_err_t eth_start(void) {
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = ETH_PHY_ADDR;
    phy_config.reset_gpio_num = ETH_PHY_RST_GPIO;

    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_config.smi_gpio.mdc_num = ETH_MDC_GPIO;
    emac_config.smi_gpio.mdio_num = ETH_MDIO_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_config);
    ESP_RETURN_ON_FALSE(mac && phy, ESP_ERR_NO_MEM, TAG, "MAC or PHY create failed");

    esp_eth_handle_t eth_handle = NULL;
    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    eth_config.check_link_period_ms = 500; /* how soon a pulled cable is noticed */
    ESP_RETURN_ON_ERROR(esp_eth_driver_install(&eth_config, &eth_handle), TAG, "driver install failed");

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_ERROR(esp_netif_attach(netif, esp_eth_new_netif_glue(eth_handle)), TAG, "attach failed");
#if CONFIG_APP_NETIF_AUTO
    /* esp_netif gives the default route to the highest of those that have an address.
     * Wi-Fi has 100, and Ethernet only 50 unless told otherwise. */
    esp_netif_set_route_prio(netif, 110);
    s_eth_netif = netif;
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_CONNECTED, restore_dns, NULL),
                        TAG, "ETH_EVENT register failed");
#endif

    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL),
                        TAG, "ETH_EVENT register failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_got_ip, NULL),
                        TAG, "IP_EVENT register failed");

    ESP_LOGI(TAG, "starting ethernet");
    return esp_eth_start(eth_handle);
}

#endif /* USE_ETH */

#if USE_WIFI

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    switch (id) {
    case WIFI_EVENT_STA_START:
        esp_wifi_connect();
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        /* For ever: a camera that gives up stays dark until somebody resets it. */
        ESP_LOGW(TAG, "no connection (reason %d), trying again",
                 ((wifi_event_sta_disconnected_t *)data)->reason);
        esp_wifi_connect();
        break;
    default:
        break;
    }
}

static esp_err_t wifi_start(void) {
    esp_netif_create_default_wifi_sta();
#if CONFIG_APP_NETIF_AUTO
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, restore_dns, NULL),
                        TAG, "WIFI_EVENT register failed");
#endif

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "wifi init failed");

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL),
                        TAG, "WIFI_EVENT register failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL),
                        TAG, "IP_EVENT register failed");

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = CONFIG_ESP_WIFI_SSID,
            .password = CONFIG_ESP_WIFI_PASSWORD,
            .threshold = { .authmode = WIFI_AUTH_WPA2_WPA3_PSK },
        },
    };
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), TAG, "set config failed");

    ESP_LOGI(TAG, "starting wifi");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start failed");

    /* The default, WIFI_PS_MIN_MODEM, sleeps the radio between beacons. This is a
     * mains-powered camera sending ~25 bursts a second, so all that buys is
     * latency on everything the browser sends back. */
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) {
        ESP_LOGW(TAG, "could not disable modem sleep");
    }
    return ESP_OK;
}

#endif /* USE_WIFI */

esp_err_t hal_netif_start_and_wait_ip(void) {
    s_event_group = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_event_group, ESP_ERR_NO_MEM, TAG, "event group alloc failed");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop create failed");
#if USE_ETH
    ESP_RETURN_ON_ERROR(eth_start(), TAG, "ethernet start failed");
#endif
#if USE_WIFI
    esp_err_t err = wifi_start();
#if CONFIG_APP_NETIF_AUTO
    /* A co-processor that does not answer must not take the cable down with it. */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no Wi-Fi (%s): Ethernet only", esp_err_to_name(err));
    }
#else
    ESP_RETURN_ON_ERROR(err, TAG, "wifi start failed");
#endif
#endif

    ESP_LOGI(TAG, "waiting for IP...");
    xEventGroupWaitBits(s_event_group, GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    return ESP_OK;
}
