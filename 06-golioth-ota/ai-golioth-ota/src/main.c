// Standard libraries
#include <string.h>

// Zephyr libraries
#include <zephyr/app_version.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>

// Golioth Firmware SDK
#include <golioth/client.h>

// Custom libraries
#include "fw_update.h"
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID               CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD           CONFIG_APP_WIFI_PASSWORD
#define NUM_BLINKS              CONFIG_APP_NUM_BLINKS
#define NET_NUM_RETRIES			CONFIG_APP_NET_NUM_RETRIES
#define NET_RETRY_DELAY_SEC		CONFIG_APP_NET_RETRY_DELAY_SEC
#define WIFI_TIMEOUT_SEC        30

// Firmware version comes from the VERSION file (also used to sign the image).
// Golioth compares this string with the version of the release it offers.
#define FW_VERSION              APP_VERSION_STRING

// Where the device certificate and key live in the storage partition
#define CRED_CERT_OFFSET        0x0000
#define CRED_KEY_OFFSET         0x1000
#define CRED_MAX_SIZE           2048

// Blink thread
#define BLINK_STACK_SIZE        1024
#define BLINK_PRIORITY          7

/******************************************************************************
 * Globals
 */

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

#ifdef CONFIG_GOLIOTH_AUTH_METHOD_CERT

// Root CAs that Golioth's server certificate chains up to (shipped with the
// SDK, turned into C arrays by its CMake). The device refuses to talk to a
// server that can't prove it's Golioth.
static const uint8_t golioth_ca[] = {
#include "golioth-systemclient-ca_crt.inc"
};
static const uint8_t golioth_secondary_ca[] = {
#include "golioth-systemclient-secondary_ca_crt.inc"
};

// This device's certificate and private key (DER), read from flash at boot
static uint8_t device_cert[CRED_MAX_SIZE];
static uint8_t device_key[CRED_MAX_SIZE];

#endif

// Golioth client settings (filled in by main)
static struct golioth_client_config client_config;

/******************************************************************************
 * Functions
 */

// Connect to WiFi and get an IP address, retrying a few times
static int network_connect(void)
{
    int ret = 0;

	// Try connecting to the network a few times
    for (int i = 0; i < NET_NUM_RETRIES; i++) {
        printk("Connecting to WiFi (attempt %d of %d)...\r\n", 
			   i + 1, 
			   NET_NUM_RETRIES);

        // Connect to the WiFi network and wait for an IP address (blocking)
        ret = wifi_connect(WIFI_SSID, WIFI_PASSWORD,
                           K_SECONDS(WIFI_TIMEOUT_SEC));
        if (ret == 0) {
			// Connected, if we get an IP address, return
            ret = wifi_wait_for_ip_addr(K_SECONDS(WIFI_TIMEOUT_SEC));
            if (ret == 0) {
				printk("WiFi connected\r\n");
                return 0;
            }
            printk("ERROR (%d): Did not get an IP address\r\n", ret);
            wifi_disconnect();
        } else {
            printk("ERROR (%d): WiFi connection failed\r\n", ret);
        }

        // Wait after each failed attempt
        k_sleep(K_SECONDS(NET_RETRY_DELAY_SEC));
    }

    return ret;
}

#ifdef CONFIG_GOLIOTH_AUTH_METHOD_CERT

// Read one DER object (certificate or key) from the storage partition. A DER
// object starts with a SEQUENCE tag (0x30) and its length, so we know how many
// bytes to read without storing the size separately. Returns its size.
static int read_der_from_storage(off_t offset, uint8_t *buf, size_t buf_size)
{
    const struct flash_area *fa;
    size_t hdr_len, body_len;
    int ret;

    ret = flash_area_open(PARTITION_ID(storage_partition), &fa);
    if (ret < 0) {
        return ret;
    }

    // Header: tag + length (short form, or 0x81/0x82 + 1 or 2 length bytes)
    ret = flash_area_read(fa, offset, buf, 4);
    if (ret < 0) {
        goto out;
    }
    if (buf[0] != 0x30) {
        ret = -ENOENT;      // Erased flash (0xFF) or not a DER object
        goto out;
    }
    if (buf[1] < 0x80) {
        hdr_len = 2;
        body_len = buf[1];
    } else if (buf[1] == 0x81) {
        hdr_len = 3;
        body_len = buf[2];
    } else if (buf[1] == 0x82) {
        hdr_len = 4;
        body_len = (buf[2] << 8) | buf[3];
    } else {
        ret = -EINVAL;
        goto out;
    }
    if (hdr_len + body_len > buf_size) {
        ret = -ENOMEM;
        goto out;
    }

    // Whole object
    ret = flash_area_read(fa, offset, buf, hdr_len + body_len);
    if (ret == 0) {
        ret = hdr_len + body_len;
    }

out:
    flash_area_close(fa);
    return ret;
}

// Certificate auth: Golioth CA certs from the SDK, device cert + key from flash
static int load_credentials(void)
{
    int cert_len, key_len;

    cert_len = read_der_from_storage(CRED_CERT_OFFSET, device_cert,
                                     sizeof(device_cert));
    key_len = read_der_from_storage(CRED_KEY_OFFSET, device_key,
                                    sizeof(device_key));
    if (cert_len < 0 || key_len < 0) {
        printk("ERROR: no device certificate/key in flash (%d, %d). "
               "Write them with esptool (see README).\r\n", cert_len, key_len);
        return -ENOENT;
    }
    printk("Loaded device certificate (%d bytes) and key (%d bytes)\r\n",
           cert_len, key_len);

    client_config.credentials.auth_type = GOLIOTH_TLS_AUTH_TYPE_PKI;
    client_config.credentials.pki = (struct golioth_pki_credential) {
        .ca_cert = golioth_ca,
        .ca_cert_len = sizeof(golioth_ca),
        .secondary_ca_cert = golioth_secondary_ca,
        .secondary_ca_cert_len = sizeof(golioth_secondary_ca),
        .public_cert = device_cert,
        .public_cert_len = cert_len,
        .private_key = device_key,
        .private_key_len = key_len,
    };

    return 0;
}

#else

// PSK auth: PSK-ID and PSK from the Golioth console, built into the image.
// Only for quick tests: every device needs its own PSK, so this image only
// works on one device.
static int load_credentials(void)
{
    static const char psk_id[] = CONFIG_APP_GOLIOTH_PSK_ID;
    static const char psk[] = CONFIG_APP_GOLIOTH_PSK;

    client_config.credentials.auth_type = GOLIOTH_TLS_AUTH_TYPE_PSK;
    client_config.credentials.psk = (struct golioth_psk_credential) {
        .psk_id = psk_id,
        .psk_id_len = sizeof(psk_id) - 1,
        .psk = psk,
        .psk_len = sizeof(psk) - 1,
    };

    return 0;
}

#endif

// Called by the Golioth client thread on connect/disconnect
static void on_client_event(struct golioth_client *client,
                            enum golioth_client_event event,
                            void *arg)
{
    if (event == GOLIOTH_CLIENT_EVENT_CONNECTED) {
        printk("Golioth: connected\r\n");
    } else {
        printk("Golioth: disconnected\r\n");
    }
}

// Called by fw_update.c whenever the OTA state changes (idle, downloading,
// downloaded, updating). The same state is reported to the Golioth console.
static void on_ota_state_change(enum golioth_ota_state state,
                                enum golioth_ota_reason reason,
                                void *arg)
{
    static const char *names[] = {"idle", "downloading", "downloaded", "updating"};

    if (state < ARRAY_SIZE(names)) {
        printk("OTA: state %s (reason %d)\r\n", names[state], reason);
    }
}

// Blink the LED NUM_BLINKS times, then pause: shows which version is running
static void blink_thread(void *p1, void *p2, void *p3)
{
    while (1) {
        for (int i = 0; i < NUM_BLINKS; i++) {
            gpio_pin_set_dt(&led, 1);
            k_msleep(100);
            gpio_pin_set_dt(&led, 0);
            k_msleep(100);
        }
        printk("v%s, uptime: %lld ms\r\n", FW_VERSION, k_uptime_get());
        k_msleep(5000);
    }
}

K_THREAD_DEFINE(blink_tid, BLINK_STACK_SIZE, blink_thread, NULL, NULL, NULL,
                BLINK_PRIORITY, 0, 1000);

/******************************************************************************
 * Main
 */

int main(void)
{
    int ret;
    struct golioth_client *client;

    printk("Golioth OTA demo, firmware v%s\r\n", FW_VERSION);

    // Initialize LED pin
    if (!gpio_is_ready_dt(&led)) {
        printk("ERROR: LED not ready\r\n");
        return 0;
    }
    gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	// Connect to WiFi
	wifi_init();

	// Connect to WiFi and get an IP address (with retries)
	ret = network_connect();
	if (ret < 0) {
		// Keep going: if this is a fresh update that can't get online,
        // fw_update.c rolls it back after GOLIOTH_FW_UPDATE_ROLLBACK_TIMER_S
        printk("ERROR (%d): WiFi connection failed\r\n", ret);
	}

    // Device identity: certificate + key (or PSK)
    ret = load_credentials();
    if (ret < 0) {
        return 0;
    }

    // Start the Golioth client: it runs in its own thread, opens a DTLS
    // session to coap.golioth.io and reconnects on its own if dropped
    client = golioth_client_create(&client_config);
    if (client == NULL) {
        printk("ERROR: could not create Golioth client\r\n");
        return 0;
    }
    golioth_client_register_event_callback(client, on_client_event, NULL);

    // Hand over to Golioth's OTA state machine (does not return). It:
    //  1. Confirms this image if it's a test boot and we reached Golioth
    //     (our health check), or rolls back if we can't within the timeout
    //  2. Observes the OTA manifest: the cloud pushes a notification when
    //     a new release is rolled out to this device (no polling)
    //  3. Downloads the new image block by block into slot 1, checks its
    //     SHA-256, marks it for a test boot and reboots into MCUboot
    golioth_fw_update_register_state_change_callback(on_ota_state_change, NULL);
    golioth_fw_update_run(client, FW_VERSION);

    return 0;
}
