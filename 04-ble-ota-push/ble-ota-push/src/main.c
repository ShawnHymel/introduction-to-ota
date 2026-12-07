#include <zephyr/app_version.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/transport/smp_bt.h>
#include <zephyr/sys/reboot.h>

// Settings (from Kconfig file)
#define NUM_BLINKS          CONFIG_APP_NUM_BLINKS
#define UPDATE_WINDOW_SEC	CONFIG_APP_UPDATE_WINDOW_SEC

// Firmware version comes from the VERSION file (also used to sign the image)
#define FW_VERSION			APP_VERSION_STRING

/******************************************************************************
 * Globals
 */

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

// Update button (sw0 alias in app.overlay)
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static struct gpio_callback button_cb_data;

// BLE advertising and uploads are only accepted while the update window is open
static volatile bool update_window_open;

// Set while the OTA upload is in progress
static volatile bool ota_in_progress = false;

// BLE advertising data: flags and the SMP service UUID
static const struct bt_data bt_ad_data[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, SMP_BT_SVC_UUID_VAL),
};

// BLE scan response data: device name
static const struct bt_data bt_scan_data[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

// Work items to open and close the update window outside the ISR
static struct k_work window_open_work;
static struct k_work_delayable window_close_work;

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

// BLE helper function: disconnect one connection (called by bt_conn_foreach())
static void disconnect_conn(struct bt_conn *conn, void *user_data)
{
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

// Called once on first boot of a new OTA update. Can check sensors, etc. Most
// important: make sure you can receive a new OTA update in the future.
static bool ota_health_check()
{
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

/******************************************************************************
 * Callbacks
 */

// ISR: update button pressed, open or extend the update window
static void button_isr(const struct device *dev, struct gpio_callback *cb,
			   uint32_t pins)
{
	k_work_reschedule(&window_close_work, K_SECONDS(UPDATE_WINDOW_SEC));
	k_work_submit(&window_open_work);
}

// Bluetooth connection opened
static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		printk("BLE: connection failed (0x%02x %s)\r\n",
			   err, 
			   bt_hci_err_to_str(err));
	} else {
		printk("BLE: connected\r\n");
	}
}

// Bluetooth connection closed
static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("BLE: disconnected (0x%02x %s)\r\n",
		   reason, 
		   bt_hci_err_to_str(reason));
}

// Connection slot freed: advertise again if the update window is still open
// This prevents us from having to press the button for every SMP command
static void on_recycled(void)
{
	int ret;

	// Advertise again if the update window is open
	if (update_window_open) {
		ret = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1,
					bt_ad_data, ARRAY_SIZE(bt_ad_data),
					bt_scan_data, ARRAY_SIZE(bt_scan_data));
		if (ret != 0 && ret != -EALREADY) {
			// Close the window immediately
			printk("ERROR (%d): BLE could not restart advertising\r\n", ret);
			k_work_reschedule(&window_close_work, K_NO_WAIT);
		} else {
			printk("BLE: connection recycled. Advertising again.\r\n");
		}
	}
}

// Callback registration record for Bluetooth functionality
BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = on_connected,
	.disconnected = on_disconnected,
	.recycled = on_recycled,
};

// Work handler: start BLE advertising and open update window
static void window_open_handler(struct k_work *work)
{
	int ret;

	// Do nothing if the window is already open (timer was just extended)
	if (update_window_open) {
		return;
	}

	// Start BLE advertising
	ret = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1,
						  bt_ad_data, 
						  ARRAY_SIZE(bt_ad_data),
						  bt_scan_data, 
						  ARRAY_SIZE(bt_scan_data));
	if (ret != 0 && ret != -EALREADY) {
		// Leave the window closed so the next button press tries again
		printk("ERROR (%d): BLE not advertising, update window not opened\r\n",
			   ret);
		k_work_cancel_delayable(&window_close_work);
		return;
	}

	// Open the update window
	update_window_open = true;
	gpio_pin_set_dt(&led, 1);
	printk("Update window open: advertising as %s\r\n", CONFIG_BT_DEVICE_NAME);
}

// Work handler: update window timed out
static void window_close_handler(struct k_work *work)
{
	int ret;

	// Do not cut off an upload in progress, check again later
	if (ota_in_progress) {
		k_work_reschedule(&window_close_work, K_SECONDS(5));
		return;
	}

	// Close the update window
	update_window_open = false;
	gpio_pin_set_dt(&led, 0);
	printk("BLE: update window closed\r\n");

	// Stop BLE advertising
	ret = bt_le_adv_stop();
	if (ret != 0) {
		printk("ERROR (%d): could not stop advertising\r\n", ret);
	} else {
		printk("BLE: advertising stopped\r\n");
	}

	// Disconnect all active connections
	bt_conn_foreach(BT_CONN_TYPE_LE, disconnect_conn, NULL);
}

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
			gpio_pin_set_dt(&led, 1);
			break;

		// On OTA error/abort: print message
		case MGMT_EVT_OP_IMG_MGMT_DFU_STOPPED:
			ota_in_progress = false;
			printk("ERROR: could not receive OTA image\n");
			gpio_pin_set_dt(&led, 1);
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

/******************************************************************************
 * Main
 */

int main(void)
{
	int ret;

	// Initialize LED pin
	if (!gpio_is_ready_dt(&led)) {
		printk("ERROR: LED not ready\r\n");
		roll_back_on_failure();
		return 0;
	}
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);


	// Check if update button devicetree entry is valid
	if (!gpio_is_ready_dt(&button)) {
		printk("ERROR: update button not ready\r\n");
		roll_back_on_failure();
		return 0;
	}

	// Enable Bluetooth. Do not start advertising until button is pressed.
	ret = bt_enable(NULL);
	if (ret != 0) {
		printk("ERROR (%d): Bluetooth init failed\r\n", ret);
		roll_back_on_failure();
		return 0;
	}

	// Configure update button pin as input
	ret = gpio_pin_configure_dt(&button, GPIO_INPUT);
	if (ret != 0) {
		printk("ERROR (%d): could not configure button\r\n", ret);
		roll_back_on_failure();
		return 0;
	}

	// Configure interrupt on update button pin (on button press)
	ret = gpio_pin_interrupt_configure_dt(&button, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret != 0) {
		printk("ERROR (%d): could not configure button interrupt\r\n", ret);
		roll_back_on_failure();
		return 0;
	}

	// Initialize work queue items
	k_work_init(&window_open_work, window_open_handler);
	k_work_init_delayable(&window_close_work, window_close_handler);

	// Connect callback (ISR) to interrupt source
	gpio_init_callback(&button_cb_data, button_isr, BIT(button.pin));
	gpio_add_callback(button.port, &button_cb_data);

	// Register OTA callback
	mgmt_callback_register(&ota_mgmt_cb);

	// Confirm application image or roll back to previous version
	ota_confirm_image();

	// Do forever
	while (1) {
		// Do something if we're not updating firmware
		if (!ota_in_progress && !update_window_open) {
			blink_led(NUM_BLINKS, 100);
			printk("[v%s] Uptime: %lld ms\r\n", FW_VERSION, k_uptime_get());
		}

		// Wait some time
		k_msleep(1000);
	}

	return 0;
}
