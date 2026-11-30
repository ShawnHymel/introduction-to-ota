# BLE OTA Push Demo (Zephyr 4.5 + MCUboot, XIAO ESP32-S3)

Same OTA flow as the WiFi push demo, but MCUmgr (SMP) runs over Bluetooth LE
instead of UDP. The board advertises as `ota-demo` with the SMP GATT service,
and `smpmgr` on your computer uploads a new signed image over BLE.

## What changed from the WiFi demo

| WiFi push demo | BLE push demo |
|---|---|
| `wifi.c/h`, `CONFIG_WIFI`, `CONFIG_NETWORKING`, sockets, mDNS | `CONFIG_BT`, `CONFIG_BT_PERIPHERAL`, advertising |
| `CONFIG_MCUMGR_TRANSPORT_UDP` (port 1337) | `CONFIG_MCUMGR_TRANSPORT_BT` (SMP GATT service) |
| `smpmgr --ip ota-demo.local` | `smpmgr --ble ota-demo` |
| Health check: got an IP address | Health check: Bluetooth enabled and advertising |

Everything MCUboot-related (sysbuild, signing, image group, callbacks,
`boot_write_img_confirmed()`) is unchanged.

## Build and flash (in the container)

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild
west flash
west espressif monitor
```

## Push an update (on the host, not in Docker)

Docker on Windows/macOS can't reach the computer's Bluetooth radio, so run
`smpmgr` natively (`pip install smpmgr`). Copy the signed image out of the
build folder first.

1. Bump `VERSION` (e.g. `1.0.1`), rebuild, but don't flash.
2. Check the board answers:
   ```sh
   smpmgr --ble ota-demo os echo hello
   ```
3. Upload the new image to slot 1:
   ```sh
   smpmgr --ble ota-demo --timeout 60 image upload build/ble-ota-push/zephyr/zephyr.signed.bin
   ```
4. Mark it for a test boot and reset:
   ```sh
   smpmgr --ble ota-demo image state-read
   smpmgr --ble ota-demo image state-write <hash of slot 1>
   smpmgr --ble ota-demo os reset
   ```
   The hash is also printed by `imgtool verify zephyr.signed.bin` ("Image digest").

On the test boot, the app enables Bluetooth, starts advertising and confirms
the image. If advertising fails, it reboots without confirming and MCUboot
reverts to the previous image.

`--ble` accepts the device name or its address (MAC on Windows/Linux, UUID on
macOS). Using the address is faster and avoids picking up another device with
the same name.
