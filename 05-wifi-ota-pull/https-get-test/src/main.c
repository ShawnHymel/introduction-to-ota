#include <zephyr/kernel.h>
#include <zephyr/net/tls_credentials.h>

// Custom libraries
#include "https_get.h"
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID           CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD       CONFIG_APP_WIFI_PASSWORD
#define WIFI_TIMEOUT_SEC    CONFIG_APP_WIFI_TIMEOUT_SEC

// HTTPS GET settings
#define HTTPS_URL           CONFIG_APP_HTTPS_URL

// Root CA certificates, turned into C arrays by CMake
static const unsigned char ca_usertrust_ecc[] = {
#include "usertrust_ecc.der.inc"
};
static const unsigned char ca_sectigo_e46[] = {
#include "sectigo_e46.der.inc"
};
static const unsigned char ca_isrg_x1[] = {
#include "isrg_x1.der.inc"
};
static const unsigned char ca_isrg_x2[] = {
#include "isrg_x2.der.inc"
};
static const unsigned char ca_digicert_g2[] = {
#include "digicert_g2.der.inc"
};

// Security tags: one unique ID per CA certificate
static int sec_tags[] = {1, 2, 3, 4, 5};

// Globals
static size_t rx_total;

// Called by https_get() for each piece of the response body
static int print_body(const uint8_t *data, 
                      size_t len, 
                      size_t total_len,
                      void *user_data)
{
    // Print the data as text (it isn't null-terminated, so give the length)
    printk("%.*s", (int)len, (const char *)data);
    rx_total += len;

    return 0;
}

int main(void)
{
    int ret;

    // Show where the app starts
    printk("HTTPS GET Demo\r\n");

    // Register the root CA certificates with Zephyr's TLS cert store
    ret = tls_credential_add(sec_tags[0], TLS_CREDENTIAL_CA_CERTIFICATE,
                             ca_usertrust_ecc, sizeof(ca_usertrust_ecc));
    ret |= tls_credential_add(sec_tags[1], TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_sectigo_e46, sizeof(ca_sectigo_e46));
    ret |= tls_credential_add(sec_tags[2], TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_isrg_x1, sizeof(ca_isrg_x1));
    ret |= tls_credential_add(sec_tags[3], TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_isrg_x2, sizeof(ca_isrg_x2));
    ret |= tls_credential_add(sec_tags[4], TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_digicert_g2, sizeof(ca_digicert_g2));
    if (ret < 0) {
        printk("Error: Could not register CA certificates\r\n");
        return 0;
    }

    // Initialize WiFi
    wifi_init();

    // Connect to the WiFi network (blocking)
    ret = wifi_connect(WIFI_SSID, WIFI_PASSWORD, K_SECONDS(WIFI_TIMEOUT_SEC));
    if (ret < 0) {
        printk("Error (%d): WiFi connection failed\r\n", ret);
        return 0;
    }

    // Wait to receive an IP address (blocking)
    ret = wifi_wait_for_ip_addr(K_SECONDS(WIFI_TIMEOUT_SEC));
    if (ret < 0) {
        printk("Error (%d): Did not get an IP address\r\n", ret);
        return 0;
    }

    // Perform a GET request over HTTPS (DNS lookup, TLS handshake, request, and
    // callback as the request arrives in chunks)
    printk("Getting %s\r\n", HTTPS_URL);
    printk("Response:\r\n\r\n");
    rx_total = 0;
    ret = https_get(HTTPS_URL, 
                    sec_tags, 
                    ARRAY_SIZE(sec_tags),
                    print_body, 
                    NULL);
    if (ret < 0) {
        printk("\r\nError (%d): HTTPS GET failed\r\n", ret);
        return 0;
    }

    // Print the total number of bytes received
    printk("\r\nTotal bytes received: %zu\r\n", rx_total);

    return 0;
}
