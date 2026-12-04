# WiFi OTA Pull Demo Using HTTPS

This demo shows how to pull 

## GitHub Release OTA

TODO

## Local HTTPS Server OTA

* On host machine, get your local IP address  
    * Linux/macOS: `ifconfig`
    * Windows: `ipconfig` 
* In the container, create and sign the certificates
    * Substitute `<IP_ADDRESS>` for your host's IP address
    * Note that we create a private CA to sign our server cert (stored in the `server/` directory)
    * Note that we create `local_ca.der` in `05-wifi-ota-pull/wifi-ota-pull/certs`, which triggers `CMakeLists.txt` to include that local cert and defines `HAVE_LOCAL_CA` (so the app builds with 6 certs instead of 5)
    * **IMPORTANT**: If your host IP address changes, you'll need to rerun this cert creation step

```sh
cd ~/workspace
.scripts/make_local_certs.sh <IP_ADDRESS> 05-wifi-ota-pull/wifi-ota-pull
```

* Build
    * Substitute `<WIFI_SSID>` for your WiFi's SSID name
    * Substitute `<WIFI_PASSWORD>` for yoru WiFi's password
    * Substitute `<IP_ADDRESS>` for your host's IP address

```sh
cd ~/workspace/05-wifi-ota-pull/wifi-ota-pull
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DCONFIG_APP_WIFI_SSID=\"<WIFI_SSID>\" \
  -DCONFIG_APP_WIFI_PASSWORD=\"<WIFI_PASSWORD>\" \
  -DCONFIG_APP_OTA_VERSION_URL=\"https://<IP_ADDRESS>:8443/version.txt\" \
  -DCONFIG_APP_OTA_IMAGE_URL=\"https://<IP_ADDRESS>:8443/zephyr.signed.bin\" \
  -DCONFIG_APP_OTA_CHECK_INTERVAL_SEC=30
```

* On host system  
    * Load venv with `source venv/bin/activate` (Linux/macOS) or `venv\Scripts\activate` (Windows)
    * Erase all flash (start blank, no image in slot 1)  
    * Flash bootloader and app:

```sh
cd 05-wifi-ota-pull/wifi-ota-pull
python -m esptool --chip auto -p <SERIAL_PORT> erase-flash
python -m esptool --chip auto -p <SERIAL_PORT> write-flash 0x0 build/mcuboot/zephyr/zephyr.bin 0x20000 build/wifi-ota-pull/zephyr/zephyr.signed.bin
```

* Watch the serial output (`ctrl+\]` to exit):

```sh
python -m esp_idf_monitor -p <PORT> -b 115200
```

* In the container, stage the new version  
    * Change the **VERSION** file to 1.0.1  
    * Build with 2 blinks:

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DCONFIG_APP_WIFI_SSID=\"<WIFI_SSID>\" \
  -DCONFIG_APP_WIFI_PASSWORD=\"<WIFI_PASSWORD>\" \
  -DCONFIG_APP_OTA_VERSION_URL=\"https://<IP_ADDRESS>:8443/version.txt\" \
  -DCONFIG_APP_OTA_IMAGE_URL=\"https://<IP_ADDRESS>:8443/zephyr.signed.bin\" \
  -DCONFIG_APP_OTA_CHECK_INTERVAL_SEC=30 \
  -DCONFIG_APP_NUM_BLINKS=2
```

* Stage the image and version file in the server

```sh
cp build/wifi-ota-pull/zephyr/zephyr.signed.bin ~/workspace/server/www/
echo 1.0.1 > ~/workspace/server/www/version.txt
```

* On the host machine (new terminal)  
    * Load venv with `source venv/bin/activate` (Linux/macOS) or `venv\Scripts\activate` (Windows)
    * Start the server

```sh
python .scripts/serve_https.py --dir server/www
```

* Back on the first host terminal, you should see the app connect to the server, download the new image, reboot, run the health check, and start running v1.0.1