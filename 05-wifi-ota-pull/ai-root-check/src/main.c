/**
 * Root CA check: which root certificates does the OTA path actually need?
 *
 * For each host the OTA download touches, tries a TLS handshake with ONE
 * candidate root at a time and prints a table of which roots work. Then does
 * the real OTA version-file request (with redirects) using all roots, so you
 * can see every host in the chain.
 *
 * Only the TLS handshake is tested per host (no HTTP request), so redirects
 * can't hide which host needed which root.
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>

// Custom libraries
#include "https_get.h"
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID           CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD       CONFIG_APP_WIFI_PASSWORD
#define WIFI_TIMEOUT_SEC    CONFIG_APP_WIFI_TIMEOUT_SEC
#define OTA_VERSION_URL     CONFIG_APP_OTA_VERSION_URL

// Hosts the OTA path can touch: the GitHub release URL, the hosts GitHub
// redirects release downloads to (current and older), and raw files
static const char *hosts[] = {
    "github.com",
    "release-assets.githubusercontent.com",
    "objects.githubusercontent.com",
    "raw.githubusercontent.com",
};

// Candidate root CAs (DER files in certs/, embedded by CMakeLists.txt)
static const unsigned char usertrust_ecc[] = {
#include "usertrust_ecc.der.inc"
};
static const unsigned char usertrust_rsa[] = {
#include "usertrust_rsa.der.inc"
};
static const unsigned char sectigo_e46[] = {
#include "sectigo_e46.der.inc"
};
static const unsigned char sectigo_r46[] = {
#include "sectigo_r46.der.inc"
};
static const unsigned char digicert_g2[] = {
#include "digicert_g2.der.inc"
};
static const unsigned char digicert_g3[] = {
#include "digicert_g3.der.inc"
};
static const unsigned char isrg_x1[] = {
#include "isrg_x1.der.inc"
};
static const unsigned char isrg_x2[] = {
#include "isrg_x2.der.inc"
};
static const unsigned char gts_r1[] = {
#include "gts_r1.der.inc"
};
static const unsigned char gts_r4[] = {
#include "gts_r4.der.inc"
};
static const unsigned char globalsign_r3[] = {
#include "globalsign_r3.der.inc"
};
static const unsigned char globalsign_e46[] = {
#include "globalsign_e46.der.inc"
};

// Table of candidates (security tag = index + 1)
static const struct {
    const char *name;
    const unsigned char *der;
    size_t len;
} roots[] = {
    {"USERTrust ECC", usertrust_ecc, sizeof(usertrust_ecc)},
    {"USERTrust RSA", usertrust_rsa, sizeof(usertrust_rsa)},
    {"Sectigo E46", sectigo_e46, sizeof(sectigo_e46)},
    {"Sectigo R46", sectigo_r46, sizeof(sectigo_r46)},
    {"DigiCert G2", digicert_g2, sizeof(digicert_g2)},
    {"DigiCert G3", digicert_g3, sizeof(digicert_g3)},
    {"ISRG X1", isrg_x1, sizeof(isrg_x1)},
    {"ISRG X2", isrg_x2, sizeof(isrg_x2)},
    {"GTS R1", gts_r1, sizeof(gts_r1)},
    {"GTS R4", gts_r4, sizeof(gts_r4)},
    {"GlobalSign R3", globalsign_r3, sizeof(globalsign_r3)},
    {"GlobalSign E46", globalsign_e46, sizeof(globalsign_e46)},
};
#define NUM_ROOTS ARRAY_SIZE(roots)

// Body callback for the end-to-end test: we only care that data arrived
static int ignore_body(const uint8_t *data, size_t len, size_t total_len,
                       void *user_data)
{
    return 0;
}

// Try a TLS handshake with host:443 trusting only the given security tags.
// Returns 0 if the handshake succeeded, or a negative error code.
static int try_handshake(const char *host, int *tags, size_t num_tags)
{
    struct zsock_addrinfo hints = {
        .ai_family = NET_AF_INET,
        .ai_socktype = NET_SOCK_STREAM,
    };
    struct zsock_addrinfo *res;
    int sock;
    int ret;

    ret = zsock_getaddrinfo(host, "443", &hints, &res);
    if (ret != 0) {
        return -EHOSTUNREACH;
    }

    sock = zsock_socket(res->ai_family, res->ai_socktype,
                        NET_IPPROTO_TLS_1_2);
    if (sock < 0) {
        zsock_freeaddrinfo(res);
        return -errno;
    }

    ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, tags,
                           num_tags * sizeof(tags[0]));
    if (ret == 0) {
        ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME, host,
                               strlen(host) + 1);
    }
    if (ret == 0) {
        ret = zsock_connect(sock, res->ai_addr, res->ai_addrlen);
    }
    if (ret < 0) {
        ret = -errno;
    }

    zsock_close(sock);
    zsock_freeaddrinfo(res);

    return ret;
}

int main(void)
{
    int all_tags[NUM_ROOTS];
    int tag;
    int ret;

    printk("Root CA Check\r\n");

    // Register every candidate root with its own security tag
    for (size_t i = 0; i < NUM_ROOTS; i++) {
        all_tags[i] = i + 1;
        ret = tls_credential_add(i + 1, TLS_CREDENTIAL_CA_CERTIFICATE,
                                 roots[i].der, roots[i].len);
        if (ret < 0) {
            printk("Error (%d): could not add %s\r\n", ret, roots[i].name);
            return 0;
        }
    }

    // Connect to WiFi
    wifi_init();
    ret = wifi_connect(WIFI_SSID, WIFI_PASSWORD, K_SECONDS(WIFI_TIMEOUT_SEC));
    if (ret < 0) {
        printk("Error (%d): WiFi connection failed\r\n", ret);
        return 0;
    }
    ret = wifi_wait_for_ip_addr(K_SECONDS(WIFI_TIMEOUT_SEC));
    if (ret < 0) {
        printk("Error (%d): Did not get an IP address\r\n", ret);
        return 0;
    }

    // For each host, try each root on its own
    for (size_t h = 0; h < ARRAY_SIZE(hosts); h++) {
        printk("\r\n%s\r\n", hosts[h]);

        // Sanity check: does it work with all roots at once?
        ret = try_handshake(hosts[h], all_tags, NUM_ROOTS);
        if (ret == -EHOSTUNREACH) {
            printk("  DNS lookup failed, skipping\r\n");
            continue;
        }
        printk("  all roots:        %s (%d)\r\n", ret == 0 ? "OK" : "FAIL",
               ret);

        for (size_t i = 0; i < NUM_ROOTS; i++) {
            tag = i + 1;
            ret = try_handshake(hosts[h], &tag, 1);
            if (ret == 0) {
                printk("  %-16s  TRUSTED\r\n", roots[i].name);
            } else if (ret != -ECONNABORTED) {
                printk("  %-16s  error %d\r\n", roots[i].name, ret);
            }
        }
    }

    // End to end: the real OTA request with all roots (shows the redirects)
    printk("\r\nEnd-to-end GET %s\r\n", OTA_VERSION_URL);
    ret = https_get(OTA_VERSION_URL, all_tags, NUM_ROOTS, ignore_body, NULL);
    printk("Result: %d (0 = OK, -5 = HTTP error such as 404 (no release yet), "
           "-113 = untrusted)\r\n", ret);

    printk("\r\nDone\r\n");

    return 0;
}
