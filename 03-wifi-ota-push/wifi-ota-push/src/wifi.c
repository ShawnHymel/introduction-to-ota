#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>

#include "wifi.h"

// Event callbacks
static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

// Semaphores
static K_SEM_DEFINE(sem_wifi, 0, 1);
static K_SEM_DEFINE(sem_ipv4, 0, 1);

// Result of the last connection request (0 = success)
static int wifi_connect_status;

// Called when the WiFi is connected
static void on_wifi_connection_event(struct net_mgmt_event_callback *cb,
                                     uint64_t mgmt_event,
                                     struct net_if *iface)
{
    const struct wifi_status *status = (const struct wifi_status *)cb->info;

    // On connect event, store the status and release the semaphore
    if (mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT) {
        wifi_connect_status = status->status;
        if (status->status) {
            printk("Error (%d): Connection request failed\r\n", status->status);
        } else {
            printk("Connected!\r\n");
        }
        k_sem_give(&sem_wifi);

    // On disconnect event, take the semaphore
    } else if (mgmt_event == NET_EVENT_WIFI_DISCONNECT_RESULT) {
        if (status->status) {
            printk("Error (%d): Disconnection request failed\r\n", status->status);
        } else {
            printk("Disconnected\r\n");
            k_sem_take(&sem_wifi, K_NO_WAIT);
        }
    }
}

// Event handler for WiFi management events
static void on_ipv4_obtained(struct net_mgmt_event_callback *cb,
                             uint64_t mgmt_event,
                             struct net_if *iface)
{
    // Signal that the IP address has been obtained
    if (mgmt_event == NET_EVENT_IPV4_ADDR_ADD) {
        k_sem_give(&sem_ipv4);
    }
}

// Initialize the WiFi event callbacks
void wifi_init(void)
{
    // Initialize the event callbacks
    net_mgmt_init_event_callback(&wifi_cb,
                                 on_wifi_connection_event,
                                 NET_EVENT_WIFI_CONNECT_RESULT | NET_EVENT_WIFI_DISCONNECT_RESULT);
    net_mgmt_init_event_callback(&ipv4_cb,
                                 on_ipv4_obtained,
                                 NET_EVENT_IPV4_ADDR_ADD);
    
    // Add the event callbacks
    net_mgmt_add_event_callback(&wifi_cb);
    net_mgmt_add_event_callback(&ipv4_cb);
}

// Connect to the WiFi network (blocking, up to timeout)
int wifi_connect(const char *ssid, const char *psk, k_timeout_t timeout)
{
    int ret;
    struct net_if *iface;
    struct wifi_connect_req_params params = {0};

    // Get the WiFi (station) networking interface
    iface = net_if_get_wifi_sta();
    if (iface == NULL) {
        printk("Error: No WiFi interface\r\n");
        return -ENODEV;
    }

    // Fill in the connection request parameters
    params.ssid = (const uint8_t *)ssid;
    params.ssid_length = strlen(ssid);
    params.psk = (const uint8_t *)psk;
    params.psk_length = strlen(psk);
    params.security = WIFI_SECURITY_TYPE_PSK;
    params.band = WIFI_FREQ_BAND_UNKNOWN;
    params.channel = WIFI_CHANNEL_ANY;
    params.mfp = WIFI_MFP_OPTIONAL;

    // Clear semaphores from previous attempts
    k_sem_reset(&sem_wifi);
    k_sem_reset(&sem_ipv4);

    // Connect to the WiFi network
    ret = net_mgmt(NET_REQUEST_WIFI_CONNECT,
                   iface,
                   &params,
                   sizeof(params));
    if (ret) {
        printk("Error (%d): Connection request could not be sent\r\n", ret);
        return ret;
    }

    // Wait for the connection to complete, throw an error on timeout
    if (k_sem_take(&sem_wifi, timeout) != 0) {
        printk("Error: Timed out waiting for WiFi connection\r\n");
        return -ETIMEDOUT;
    }

    // Check the connection result
    if (wifi_connect_status != 0) {
        return -ECONNREFUSED;
    }

    return 0;
}

// Wait for IP address (blocking, up to timeout)
int wifi_wait_for_ip_addr(k_timeout_t timeout)
{
    struct wifi_iface_status status = {0};
    struct net_if *iface;
    struct net_in_addr *addr;
    struct net_in_addr gw;
    char ip_addr[NET_IPV4_ADDR_LEN] = "0.0.0.0";
    char gw_addr[NET_IPV4_ADDR_LEN] = "0.0.0.0";

    // Get interface
    iface = net_if_get_wifi_sta();
    if (iface == NULL) {
        return -ENODEV;
    }

    // Wait for the IPv4 address to be obtained
    if (k_sem_take(&sem_ipv4, timeout) != 0) {
        printk("Error: Timed out waiting for IP address\r\n");
        return -ETIMEDOUT;
    }

    // Get the WiFi status
    if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS,
                 iface,
                 &status,
                 sizeof(struct wifi_iface_status))) {
        printk("Error: WiFi status request failed\r\n");
    }

    // Get the IP address
    addr = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
    if (addr != NULL) {
        net_addr_ntop(NET_AF_INET, addr, ip_addr, sizeof(ip_addr));
    }

    // Get the gateway address
    gw = net_if_ipv4_get_gw(iface);
    net_addr_ntop(NET_AF_INET, &gw, gw_addr, sizeof(gw_addr));

    // Print the WiFi status
    printk("WiFi status:\r\n");
    if (status.state >= WIFI_STATE_ASSOCIATED) {
        printk("  SSID: %-32s\r\n", status.ssid);
        printk("  Band: %s\r\n", wifi_band_txt(status.band));
        printk("  Channel: %d\r\n", status.channel);
        printk("  Security: %s\r\n", wifi_security_txt(status.security));
        printk("  IP address: %s\r\n", ip_addr);
        printk("  Gateway: %s\r\n", gw_addr);
    }

    return 0;
}

// Disconnect from the WiFi network
int wifi_disconnect(void)
{
    int ret;
    struct net_if *iface = net_if_get_default();

    ret = net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface, NULL, 0);

    return ret;
}