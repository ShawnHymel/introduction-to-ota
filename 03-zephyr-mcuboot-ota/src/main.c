/**
 * OTA demo for the ESP32-S3 using Zephyr and MCUboot
 *
 * Port of the Arduino ESP32 OTA demo:
 *  - Connects to WiFi and answers to ota-demo.local (mDNS)
 *  - Accepts new images over WiFi with MCUmgr (SMP over UDP, port 1337)
 *  - On the first (test) boot of a new image, runs a health check (WiFi must
 *    connect) and confirms the image. If the check fails, it reboots without
 *    confirming so MCUboot reverts to the previous (known good) image.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/dns_sd.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt.h>

#include <zephyr/app_version.h>

// Settings (see Kconfig)
#define WIFI_SSID               CONFIG_APP_WIFI_SSID
#define WIFI_PASSWORD           CONFIG_APP_WIFI_PASSWORD
#define NUM_BLINKS              CONFIG_APP_NUM_BLINKS
#define HEALTH_CHECK_TIMEOUT_MS CONFIG_APP_HEALTH_CHECK_TIMEOUT_MS

// Firmware version comes from the VERSION file (also used to sign the image)
#define FW_VERSION              APP_VERSION_STRING

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

// Signal that we got an IP address
static K_SEM_DEFINE(ip_ready_sem, 0, 1);

// Network event callback
static struct net_mgmt_event_callback net_cb;

// Advertise the MCUmgr service over DNS-SD: _mcumgr._udp.local
DNS_SD_REGISTER_UDP_SERVICE(mcumgr_sd, CONFIG_NET_HOSTNAME, "_mcumgr",
                            "local", DNS_SD_EMPTY_TXT,
                            CONFIG_MCUMGR_TRANSPORT_UDP_PORT);

/******************************************************************************
 * Functions
 */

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

// Network event handler: give the semaphore when we get an IPv4 address
static void net_event_handler(struct net_mgmt_event_callback *cb,
			      uint64_t mgmt_event, struct net_if *iface)
{
	if (mgmt_event == NET_EVENT_IPV4_ADDR_ADD) {
		k_sem_give(&ip_ready_sem);
	}
}

// Start connecting to WiFi (non-blocking: IP address arrives via DHCP later)
static int wifi_connect(void)
{
	struct net_if *iface = net_if_get_wifi_sta();
	struct wifi_connect_req_params params = {
		.ssid = (const uint8_t *)WIFI_SSID,
		.ssid_length = strlen(WIFI_SSID),
		.psk = (const uint8_t *)WIFI_PASSWORD,
		.psk_length = strlen(WIFI_PASSWORD),
		.security = WIFI_SECURITY_TYPE_PSK,
		.channel = WIFI_CHANNEL_ANY,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
		.mfp = WIFI_MFP_OPTIONAL,
	};

	if (iface == NULL) {
		printk("ERROR: no WiFi interface\n");
		return -ENODEV;
	}

	return net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &params, sizeof(params));
}

// Print the IPv4 address of the WiFi interface
static void print_ip_address(void)
{
	struct net_if *iface = net_if_get_wifi_sta();
	char buf[NET_IPV4_ADDR_LEN];
	struct net_in_addr *addr;

	addr = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);

	if (addr == NULL) {
		printk("No IP address (WiFi not connected)\n");
		return;
	}

	net_addr_ntop(NET_AF_INET, addr, buf, sizeof(buf));
	printk("IP address: %s (%s.local)\n", buf, CONFIG_NET_HOSTNAME);
}

// Called once on first boot of a new OTA update. Can check sensors, etc. Most
// important: make sure you can receive a new OTA update in the future.
static bool ota_health_check(void)
{
	// Wait for WiFi to connect and get an IP address (print a dot each second)
	printk("Health check: waiting for WiFi");
	for (int i = 0; i < HEALTH_CHECK_TIMEOUT_MS / 1000; i++) {
		if (k_sem_take(&ip_ready_sem, K_MSEC(1000)) == 0) {
			printk(" OK after %d s\n", i + 1);

			// Print IP address (give the semaphore back for later)
			print_ip_address();
			k_sem_give(&ip_ready_sem);
			return true;
		}
		printk(".");
	}

	printk("\nERROR: No WiFi connection (timed out)\n");
	return false;
}

// Confirm image or roll back to known good if health check fails
static void ota_confirm_image(void)
{
	int ret;

	// With MCUboot's swap modes, the app always runs from the primary slot.
	// A new image is swapped in for a "test" boot and stays unconfirmed until
	// we say so. If we reboot without confirming, MCUboot swaps back.
	printk("App running from primary slot (swap type: %d)\n",
	       mcuboot_swap_type());

	// Image already confirmed (or flashed over USB): boot normally
	if (boot_is_img_confirmed()) {
		printk("Image confirmed, continuing to application\n");
		return;
	}

	// Image in probation (test boot): perform health checks
	if (ota_health_check()) {
		// If health check passes, mark image as valid
		ret = boot_write_img_confirmed();
		if (ret == 0) {
			printk("Health check OK: marking app as valid\n");
		} else {
			printk("ERROR (%d): could not confirm image\n", ret);
		}
	} else {
		// If health check fails, reboot without confirming. MCUboot
		// reverts to the previous (known good) image.
		printk("Health check FAILED: rolling back to previous version\n");
		blink_led(5, 50);
		sys_reboot(SYS_REBOOT_COLD);
	}
}

// MCUmgr image management callbacks (like ArduinoOTA onStart/onProgress/...)
static enum mgmt_cb_return ota_mgmt_cb(uint32_t event,
				       enum mgmt_cb_return prev_status,
				       int32_t *rc, uint16_t *group,
				       bool *abort_more, void *data,
				       size_t data_size)
{
	static bool led_state;

	switch (event) {

	// On OTA start: print message
	case MGMT_EVT_OP_IMG_MGMT_DFU_STARTED:
		printk("OTA: receiving new image...\n");
		break;

	// On OTA progress: flash LED
	case MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK:
		led_state = !led_state;
		gpio_pin_set_dt(&led, led_state);
		break;

	// On OTA end: image received and marked for test on next boot
	case MGMT_EVT_OP_IMG_MGMT_DFU_PENDING:
		printk("OTA: image received, waiting for reset...\n");
		gpio_pin_set_dt(&led, 0);
		break;

	// On OTA error/abort: print message
	case MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED:
		printk("ERROR: could not receive OTA image\n");
		gpio_pin_set_dt(&led, 0);
		break;

	default:
		break;
	}

	return MGMT_CB_OK;
}

static struct mgmt_callback ota_mgmt_callback = {
	.callback = ota_mgmt_cb,
	.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STARTED |
		    MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK |
		    MGMT_EVT_OP_IMG_MGMT_DFU_PENDING |
		    MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED,
};

/******************************************************************************
 * Main
 */

int main(void)
{
	int ret;

	// Initialize LED pin
	if (!gpio_is_ready_dt(&led)) {
		printk("ERROR: LED not ready\n");
		return 0;
	}
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	// Wait a few seconds so the USB serial monitor can connect
	k_msleep(5000);
	printk("\nOTA Demo (Zephyr + MCUboot)\n");

	// Initialize WiFi
	net_mgmt_init_event_callback(&net_cb, net_event_handler,
				     NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&net_cb);
	ret = wifi_connect();
	if (ret != 0) {
		printk("ERROR (%d): could not start WiFi connection\n", ret);
	}

	// Confirm application image or roll back to previous version
	ota_confirm_image();

	// Register OTA callback functions. The MCUmgr UDP transport starts
	// automatically once the network interface is up.
	mgmt_callback_register(&ota_mgmt_callback);

	while (1) {
		// Do something: blink the LED, print uptime and IP address
		blink_led(NUM_BLINKS, 100);
		printk("[v%s] Uptime: %lld ms\n", FW_VERSION, k_uptime_get());
		print_ip_address();

		// Wait some time
		k_msleep(1000);
	}

	return 0;
}
