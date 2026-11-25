# Zephyr + MCUboot OTA Demo (XIAO ESP32-S3)

Zephyr RTOS + MCUboot port of the Arduino ESP32 OTA demo (ArduinoOTA push with A/B rollback). How the pieces map:

| Arduino (ESP-IDF bootloader)                      | Zephyr + MCUboot                                                     |
|---------------------------------------------------|----------------------------------------------------------------------|
| `ArduinoOTA` push over WiFi (port 3232)           | MCUmgr SMP over UDP (port 1337), pushed with `smpmgr`                |
| mDNS hostname `ota-demo.local`                    | mDNS responder (`ota-demo.local`) + DNS-SD `_mcumgr._udp`            |
| A/B partitions, app runs from `ota_0` or `ota_1`  | Primary/secondary slots, new image is *swapped* into primary         |
| `verifyRollbackLater()` + `ESP_OTA_IMG_PENDING_VERIFY` | Unconfirmed "test" boot (`boot_is_img_confirmed()`)            |
| `esp_ota_mark_app_valid_cancel_rollback()`        | `boot_write_img_confirmed()`                                         |
| `esp_ota_mark_app_invalid_rollback_and_reboot()`  | Reboot without confirming: MCUboot reverts the swap                  |
| OTA password                                      | None! SMP over UDP is unauthenticated (see Security below)           |
| `FW_VERSION` define                               | `VERSION` file (also stamped into the signed image header)           |

## Build

From inside the dev container:

```sh
cd /home/student/workspace/01-zephyr-mcuboot-ota
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
    -DCONFIG_APP_WIFI_SSID=\"YourSSID\" \
    -DCONFIG_APP_WIFI_PASSWORD=\"YourPassword\"
```

Sysbuild builds two images:

* `build/mcuboot/zephyr/zephyr.bin`: the MCUboot bootloader
* `build/01-zephyr-mcuboot-ota/zephyr/zephyr.signed.bin`: the signed application

## Flash the first image (USB)

The first time, you need to flash MCUboot and the app over USB. USB devices are generally not available inside Docker on macOS/Windows, so flash from your host computer with [esptool](https://docs.espressif.com/projects/esptool/) (`pip install esptool`). Hold BOOT while plugging in the board if it does not enter download mode on its own.

```sh
esptool --chip esp32s3 write-flash \
    0x0 build/mcuboot/zephyr/zephyr.bin \
    0x20000 build/01-zephyr-mcuboot-ota/zephyr/zephyr.signed.bin
```

The slot offsets come from the board's partition table (`partitions_0x0_amp.dtsi`); check `build/01-zephyr-mcuboot-ota/zephyr/zephyr.dts` (`slot0_partition`) if you change boards.

On Linux you can instead pass the serial port into the container (uncomment the `--device` line in `.devcontainer/devcontainer.json`) and run `west flash`.

Open a serial monitor at 115200 baud to see the output and the device's IP address.

## Push an update over WiFi

1. Change something (e.g. set `VERSION_MINOR = 1` in `VERSION` or `CONFIG_APP_NUM_BLINKS`) and rebuild.
2. Upload, mark for test, and reset in one step:

```sh
smpmgr --ip <device IP> upgrade build/01-zephyr-mcuboot-ota/zephyr/zephyr.signed.bin
```

Use the IP address rather than `ota-demo.local`: mDNS from inside a Docker container usually does not resolve on macOS/Windows.

Step by step, you can also run `smpmgr --ip <IP> os echo hello`, `smpmgr --ip <IP> image state-read`, `smpmgr --ip <IP> image upload <file>`, `smpmgr --ip <IP> image state-write <hash>` (mark for test), and `smpmgr --ip <IP> os reset`.

## Rollback demo

On the test boot, the app waits up to 15 s for WiFi. To force a rollback, build an update with bad credentials (e.g. `-DCONFIG_APP_WIFI_PASSWORD=\"wrong\"`) and push it. The health check fails, the app reboots without confirming, and MCUboot swaps the previous image back in.

## Notes

* **Swap mode**: `SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET` swaps images so the app always runs from the primary slot, which makes revert possible. MCUboot's software downgrade prevention (`MCUBOOT_DOWNGRADE_PREVENTION`) only works in overwrite-only mode, which cannot revert.
* **Signing**: images are signed with ECDSA P-256 (`SB_CONFIG_BOOT_SIGNATURE_TYPE_ECDSA_P256`). With no `SB_CONFIG_BOOT_SIGNATURE_KEY_FILE` set, MCUboot's public development key is used. Never ship with that key.
* **Security**: SMP over plain UDP has no authentication, so anyone on the network can push a (validly signed) image or reset the device. Zephyr supports DTLS for this transport (`CONFIG_MCUMGR_TRANSPORT_UDP_DTLS`), covered later in the series. ESP32 hardware secure boot and flash encryption are not enabled here because they permanently burn eFuses.
