/**
 * BLE OTA push demo for the ESP32-S3 using Zephyr and MCUboot
 *
 * Same OTA flow as the WiFi demo, but MCUmgr (SMP) runs over Bluetooth LE:
 *  - Advertises as "ota-demo" with the SMP GATT service
 *  - Accepts new images over BLE with MCUmgr (e.g. smpmgr --ble ota-demo)
 *  - On the first (test) boot of a new image, runs a health check (Bluetooth
 *    must be up and advertising) and confirms the image. If the check fails,
 *    it reboots without confirming so MCUboot reverts to the previous image.
 */

#include <zephyr/app_version.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/transport/smp_bt.h>
#include <zephyr/sys/reboot.h>

// Settings (see Kconfig)
#define NUM_BLINKS              CONFIG_APP_NUM_BLINKS

// Firmware version comes from the VERSION file (also used to sign the image)
#define FW_VERSION              APP_VERSION_STRING

/******************************************************************************
 * Globals
 */

// LED (led0 alias in the board's devicetree)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

// Set while an OTA upload is in progress (written by the MCUmgr thread)
static volatile bool ota_in_progress;

// Result of the last attempt to start advertising (0 = advertising)
static int adv_status = -EAGAIN;

// Advertising data: flags + the SMP service UUID (so tools can find us)
static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, SMP_BT_SVC_UUID_VAL),
};

// Scan response data: the device name (e.g. smpmgr --ble ota-demo)
static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

// Work item to (re)start advertising from a thread context
static struct k_work adv_work;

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

// Start connectable advertising (runs in the system workqueue)
static void adv_work_handler(struct k_work *work)
{
	adv_status = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1,
				     ad, ARRAY_SIZE(ad),
				     sd, ARRAY_SIZE(sd));
	if (adv_status != 0) {
		printk("ERROR (%d): advertising failed to start\n", adv_status);
		return;
	}

	printk("Advertising as \"%s\"\n", CONFIG_BT_DEVICE_NAME);
}

// Enable Bluetooth and start advertising (blocking)
static int ble_init(void)
{
	int ret;

	// Enable the Bluetooth stack (NULL callback = wait until it's ready)
	ret = bt_enable(NULL);
	if (ret != 0) {
		printk("ERROR (%d): Bluetooth init failed\n", ret);
		return ret;
	}

	// Start advertising now (and again after each disconnect)
	k_work_init(&adv_work, adv_work_handler);
	k_work_submit(&adv_work);
	k_work_flush(&adv_work, &(struct k_work_sync){});

	return adv_status;
}

// Called once on first boot of a new OTA update. Can check sensors, etc. Most
// important: make sure you can receive a new OTA update in the future.
static bool ota_health_check(bool ble_ok)
{
	// Bluetooth must be up and advertising, or we could never receive
	// another update
	if (!ble_ok) {
		printk("Health check: Bluetooth not advertising\n");
		return false;
	}

	return true;
}

// Confirm image or roll back to known good if health check fails
static void ota_confirm_image(bool ble_ok)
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
	if (ota_health_check(ble_ok)) {
		// If health check passes, mark image as valid
		ret = boot_write_img_confirmed();
		if (ret == 0) {
			printk("Health check OK: marking app as valid\n");
		} else {
			printk("ERROR (%d): could not confirm image; it will "
			       "revert on next reset\n", ret);
		}
	} else {
		// If health check fails, reboot without confirming. MCUboot
		// reverts to the previous (known good) image.
		printk("Health check FAILED: rolling back to previous version\n");
		blink_led(5, 50);
		sys_reboot(SYS_REBOOT_COLD);
	}
}

/******************************************************************************
 * Callbacks
 */

// Bluetooth connection opened
static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		printk("BLE: connection failed (0x%02x %s)\n",
		       err, bt_hci_err_to_str(err));
		k_work_submit(&adv_work);
		return;
	}

	printk("BLE: connected\n");
}

// Bluetooth connection closed
static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("BLE: disconnected (0x%02x %s)\n",
	       reason, bt_hci_err_to_str(reason));
}

// Connection object freed: safe to advertise again
static void on_recycled(void)
{
	k_work_submit(&adv_work);
}

// Central changed the connection parameters (interval in 1.25 ms units,
// supervision timeout in 10 ms units)
static void on_le_param_updated(struct bt_conn *conn, uint16_t interval,
				uint16_t latency, uint16_t timeout)
{
	printk("BLE: conn params: interval %u.%02u ms, latency %u, timeout %u ms\n",
	       (interval * 125) / 100, (interval * 125) % 100, latency,
	       timeout * 10);
}

// Link layer packet size changed (data length extension)
static void on_le_data_len_updated(struct bt_conn *conn,
				   struct bt_conn_le_data_len_info *info)
{
	printk("BLE: data length: TX %u B, RX %u B\n",
	       info->tx_max_len, info->rx_max_len);
}

// Registration record for the Bluetooth connection callbacks above
BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = on_connected,
	.disconnected = on_disconnected,
	.recycled = on_recycled,
	.le_param_updated = on_le_param_updated,
	.le_data_len_updated = on_le_data_len_updated,
};

// ATT MTU negotiated (largest GATT packet, minus 3 bytes of header)
static void on_att_mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	printk("BLE: ATT MTU: TX %u B, RX %u B\n", tx, rx);
}

// Registration record for the GATT callback above (registered in main)
static struct bt_gatt_cb gatt_cb = {
	.att_mtu_updated = on_att_mtu_updated,
};

// MCUmgr image management events (like ArduinoOTA onStart/onProgress/...)
static enum mgmt_cb_return ota_mgmt_handler(uint32_t event,
					    enum mgmt_cb_return prev_status,
					    int32_t *rc, uint16_t *group,
					    bool *abort_more, void *data,
					    size_t data_size)
{
	static bool led_state;
	static int64_t last_toggle_ms;
	int64_t now;

	switch (event) {

	// On OTA start: print message, take over the LED
	case MGMT_EVT_OP_IMG_MGMT_DFU_STARTED:
		ota_in_progress = true;
		printk("OTA: receiving new image...\n");
		break;

	// On OTA progress (each chunk written to flash): flash LED, at most
	// every 100 ms so the blink is visible
	case MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK_WRITE_COMPLETE:
		now = k_uptime_get();
		if (now - last_toggle_ms >= 100) {
			led_state = !led_state;
			gpio_pin_set_dt(&led, led_state);
			last_toggle_ms = now;
		}
		break;

	// On OTA end: image fully received (mark it for test, then reset)
	case MGMT_EVT_OP_IMG_MGMT_DFU_PENDING:
		ota_in_progress = false;
		printk("OTA: image received\n");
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

// Registration record for the MCUmgr callback above (registered in main)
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
	bool ble_ok;

	// Initialize LED pin
	if (!gpio_is_ready_dt(&led)) {
		printk("ERROR: LED not ready\n");
		return 0;
	}
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	// Wait a few seconds so the USB serial monitor can connect
	k_msleep(5000);
	printk("\nBLE OTA Push Demo\n");

	// Register OTA callback functions before anyone can connect
	mgmt_callback_register(&ota_mgmt_cb);

	// Register GATT callbacks (MTU changes) before anyone can connect
	bt_gatt_cb_register(&gatt_cb);

	// Enable Bluetooth and start advertising. The MCUmgr Bluetooth
	// transport registers its GATT service automatically.
	ble_ok = (ble_init() == 0);

	// Confirm application image or roll back to previous version
	ota_confirm_image(ble_ok);

	while (1) {
		// Normal heartbeat blink (skipped while an OTA upload owns the LED)
		if (!ota_in_progress) {
			blink_led(NUM_BLINKS, 100);
		}
		printk("[v%s] Uptime: %lld ms\n", FW_VERSION, k_uptime_get());

		// Wait some time
		k_msleep(1000);
	}

	return 0;
}
