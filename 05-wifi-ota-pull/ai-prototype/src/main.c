/**
 * WiFi OTA pull demo for the ESP32-S3 using Zephyr and MCUboot
 *
 * The device checks a server for updates over HTTPS (TLS):
 *  - Every few minutes, downloads a small version file (e.g. "1.0.1")
 *  - If that version is newer than the running one, downloads the signed
 *    image straight into MCUboot's secondary slot, marks it for a test boot,
 *    and reboots
 *  - On the first (test) boot of a new image, runs a health check (WiFi up
 *    AND the update server reachable over HTTPS) and confirms the image. If
 *    the check fails, it reboots without confirming so MCUboot reverts.
 *
 * Works with GitHub Releases (".../releases/latest/download/<file>") or a
 * local HTTPS server (see tools/).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/app_version.h>
#include <zephyr/dfu/flash_img.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/reboot.h>

#include "https_get.h"
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID               CONFIG_APP_WIFI_SSID
#define WIFI_PSK                CONFIG_APP_WIFI_PASSWORD
#define NUM_BLINKS              CONFIG_APP_NUM_BLINKS
#define OTA_VERSION_URL         CONFIG_APP_OTA_VERSION_URL
#define OTA_IMAGE_URL           CONFIG_APP_OTA_IMAGE_URL
#define OTA_CHECK_INTERVAL_SEC  CONFIG_APP_OTA_CHECK_INTERVAL_SEC
#define NETWORK_TIMEOUT_SEC     30

// Firmware version comes from the VERSION file (also used to sign the image)
#define FW_VERSION              APP_VERSION_STRING

// Root CA certificates (DER format, from certs/ via CMakeLists.txt). The
// device only trusts servers whose certificate chains up to one of these.
// GitHub uses Sectigo (USERTrust) and DigiCert roots; we ship both families
// so a CA change doesn't lock the device out.
static const unsigned char ca_usertrust_ecc[] = {
#include "usertrust_ecc.der.inc"
};
static const unsigned char ca_usertrust_rsa[] = {
#include "usertrust_rsa.der.inc"
};
static const unsigned char ca_digicert_g2[] = {
#include "digicert_g2.der.inc"
};
static const unsigned char ca_digicert_g3[] = {
#include "digicert_g3.der.inc"
};
#ifdef HAVE_LOCAL_CA
static const unsigned char ca_local[] = {
#include "local_ca.der.inc"
};
#endif

// Security tags: one per CA certificate (any number works, must be unique)
enum {
    TAG_USERTRUST_ECC = 1,
    TAG_USERTRUST_RSA,
    TAG_DIGICERT_G2,
    TAG_DIGICERT_G3,
    TAG_LOCAL,
};

// List of tags passed to every HTTPS connection
static int sec_tags[] = {
    TAG_USERTRUST_ECC,
    TAG_USERTRUST_RSA,
    TAG_DIGICERT_G2,
    TAG_DIGICERT_G3,
#ifdef HAVE_LOCAL_CA
    TAG_LOCAL,
#endif
};

/******************************************************************************
 * Globals
 */

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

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

// Image download state
static struct flash_img_context flash_ctx;
static size_t download_last_percent;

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

// Register the root CA certificates with Zephyr's TLS credential store
static int register_ca_certs(void)
{
    int ret = 0;

    ret |= tls_credential_add(TAG_USERTRUST_ECC, TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_usertrust_ecc, sizeof(ca_usertrust_ecc));
    ret |= tls_credential_add(TAG_USERTRUST_RSA, TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_usertrust_rsa, sizeof(ca_usertrust_rsa));
    ret |= tls_credential_add(TAG_DIGICERT_G2, TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_digicert_g2, sizeof(ca_digicert_g2));
    ret |= tls_credential_add(TAG_DIGICERT_G3, TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_digicert_g3, sizeof(ca_digicert_g3));
#ifdef HAVE_LOCAL_CA
    ret |= tls_credential_add(TAG_LOCAL, TLS_CREDENTIAL_CA_CERTIFICATE,
                              ca_local, sizeof(ca_local));
#endif
    if (ret != 0) {
        printk("ERROR: could not register CA certificates\r\n");
        return -EINVAL;
    }

    return 0;
}

// Connect to WiFi and wait for an IP address
static bool network_connect(void)
{
    int ret;

    printk("Connecting to WiFi (%s)...\r\n", WIFI_SSID);
    ret = wifi_connect(WIFI_SSID, WIFI_PSK, K_SECONDS(NETWORK_TIMEOUT_SEC));
    if (ret != 0) {
        printk("ERROR (%d): WiFi connection failed\r\n", ret);
        return false;
    }

    ret = wifi_wait_for_ip_addr(K_SECONDS(NETWORK_TIMEOUT_SEC));
    if (ret != 0) {
        printk("ERROR (%d): did not get an IP address\r\n", ret);
        return false;
    }

    return true;
}

// Body callback: collect the (small) version file into version_buf
static int version_data_cb(const uint8_t *data, size_t len, size_t total_len,
                           void *user_data)
{
    if (version_len + len >= sizeof(version_buf)) {
        printk("ERROR: version file too long\r\n");
        return -ENOMEM;
    }
    memcpy(&version_buf[version_len], data, len);
    version_len += len;
    version_buf[version_len] = '\0';

    return 0;
}

// Download the version file and parse "major.minor.patch"
static int fetch_remote_version(int *major, int *minor, int *patch)
{
    int ret;

    version_len = 0;
    version_buf[0] = '\0';

    printk("OTA: checking %s\r\n", OTA_VERSION_URL);
    ret = https_get(OTA_VERSION_URL, sec_tags, ARRAY_SIZE(sec_tags),
                    version_data_cb, NULL);
    if (ret < 0) {
        printk("ERROR (%d): could not get version file\r\n", ret);
        return ret;
    }

    if (sscanf(version_buf, "%d.%d.%d", major, minor, patch) != 3) {
        printk("ERROR: bad version file contents: \"%s\"\r\n", version_buf);
        return -EINVAL;
    }

    return 0;
}

// Body callback: write each piece of the image to the secondary slot
static int image_data_cb(const uint8_t *data, size_t len, size_t total_len,
                         void *user_data)
{
    size_t written;
    size_t percent;
    int ret;

    // Make sure the image fits before writing anything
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

    // Show progress every 10% and flash the LED
    written = flash_img_bytes_written(&flash_ctx);
    if (total_len > 0) {
        percent = (written * 100) / total_len;
        if (percent >= download_last_percent + 10) {
            download_last_percent = percent - (percent % 10);
            printk("OTA: %zu%% (%zu / %zu bytes)\r\n", percent, written,
                   total_len);
            gpio_pin_toggle_dt(&led);
        }
    }

    return 0;
}

// Download the signed image into slot 1 and mark it for a test boot
static int download_image(void)
{
    int ret;

    // Start writing at the beginning of the secondary slot
    ret = flash_img_init(&flash_ctx);
    if (ret != 0) {
        printk("ERROR (%d): could not open slot 1\r\n", ret);
        return ret;
    }
    download_last_percent = 0;

    printk("OTA: downloading %s\r\n", OTA_IMAGE_URL);
    ret = https_get(OTA_IMAGE_URL, sec_tags, ARRAY_SIZE(sec_tags),
                    image_data_cb, NULL);
    gpio_pin_set_dt(&led, 0);
    if (ret < 0) {
        printk("ERROR (%d): image download failed\r\n", ret);
        return ret;
    }

    // Write whatever is left in the buffer
    ret = flash_img_buffered_write(&flash_ctx, NULL, 0, true);
    if (ret != 0) {
        printk("ERROR (%d): final flash write failed\r\n", ret);
        return ret;
    }
    printk("OTA: download complete (%zu bytes)\r\n",
           flash_img_bytes_written(&flash_ctx));

    // Tell MCUboot to test this image on the next boot (same as
    // "smpmgr image state-write" in the push demos)
    ret = boot_request_upgrade(BOOT_UPGRADE_TEST);
    if (ret != 0) {
        printk("ERROR (%d): could not mark image for test\r\n", ret);
        return ret;
    }

    return 0;
}

// Return true if slot 1 already holds an image with the given version. After a
// failed health check, MCUboot swaps the bad image back into slot 1, so this
// stops the device from downloading the same bad version over and over.
static bool slot1_has_version(int major, int minor, int patch)
{
    const struct flash_area *fa;
    struct image_header_start hdr;
    bool found = false;

    if (flash_area_open(PARTITION_ID(slot1_partition), &fa) != 0) {
        return false;
    }

    // swap-using-offset may store the image one sector (4 kB) into the slot
    for (off_t offset = 0; offset <= 0x1000; offset += 0x1000) {
        if (flash_area_read(fa, offset, &hdr, sizeof(hdr)) != 0) {
            break;
        }
        if (hdr.magic == IMAGE_MAGIC && hdr.ver_major == major &&
            hdr.ver_minor == minor && hdr.ver_revision == patch) {
            found = true;
            break;
        }
    }
    flash_area_close(fa);

    return found;
}

// Check the server for a newer version; download and reboot if there is one
static void ota_check_for_update(void)
{
    int major, minor, patch;
    int ret;

    ret = fetch_remote_version(&major, &minor, &patch);
    if (ret < 0) {
        return;
    }

    // Compare remote version with ours (from the VERSION file)
    printk("OTA: server has v%d.%d.%d, running v%s\r\n", major, minor, patch,
           FW_VERSION);
    if (major < APP_VERSION_MAJOR ||
        (major == APP_VERSION_MAJOR && minor < APP_VERSION_MINOR) ||
        (major == APP_VERSION_MAJOR && minor == APP_VERSION_MINOR &&
         patch <= APP_PATCHLEVEL)) {
        printk("OTA: up to date\r\n");
        return;
    }

    // Already tried this version and it failed the health check (rolled back)
    if (slot1_has_version(major, minor, patch)) {
        printk("OTA: v%d.%d.%d was already tried and rolled back, skipping\r\n",
               major, minor, patch);
        return;
    }

    // Newer version available: download it, then reboot into it
    ret = download_image();
    if (ret < 0) {
        return;
    }
    printk("OTA: rebooting into new image...\r\n");
    k_msleep(1000);
    sys_reboot(SYS_REBOOT_COLD);
}

// Called once on first boot of a new OTA update. Can check sensors, etc. Most
// important: make sure you can receive a new OTA update in the future.
static bool ota_health_check(bool network_ok)
{
    int major, minor, patch;

    // WiFi must be up
    if (!network_ok) {
        printk("Health check: no network\r\n");
        return false;
    }

    // The update server must be reachable over HTTPS (this also proves the
    // new image's certificates and TLS settings work)
    if (fetch_remote_version(&major, &minor, &patch) != 0) {
        printk("Health check: update server not reachable\r\n");
        return false;
    }

    return true;
}

// Confirm image or roll back to known good if health check fails
static void ota_confirm_image(bool network_ok)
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
    if (ota_health_check(network_ok)) {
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

/******************************************************************************
 * Main
 */

int main(void)
{
    bool network_ok;
    int64_t next_check_ms;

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

    // Trust these root CAs for HTTPS
    if (register_ca_certs() != 0) {
        roll_back_on_failure();
        return 0;
    }

    // Connect to WiFi
    wifi_init();
    network_ok = network_connect();

    // Confirm application image or roll back to previous version
    ota_confirm_image(network_ok);

    // Check for an update right away, then every OTA_CHECK_INTERVAL_SEC
    next_check_ms = k_uptime_get();
    while (1) {
        if (k_uptime_get() >= next_check_ms) {
            ota_check_for_update();
            next_check_ms = k_uptime_get() + OTA_CHECK_INTERVAL_SEC * 1000;
        }

        // Do something: blink the LED and print uptime
        blink_led(NUM_BLINKS, 100);
        printk("[v%s] Uptime: %lld ms\r\n", FW_VERSION, k_uptime_get());

        // Wait some time
        k_msleep(1000);
    }

    return 0;
}
