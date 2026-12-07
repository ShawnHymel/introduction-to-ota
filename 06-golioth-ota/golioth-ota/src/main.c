// Standard libraries
#include <string.h>

// Zephyr libraries
#include <zephyr/app_version.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>

// Golioth Firmware SDK
#include <golioth/client.h>

// Custom libraries
#include "fw_update.h"
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID               CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD           CONFIG_APP_WIFI_PASSWORD
#define WIFI_TIMEOUT_SEC		CONFIG_APP_WIFI_TIMEOUT_SEC
#define NET_NUM_RETRIES			CONFIG_APP_NET_NUM_RETRIES
#define NET_RETRY_DELAY_SEC		CONFIG_APP_NET_RETRY_DELAY_SEC
#define NUM_BLINKS              CONFIG_APP_NUM_BLINKS

// Firmware version comes from the VERSION file (also used to sign the image)
// NOTE: Golioth compares this with the version listed in the release
#define FW_VERSION          	APP_VERSION_STRING

// Where the device certificate and key live in the storage partition
#define CRED_CERT_OFFSET        0x0000
#define CRED_KEY_OFFSET         0x1000
#define CRED_MAX_SIZE           2048

// OTA thread
#define OTA_STACK_SIZE          CONFIG_APP_OTA_THREAD_STACK_SIZE
#define OTA_PRIORITY            7

/******************************************************************************
 * Globals
 */

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

// Root CA certs that prove the authenticity of the Golioth servers
static const uint8_t golioth_ca[] = {
#include "golioth-systemclient-ca_crt.inc"
};
static const uint8_t golioth_secondary_ca[] = {
#include "golioth-systemclient-secondary_ca_crt.inc"
};

// This device's certificate and private key (read from flash at boot)
static uint8_t device_cert[CRED_MAX_SIZE];
static uint8_t device_key[CRED_MAX_SIZE];

// Golioth OTA thread data and stack
static struct k_thread ota_thread_data;
K_THREAD_STACK_DEFINE(ota_stack, OTA_STACK_SIZE);

// Golioth client settings
static struct golioth_client_config client_config;

/*******************************************************************************
 * Function declarations
 */

static void roll_back_on_failure(void);
static void blink_led(uint32_t num_blinks, uint32_t delay_ms);
static int network_connect(void);
static int read_der_from_storage(off_t offset, uint8_t *buf, size_t buf_size);
static int load_credentials(void);
static void ota_thread(void *p1, void *p2, void *p3);
static void on_client_event(struct golioth_client *client,
                            enum golioth_client_event event,
                            void *arg);
static void on_ota_state_change(enum golioth_ota_state state,
                                enum golioth_ota_reason reason,
                                void *arg);

/******************************************************************************
 * Functions
 */

// Fatal error before health check: roll back on unconfirmed image
// Better way to do this: feed a watchdog timer to prevent automatic reboot
static void roll_back_on_failure(void)
{
    if (!boot_is_img_confirmed()) {
        printk("Failure on unconfirmed image: rebooting to roll back\r\n");
        sys_reboot(SYS_REBOOT_COLD);
    }
}

// Blink LED a number of given times (blocking)
static void blink_led(uint32_t num_blinks, uint32_t delay_ms)
{
	for (uint32_t i = 0; i < num_blinks; i++) {
		gpio_pin_set_dt(&led, 1);
		k_msleep(delay_ms);
		gpio_pin_set_dt(&led, 0);
		k_msleep(delay_ms);
	}
}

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

// Manually read certificate or key from storage partition
static int read_der_from_storage(off_t offset, uint8_t *buf, size_t buf_size)
{
    const struct flash_area *fa;
    size_t hdr_len, body_len;
    int ret;

    // Open flash
    ret = flash_area_open(PARTITION_ID(storage_partition), &fa);
    if (ret < 0) {
        return ret;
    }

    // Read header: tag + length (short form or 0x81/0x82 + 1 or 2 length bytes)
    ret = flash_area_read(fa, offset, buf, 4);
    if (ret < 0) {
        goto out;
    }

    // Not a DER object
    if (buf[0] != 0x30) {
        ret = -ENOENT;
        goto out;
    }

    // Read body length (depending on header tag bytes)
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

    // Make sure we have enough room to read the cert/key
    if (hdr_len + body_len > buf_size) {
        ret = -ENOMEM;
        goto out;
    }

    // Copy the header and body to the buffer
    ret = flash_area_read(fa, offset, buf, hdr_len + body_len);
    if (ret == 0) {
        ret = hdr_len + body_len;
    }

    // Close the flash
out:
    flash_area_close(fa);

    return ret;
}

// Load the cert and key into the Golioth credentials struct
static int load_credentials(void)
{
    int cert_len;
    int key_len;

    // Read the cert and key from flash storage partition
    cert_len = read_der_from_storage(CRED_CERT_OFFSET, device_cert,
                                     sizeof(device_cert));
    key_len = read_der_from_storage(CRED_KEY_OFFSET, device_key,
                                    sizeof(device_key));
    if (cert_len < 0 || key_len < 0) {
        printk("ERROR: no device certificate/key in flash (%d, %d). "
               "Write them with esptool.\r\n", cert_len, key_len);
        return -ENOENT;
    }
    printk("Loaded device certificate (%d bytes) and key (%d bytes)\r\n",
           cert_len, 
           key_len);

    // Copy cert and key fields to Golioth credentials struct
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

// OTA thread: runs Golioth's firmware update state machine (never returns)
static void ota_thread(void *p1, void *p2, void *p3)
{
    struct golioth_client *client = p1;

    // Golioth OTA state machine: confirm image on test boot (health check),
    // watches OTA manifest, download image (if ready)
    golioth_fw_update_register_state_change_callback(on_ota_state_change, NULL);
    golioth_fw_update_run(client, FW_VERSION);
}

/*******************************************************************************
 * Callbacks
 */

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

// Called by fw_update.c, just report the state for now
static void on_ota_state_change(enum golioth_ota_state state,
                                enum golioth_ota_reason reason,
                                void *arg)
{
    static const char *names[] = {
        "idle", 
        "downloading", 
        "downloaded", 
        "updating"
    };

    if (state < ARRAY_SIZE(names)) {
        printk("OTA: state %s (reason %d)\r\n", names[state], reason);
    }
}

/******************************************************************************
 * Main
 */

int main(void)
{
    int ret;
    struct golioth_client *client;

    // Initialize LED pin
    if (!gpio_is_ready_dt(&led)) {
        printk("ERROR: LED not ready\r\n");
        roll_back_on_failure();
        return 0;
    }
    gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

    // Announce app name
    printk("Golioth OTA demo\r\n");

    // Initialize WiFi
	wifi_init();

    // Connect to WiFi (if failure, keep running app)
    ret = network_connect();
    if (ret < 0) {
        roll_back_on_failure();
        return 0;
    }

    // Load Golioth credentials
    ret = load_credentials();
    if (ret < 0) {
        roll_back_on_failure();
        return 0;
    }

    // Initialize Golioth client (maintains DTLS connection with servers)
    client = golioth_client_create(&client_config);
    if (client == NULL) {
        printk("ERROR: could not create Golioth client\r\n");
        roll_back_on_failure();
        return 0;
    }
    golioth_client_register_event_callback(client, on_client_event, NULL);

    // Run the Golioth OTA client in its own thread
    k_thread_create(&ota_thread_data, 
                    ota_stack, 
                    K_THREAD_STACK_SIZEOF(ota_stack),
                    ota_thread, 
                    client, 
                    NULL, 
                    NULL,
                    OTA_PRIORITY,
                    0, 
                    K_NO_WAIT);

    // Do forever
    while (1) {
        // Do something: blink the LED and print uptime
		blink_led(NUM_BLINKS, 100);
		printk("[v%s] Uptime: %lld ms\r\n", FW_VERSION, k_uptime_get());

		// Wait some time
		k_msleep(1000);
    }

    return 0;
}
