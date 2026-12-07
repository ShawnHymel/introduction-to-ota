#include <stdio.h>
#include <string.h>

// From WiFi demo
#include <zephyr/kernel.h>
// #include <zephyr/net/socket.h>

// Added for OTA demo
#include <zephyr/app_version.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/net/net_if.h>
#include <zephyr/sys/reboot.h>

// Custom libraries
#include "wifi.h"

// Settings (from Kconfig file)
#define WIFI_SSID           	CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD       	CONFIG_APP_WIFI_PASSWORD
#define WIFI_TIMEOUT_SEC    	CONFIG_APP_WIFI_TIMEOUT_SEC
#define NET_NUM_RETRIES			CONFIG_APP_NET_NUM_RETRIES
#define NET_RETRY_DELAY_SEC		CONFIG_APP_NET_RETRY_DELAY_SEC
#define NUM_BLINKS          	CONFIG_APP_NUM_BLINKS

// Firmware version comes from the VERSION file (also used to sign the image)
#define FW_VERSION          	APP_VERSION_STRING

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

// Set while the OTA upload is in progress
static volatile bool ota_in_progress = false;

/*******************************************************************************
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

// Print the IPv4 address of the WiFi interface
static void print_ip_address(void)
{
	struct net_if *iface = net_if_get_wifi_sta();
	char buf[NET_IPV4_ADDR_LEN];
	struct net_in_addr *addr;

	// Get the IPv4 address
	addr = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
	if (addr == NULL) {
		printk("No IP address (WiFi not connected)\n");
		return;
	}

	// Print the address
	net_addr_ntop(NET_AF_INET, addr, buf, sizeof(buf));
	printk("IP address: %s (%s.local)\n", buf, CONFIG_NET_HOSTNAME);
}

// Called once on first boot of a new OTA update. Can check sensors, etc. Most
// important: make sure you can receive a new OTA update in the future.
static bool ota_health_check()
{
	// Make sure we have an IP address
	// If we're not on the network, we can't get another update
	struct net_if *iface = net_if_get_wifi_sta();
	if (net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) == NULL) {
		return false;
	}

	// TODO: perform any other health checks (sensors, etc.)

	return true;
}

// Confirm image or roll back to known good if health check fails
static void ota_confirm_image()
{
	int ret;

	// With MCUboot, the app always runs from the primary slot
	printk("App running from primary slot (swap type %d)\r\n", 
		   mcuboot_swap_type());

	// If the image is already confirmed (or flashed over USB), boot nornmally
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

/*******************************************************************************
 * Callbacks
 */

// Handle MCUmgr image management callback events
static enum mgmt_cb_return ota_mgmt_handler(uint32_t event,
											enum mgmt_cb_return prev_status,
											int32_t *rc, uint16_t *group,
											bool *abort_more, void *data,
											size_t data_size)
{
	static bool led_state;

	// Handle each event
	switch (event) {
		// On OTA start: print message
		case MGMT_EVT_OP_IMG_MGMT_DFU_STARTED:
			ota_in_progress = true;
			printk("OTA: receiving new image...\n");
			break;

		// On OTA progress (each chunk written to flash): flash LED
		case MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK_WRITE_COMPLETE:
			led_state = !led_state;
			gpio_pin_set_dt(&led, led_state);
			break;

		// On OTA end: image received and marked for test on next boot
		case MGMT_EVT_OP_IMG_MGMT_DFU_PENDING:
			ota_in_progress = false;
			printk("OTA: image received, waiting for reset...\n");
			gpio_pin_set_dt(&led, 0);
			break;

		// On OTA error/abort: print message
		case MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED:
			ota_in_progress = false;
			printk("ERROR: could not receive OTA image\n");
			gpio_pin_set_dt(&led, 0);
			break;

		default:
			break;
	}

	return MGMT_CB_OK;
}

// Callback registration record for the OTA management function
static struct mgmt_callback ota_mgmt_cb = {
	.callback = ota_mgmt_handler,
	.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STARTED |
			MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK_WRITE_COMPLETE |
			MGMT_EVT_OP_IMG_MGMT_DFU_PENDING |
			MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED,
};

/*******************************************************************************
 * Main
 */

int main(void)
{
	int ret;

	// Initialize LED pin
	if (!gpio_is_ready_dt(&led)) {
		printk("ERROR: LED not ready\n");
		roll_back_on_failure();
		return 0;
	}
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	// Announce app name
	printk("WiFi OTA Push Demo\r\n");

	// Initialize WiFi
	wifi_init();

	// Connect to WiFi and get an IP address (with retries)
	ret = network_connect();
	if (ret < 0) {
		roll_back_on_failure();
		return 0;
	}

	// Run the OTA image check, confirm the image if the checks pass
	ota_confirm_image();

	// Register OTA callback
	mgmt_callback_register(&ota_mgmt_cb);

	// Do forever
	while (1) {
		// Do something: blink the LED, print uptime and IP address
		if (!ota_in_progress) {
			blink_led(NUM_BLINKS, 100);
			printk("[v%s] Uptime: %lld ms\r\n", FW_VERSION, k_uptime_get());
			print_ip_address();
		}

		// Wait some time
		k_msleep(1000);
	}

	return 0;
}