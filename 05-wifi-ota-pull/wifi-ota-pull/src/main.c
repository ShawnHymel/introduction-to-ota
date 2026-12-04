// Standard libraries
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Zephyr libraries
#include <zephyr/app_version.h>
#include <zephyr/dfu/flash_img.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>

// Custom libraries
#include "https_get.h"
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID				CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD			CONFIG_APP_WIFI_PASSWORD
#define WIFI_TIMEOUT_SEC		CONFIG_APP_WIFI_TIMEOUT_SEC
#define NUM_BLINKS				CONFIG_APP_NUM_BLINKS
#define OTA_VERSION_URL			CONFIG_APP_OTA_VERSION_URL
#define OTA_IMAGE_URL			CONFIG_APP_OTA_IMAGE_URL
#define OTA_CHECK_INTERVAL_SEC	CONFIG_APP_OTA_CHECK_INTERVAL_SEC
#define NET_NUM_RETRIES			CONFIG_APP_NET_NUM_RETRIES
#define NET_RETRY_DELAY_SEC		CONFIG_APP_NET_RETRY_DELAY_SEC

// Firmware version comes from the VERSION file (also used to sign the image)
#define FW_VERSION				APP_VERSION_STRING

/******************************************************************************
 * Globals
 */

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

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

// Test: local CA certificate for testing
#ifdef HAVE_LOCAL_CA
static const unsigned char ca_local[] = {
#include "local_ca.der.inc"
};
#endif  

// Security tags: one unique ID per CA certificate
static int sec_tags[] = {
    1, 2, 3, 4, 5,
#ifdef HAVE_LOCAL_CA
    6,
#endif
};

// Version file contents (e.g. "1.0.1\n")
static char version_buf[32];
static size_t version_len;

// Start of an MCUboot image header (see bootutil/image.h in MCUboot)
#define IMAGE_MAGIC             0x96f3b83d
struct image_header_start {
	uint32_t magic;
	uint32_t load_addr;
	uint16_t hdr_size;
	uint16_t protect_tlv_size;
	uint32_t img_size;
	uint32_t flags;
	uint8_t ver_major;
	uint8_t ver_minor;
	uint16_t ver_revision;
} __packed;

// Flash context (for writing to MCUboot slot 1)
static struct flash_img_context flash_ctx;

/*******************************************************************************
 * Function declarations
 */

static void roll_back_on_failure(void);
static void blink_led(uint32_t num_blinks, uint32_t delay_ms);
static int network_connect(void);
static bool ota_health_check();
static void ota_confirm_image(void);
static int fetch_remote_version(int *major, int *minor, int *patch);
static int download_image(void);
static bool slot_1_has_version(int major, int minor, int patch);
static void ota_check_for_update(void);
static int version_data_cb(const uint8_t *data, 
						   size_t len, 
						   size_t total_len,
						   void *user_data);
static int image_data_cb(const uint8_t *data, 
						 size_t len, 
						 size_t total_len,
						 void *user_data);

/*******************************************************************************
 * Function definitions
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


// Called once on first boot of a new OTA update. Can check sensors, etc. Most
// important: make sure you can receive a new OTA update in the future.
static bool ota_health_check()
{
	int major, minor, patch;

	// Make sure we have an IP address
	// If we're not on the network, we can't get another update
	struct net_if *iface = net_if_get_wifi_sta();
	if (net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) == NULL) {
		return false;
	}

	// Try a few times to reach the HTTPS OTA server (check cert and TLS)
    for (int i = 0; i < NET_NUM_RETRIES; i++) {
        if (fetch_remote_version(&major, &minor, &patch) == 0) {
            return true;
        }
        k_sleep(K_SECONDS(NET_RETRY_DELAY_SEC * i));
    }
    printk("ERROR: update server not reachable\r\n");

	return true;
}

// Confirm image or roll back to known good if health check fails
static void ota_confirm_image(void)
{
	int ret;

	// With MCUboot, the app always runs from the primary slot
	printk("App running from primary slot (swap type %d)\r\n",
		   mcuboot_swap_type());

	// If the image is already confirmed (or flashed over USB), boot normally
	if (boot_is_img_confirmed()) {
		printk("Image confirmed, continuing to application\r\n");
		return;
	}

	// Image in probation (test boot): perform health checks
	if (ota_health_check()) {
		// If health check passes, mark image as valid (confirmed)
		ret = boot_write_img_confirmed();
		if (ret == 0) {
			printk("Health check OK: marking app as valid\r\n");
		} else {
			printk("ERROR (%d): could not confirm image, revert on reset\r\n",
				   ret);
		}
	} else {
		// If health check fails, roll back to known good version
		printk("Health check FAILED: rolling back to previous version\r\n");
		blink_led(5, 50);
		sys_reboot(SYS_REBOOT_COLD);
	}
}

// Download the version file and parse "major.minor.patch"
static int fetch_remote_version(int *major, int *minor, int *patch)
{
	int ret;

	// Clear the global version buffer
	version_len = 0;
	version_buf[0] = '\0';

	// Perform the HTTPS GET request to retrieve the version file
	printk("OTA: checking %s\r\n", OTA_VERSION_URL);
	ret = https_get(OTA_VERSION_URL, 
					sec_tags, 
					ARRAY_SIZE(sec_tags),
					version_data_cb, 
					NULL);
	if (ret < 0) {
		printk("ERROR (%d): could not get version file\r\n", ret);
		return ret;
	}

	// Parse the version file into the major.minor.patch output parameters
	if (sscanf(version_buf, "%d.%d.%d", major, minor, patch) != 3) {
		printk("ERROR: bad version file contents: \"%s\"\r\n", version_buf);
		return -EINVAL;
	}

	return 0;
}

// Download the signed image into slot 1 and mark it for a test boot
static int download_image(void)
{
	int ret;

	// Initialize the context for writing to slot 1 in flash
	ret = flash_img_init(&flash_ctx);
	if (ret != 0) {
		printk("ERROR (%d): could not open slot 1\r\n", ret);
		return ret;
	}

	// Send HTTPS GET request to download image data from server
	printk("OTA: downloading %s\r\n", OTA_IMAGE_URL);
	ret = https_get(OTA_IMAGE_URL, 
					sec_tags, 
					ARRAY_SIZE(sec_tags),
					image_data_cb, NULL);
	gpio_pin_set_dt(&led, 0);
	if (ret < 0) {
		printk("ERROR (%d): image download failed\r\n", ret);
		return ret;
	}

	// The callback handles most of the writes, make sure we write the rest
	ret = flash_img_buffered_write(&flash_ctx, NULL, 0, true);
	if (ret != 0) {
		printk("ERROR (%d): final flash write failed\r\n", ret);
		return ret;
	}
	printk("OTA: download complete (%zu bytes)\r\n",
		   flash_img_bytes_written(&flash_ctx));

	// Mark the image as pending so it boots next reset (in probation mode)
	ret = boot_request_upgrade(BOOT_UPGRADE_TEST);
	if (ret != 0) {
		printk("ERROR (%d): could not mark image for test\r\n", ret);
		return ret;
	}

	return 0;
}

// Return true if slot 1 already holds an image with the given version
static bool slot_1_has_version(int major, int minor, int patch)
{
	const struct flash_area *fa;
	struct image_header_start hdr;
	bool found = false;

	// Get flash area
	if (flash_area_open(PARTITION_ID(slot1_partition), &fa) != 0) {
		return false;
	}

	// Downloaded image sits at offset 0x1000, after reboot/swap, that image
	// is moved to offset 0x0, so we try reading the header from both
	for (off_t offset = 0; offset <= 0x1000; offset += 0x1000) {
		// Read potential header info from image
		if (flash_area_read(fa, offset, &hdr, sizeof(hdr)) != 0) {
			break;
		}

		// Say we found version info if we can parse it from the header
		if (hdr.magic == IMAGE_MAGIC && hdr.ver_major == major &&
			hdr.ver_minor == minor && hdr.ver_revision == patch) {
			found = true;
			break;
		}
	}

	// Close the flash area
	flash_area_close(fa);

	return found;
}

// Check the server for a newer version, download and reboot if there is one
static void ota_check_for_update(void)
{
	int major, minor, patch;
	int ret;

	// Download and parse the version file from the server
	ret = fetch_remote_version(&major, &minor, &patch);
	if (ret < 0) {
		return;
	}

	// Compare remote version with ours
	printk("OTA: app currently running is v%s, server has v%d.%d.%d\r\n",
		   FW_VERSION,
		   major, 
		   minor, 
		   patch);
	if (major < APP_VERSION_MAJOR ||
		(major == APP_VERSION_MAJOR && minor < APP_VERSION_MINOR) ||
		(major == APP_VERSION_MAJOR && minor == APP_VERSION_MINOR &&
		 patch <= APP_PATCHLEVEL)) {
		printk("OTA: app is up to date\r\n");
		return;
	}

	// Already tried this version and it failed the health check (rolled back)
	// Prevents getting caught in a download-reboot-rollback loop
	if (slot_1_has_version(major, minor, patch)) {
		printk("OTA: v%d.%d.%d was already tried and rolled back, skipping\r\n",
			   major, 
			   minor, 
			   patch);
		return;
	}

	// Newer version available: download it and mark it as pending
	ret = download_image();
	if (ret < 0) {
		return;
	}

	// Reboot
	printk("OTA: rebooting into new image...\r\n");
	k_msleep(1000);
	sys_reboot(SYS_REBOOT_COLD);
}

/*******************************************************************************
 * Callback definitions
 */

// HTTPS GET callback: collect the version file info into the global version_buf
static int version_data_cb(const uint8_t *data, 
						   size_t len, 
						   size_t total_len,
						   void *user_data)
{
	// If the version file is too big, throw an error
	if (version_len + len >= sizeof(version_buf)) {
		printk("ERROR: version file too long\r\n");
		return -ENOMEM;
	}

	// Copy the received data chunk into the buffer
	memcpy(&version_buf[version_len], data, len);
	version_len += len;

	// Make sure to null terminate the string
	version_buf[version_len] = '\0';

	return 0;
}


// HTTPS GET callback: write each piece of the image to MCUboot slot 1
static int image_data_cb(const uint8_t *data, 
						 size_t len, 
						 size_t total_len,
						 void *user_data)
{
	size_t written;
	int ret;

	// Make sure the image fits before
	if (total_len > PARTITION_SIZE(slot1_partition)) {
		printk("ERROR: image (%zu bytes) is larger than slot 1\r\n",
			   total_len);
		return -EFBIG;
	}

	// Write to flash (buffered: flash needs aligned writes)
	ret = flash_img_buffered_write(&flash_ctx, data, len, false);
	if (ret != 0) {
		printk("ERROR (%d): flash write failed\r\n", ret);
		return ret;
	}

	// Show progress and flash the LED on every chunk
	written = flash_img_bytes_written(&flash_ctx);
	if (total_len > 0) {
		printk("OTA: %zu%%\r\n", (written * 100) / total_len);
	}
	gpio_pin_toggle_dt(&led);

	return 0;
}

/******************************************************************************
 * Main
 */

int main(void)
{
	int ret;
	int64_t timestamp_ms;

	// Initialize LED pin
	if (!gpio_is_ready_dt(&led)) {
		printk("ERROR: LED not ready\r\n");
		roll_back_on_failure();
		return 0;
	}
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	// Wait a few seconds so the USB serial monitor can connect
	k_msleep(5000);
	printk("\r\nWiFi OTA Pull Demo (v%s)\r\n", FW_VERSION);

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
#ifdef HAVE_LOCAL_CA
	ret |= tls_credential_add(sec_tags[5], TLS_CREDENTIAL_CA_CERTIFICATE,
							  ca_local, sizeof(ca_local));
#endif
	if (ret != 0) {
		printk("ERROR: could not register CA certificates\r\n");
		roll_back_on_failure();
		return 0;
	}

	// Connect to WiFi
	wifi_init();

	// Connect to WiFi and get an IP address (with retries)
	ret = network_connect();
	if (ret < 0) {
		roll_back_on_failure();
		return 0;
	}

	// Confirm application image or roll back to previous version
	ota_confirm_image();

	// Do forever: check for updates every now and then, do some work
	timestamp_ms = k_uptime_get();
	while (1) {
		// Check for updates every now and then (could also use a thread)
		if (k_uptime_get() - timestamp_ms >= OTA_CHECK_INTERVAL_SEC * 1000LL) {
			timestamp_ms = k_uptime_get();
			ota_check_for_update();
		}

		// Do something: blink the LED and print uptime
		blink_led(NUM_BLINKS, 100);
		printk("[v%s] Uptime: %lld ms\r\n", FW_VERSION, k_uptime_get());

		// Wait some time
		k_msleep(1000);
	}

	return 0;
}
