# WiFi OTA Pull Demo Using HTTPS

This demo shows how to pull a new image from an HTTPS OTA server using two possible methods: from a GitHub releases page or from a local HTTPS server. Follow the instructions for either method below.

## GitHub Release OTA

This demo shows how to flash your device with v1.0.0, which will then grab the v1.0.1 image from this GitHub repo releases page, flash slot 1, and reboot into that new image. See the next section if you want to run your own HTTPS OTA server on your local network.

**IMPORTANT**: the `zephyr.signed.bin` in this repo's *release* was built for the XIAO ESP32-S3 only. If you're using a different board, you will want to either follow the *local server* instructions or fork this repo, rebuild v1.0.1 for your board, and stage the release image in your own repo (see the instructions below).

### Build and Flash v1.0.0

* In the container, navigate to this project and remove the local cert (if it exists)

```sh
cd ~/workspace/05-wifi-ota-pull/wifi-ota-pull
rm certs/local_ca.der
```

* Build the v1.0.0 image
    * Make sure the **VERSION** file is set to *v1.0.0*
    * Substitute `<WIFI_SSID>` for your WiFi's SSID name
    * Substitute `<WIFI_PASSWORD>` for yoru WiFi's password
    * Note that the `APP_OTA_VERSION_URL` and `APP_OTA_IMAGE_URL` settings in *Kconfig* point to this repo. Feel free to change them if you want to use a different OTA image server.

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DCONFIG_APP_WIFI_SSID=\"<WIFI_SSID>\" \
  -DCONFIG_APP_WIFI_PASSWORD=\"<WIFI_PASSWORD>\" \
  -DCONFIG_APP_OTA_CHECK_INTERVAL_SEC=30
```

* On host system  
    * Load *venv* with `source venv/bin/activate` (Linux/macOS) or `venv\Scripts\activate` (Windows)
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

* You should see the following:
    * Version `[v1.0.0]` in the printouts and the LED blinks once every second
    * After about 30 seconds, the app will try to connect to the GitHub repo, read the `version.txt` file, download the *v1.0.1* image, flash slot 1, and reboot into the new image
    * If the health checks pass, you should see `[v1.0.1]` in the printouts and the LED should blink twice every second

### Optional: Stage v1.0.1 to GitHub

Note that this only works if you have control over the GitHub repo. If you are not me, then you'll want to fork this repo and change the OTA image and version URLS in the `Kconfig` file to match your repo URL.

* In the container, build the new version
    * Change the **VERSION** file to *v1.0.1*
    * Build with 2 blinks:

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DCONFIG_APP_WIFI_SSID=\"<WIFI_SSID>\" \
  -DCONFIG_APP_WIFI_PASSWORD=\"<WIFI_PASSWORD>\" \
  -DCONFIG_APP_OTA_CHECK_INTERVAL_SEC=30 \
  -DCONFIG_APP_NUM_BLINKS=2
```

* Stage the image and version file for release:

```sh
cd ~/workspace
cp 05-wifi-ota-pull/wifi-ota-pull/build/wifi-ota-pull/zephyr/zephyr.signed.bin release/
echo "1.0.1" > release/version.txt
```

* On the host machine, create a new GitHub release:

```sh
gh release create v1.0.1 release/version.txt release/zephyr.signed.bin \
    --title "v1.0.1" --notes "OTA demo update" --latest
```
* If you need to make changes to the release, use the `--clobber` tag:

```sh
gh release upload v1.0.1 release/zephyr.signed.bin --clobber
```

* Check that the latest URL serves the new version
    * Change this URL if you're using your own repo

```sh
curl -L https://github.com/ShawnHymel/introduction-to-ota/releases/latest/download/version.txt
```


## Local HTTPS Server OTA

Testing the OTA process with a local HTTPS server can be helpful, as you can easily change firmware and OTA settings without needing to mess with GitHub. Follow the following instructions to self-sign certificates, set up that server, and use it to host OTA images on your local network. Note that this is for development purposes only!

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
    * Load *venv* with `source venv/bin/activate` (Linux/macOS) or `venv\Scripts\activate` (Windows)
    * Erase all flash (start blank, no image in slot 1)  
    * Flash bootloader and app:

```sh
cd 05-wifi-ota-pull/wifi-ota-pull
python -m esptool --chip auto -p <SERIAL_PORT> erase-flash
python -m esptool --chip auto -p <SERIAL_PORT> write-flash 0x0 build/mcuboot/zephyr/zephyr.bin 0x20000 build/wifi-ota-pull/zephyr/zephyr.signed.bin
```

* Watch the serial output (`ctrl+\]` to exit):
    * Should show `[v1.0.0]` on the printouts

```sh
python -m esp_idf_monitor -p <PORT> -b 115200
```

* In the container, stage the new version  
    * Change the **VERSION** file to *v1.0.1*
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