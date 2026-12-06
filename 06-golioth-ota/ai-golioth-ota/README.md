# Golioth OTA Demo (Zephyr 4.5 + MCUboot, XIAO ESP32-S3)

A managed OTA service in place of our own server. The board keeps a DTLS
(CoAP) connection to Golioth's cloud. When you deploy a new firmware version
to the board's **cohort** in the Golioth console, the cloud pushes a new OTA
manifest to the board, which downloads the image into MCUboot's slot 1,
checks its SHA-256, reboots, and confirms the new image once it can reach
Golioth again. The console shows each device's firmware version and update
state, which is the fleet management part.

**Cost:** Golioth has no device limit or paid tiers: new accounts get $50 of credit,
then it's $0.25 per device per month (only in months the device connects) and
$0.0095 per MB of OTA download. One board and a few ~730 kB updates cost
cents. See [golioth.io/pricing](https://golioth.io/pricing).

## What changed from the WiFi pull demo

| WiFi pull demo (episode 5) | Golioth demo |
|---|---|
| Our own server or GitHub Releases | Golioth cloud (packages, cohorts, deployments) |
| HTTPS (TCP + TLS): device checks the server | CoAP over DTLS (UDP), mutual TLS: the device also proves who it is with its own certificate |
| Board polls `version.txt` every N seconds | Board observes the OTA manifest: the cloud pushes changes |
| Our download/flash/confirm code in `main.c` | Golioth's `fw_update.c` from their SDK sample |
| Health check: WiFi up + `version.txt` downloads | Health check: reconnects to Golioth within 5 minutes |
| Nobody knows what version each board runs | Console shows version and OTA state per device |

`wifi.c/h`, MCUboot (sysbuild, signing, swap-using-offset, downgrade
prevention) and the `VERSION` file are unchanged.

## Step 0: Dev container with the Golioth SDK

The Golioth SDK is a Zephyr module, and the dev container image includes it:
the `Dockerfile` clones a pinned version (`GOLIOTH_SDK_VERSION`, v0.23.0) and
applies `.patches/golioth-sdk-v0.23.0-zephyr-4.5.patch`. Golioth tests the SDK
on Zephyr 4.3. On our Zephyr 4.5 it needs three small changes: mbedTLS 4
removed the old SHA-256 API, and one TLS credential type was renamed. If your
image is older than this episode, rebuild it:

```sh
docker build -t env-zephyr-ota .
```

The image sets `GOLIOTH_SDK_DIR`, and `CMakeLists.txt` adds that folder to
`EXTRA_ZEPHYR_MODULES`, so `west build` needs no extra flags.

Which commands run where:

| Steps | Where |
|---|---|
| 1-2: CA and device certificate (OpenSSL) | Your computer. The dev container is deleted when it stops, and the CA key must outlive it. |
| 3, 5: `west build` | Dev container |
| 3: flash, 4: write credentials | Wherever the board's serial port is reachable: on macOS/Windows that's your computer, since USB serial isn't available in Docker there |

## Device identity: certificates

Each device proves who it is with its own certificate and private key. We
make a certificate authority (CA), give Golioth the CA's *certificate*
(public), and use the CA's *private key* to sign one certificate per device.
Golioth accepts any device whose certificate was signed by our CA, and creates
the device on its first connection. Golioth never sees a private key.

## Step 1: Make the CA and set up Golioth (once)

Keep the CA **outside** the repo. Its private key can sign certificates for
any device in your project, so it should never be committed, zipped or
copied into a container. In production it lives offline (e.g. on a hardware
security module) and signs an intermediate CA that the factory uses.

```sh
mkdir -p ~/golioth-ca && cd ~/golioth-ca

# CA private key (ECDSA P-256)
openssl ecparam -name prime256v1 -genkey -noout -out ca.key.pem

# Self-signed CA certificate, valid 10 years
openssl req -x509 -new -key ca.key.pem -sha256 -days 3650 \
  -subj "/CN=My Golioth Root CA" \
  -addext "basicConstraints=critical,CA:TRUE" \
  -addext "keyUsage=critical,keyCertSign,cRLSign" \
  -out ca.crt.pem
```

Then in Golioth:

1. Sign up at [console.golioth.io](https://console.golioth.io) and create a
   project. Note its **project ID** (in the project settings; it goes in the
   device certificate).
2. **Packages > Create**: name it `main` (must match
   `CONFIG_GOLIOTH_FW_UPDATE_PACKAGE_NAME`).
3. **Cohorts > Create**: e.g. `xiao-dev`. Only devices in a cohort get OTA
   updates. You'll add the device after its first connection.
4. Upload `ca.crt.pem` (the CA's *certificate*, never `ca.key.pem`): project
   settings, **Certificates**, add a root certificate.

## Step 2: Make a device certificate (once per device)

From the project folder. `credentials/` is in `.gitignore`.

```sh
mkdir -p credentials
PROJECT_ID=my-project-id      # Golioth project ID
DEVICE_ID=xiao-01             # unique per device, e.g. a serial number

# Device private key
openssl ecparam -name prime256v1 -genkey -noout -out credentials/device.key.pem

# Certificate signing request: O = Golioth project, CN = device ID
openssl req -new -key credentials/device.key.pem \
  -subj "/O=${PROJECT_ID}/CN=${DEVICE_ID}" \
  -out credentials/device.csr.pem

# Sign it with the CA, valid 1 year
openssl x509 -req -in credentials/device.csr.pem \
  -CA ~/golioth-ca/ca.crt.pem -CAkey ~/golioth-ca/ca.key.pem -CAcreateserial \
  -days 365 -sha256 -out credentials/device.crt.pem

# Check it
openssl verify -CAfile ~/golioth-ca/ca.crt.pem credentials/device.crt.pem
openssl x509 -in credentials/device.crt.pem -noout -subject -issuer -dates

# Convert both to DER (binary), the format the device reads
openssl x509 -in credentials/device.crt.pem -outform DER -out credentials/device.crt.der
openssl ec -in credentials/device.key.pem -outform DER -out credentials/device.key.der
```

Here the key is made on the computer and copied to the device. In
production, the device makes its own key (ideally in a secure element), and
only the signing request (CSR) leaves the device. The private key never
exists anywhere else.

## Step 3: Build and flash 1.0.0

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DCONFIG_APP_WIFI_SSID=\"my_ssid\" \
  -DCONFIG_APP_WIFI_PASSWORD=\"my_password\"
west flash
```

The firmware is the same for every device, so it has no credentials yet. It
connects to WiFi, then stops with:

```
ERROR: no device certificate/key in flash (-2, -2). Write them with esptool (see README).
```

## Step 4: Write the credentials to the board (once per device)

The certificate and key go into the `storage` flash partition (0x3B0000),
**not** into the firmware. That way one OTA image works for every device,
and the image you upload to Golioth doesn't contain anyone's private key.
`west flash` only writes the bootloader and app, so the credentials survive
reflashing and OTA updates.

```sh
esptool --chip esp32s3 --port /dev/ttyACM0 write-flash \
  0x3B0000 credentials/device.crt.der \
  0x3B1000 credentials/device.key.der
```

(Your port may differ, e.g. `/dev/cu.usbmodem*` on macOS or `COM3` on Windows.)

The app reads both at boot (`load_credentials()` in `src/main.c`). The key
sits in flash unencrypted: in production, turn on ESP32-S3 flash encryption
(or use a secure element) so it can't be read back.

esptool resets the board when it's done. Expected log (Golioth SDK lines
start with `I:` in minimal log mode):

```
Golioth OTA demo, firmware v1.0.0
...
Loaded device certificate (314 bytes) and key (121 bytes)
Golioth: connected
OTA: state idle (reason 0)
```

On this first connection Golioth creates a device named `xiao-01` (the
certificate's CN). Add it to the `xiao-dev` cohort (cohort page, **Add
Devices**). Its **OTA Firmware** tab shows `main` at `1.0.0`, state Idle.

## PSK instead of steps 1, 2 and 4 (quick test only)

To skip certificates: create the device in the console, copy the PSK-ID and
PSK from its **Credentials** tab, and build with `psk.conf`:

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DEXTRA_CONF_FILE=psk.conf \
  -DCONFIG_APP_WIFI_SSID=\"my_ssid\" -DCONFIG_APP_WIFI_PASSWORD=\"my_password\" \
  -DCONFIG_APP_GOLIOTH_PSK_ID=\"my-device-id@my-project\" \
  -DCONFIG_APP_GOLIOTH_PSK=\"my_psk\"
```

The PSK is compiled into the image, so that image (and every OTA update built
the same way) only works on that one device, and anyone with the binary has
the key.

## Step 5: Push 1.0.1 over the air

1. Bump `VERSION` to `1.0.1` (and `CONFIG_APP_NUM_BLINKS` in `Kconfig` to 3,
   so you can see the change). Rebuild without `-p always` (the WiFi settings
   are remembered), but don't flash.
2. **Packages > main > New Version**: version `1.0.1`, file
   `build/golioth-ota/zephyr/zephyr.signed.bin`, **Upload Artifact**. The
   version string must match `VERSION` exactly, since the board compares
   them.
3. **Cohorts > xiao-dev > Deploy**: name it, pick `main@1.0.1`, **Next**,
   **Start Deployment**.
4. Within seconds the board logs:
   ```
   Received OTA manifest
   Current version = 1.0.0, Target version = 1.0.1
   State = Downloading
   Received block 0/...
   ...
   State = Downloaded
   State = Updating
   Rebooting into new image in 5 seconds
   ```
   then MCUboot swaps, the new app connects, logs `Firmware updated
   successfully!` and confirms itself. The console shows each state change.

## Things to try on camera

- **Rollback:** deploy a build with the wrong PSK (or WiFi password). It can't
  reach Golioth, so after `CONFIG_GOLIOTH_FW_UPDATE_ROLLBACK_TIMER_S` (300 s;
  lower it for the video) it reboots without confirming and MCUboot reverts
  to the old image. Deployments can't be undone: deploy the old version again
  so the cohort stops offering the bad one.
- **Staged rollout:** make two cohorts (e.g. `beta` and `production`), deploy
  to `beta` first, then the same package version to `production`.
- **Fleet view:** the device list shows firmware version and last seen time for
  every board.

## Notes

- Golioth checks the image's SHA-256 (integrity in transit). MCUboot still
  checks the signature (authenticity), so only images signed with your key
  will boot, even if someone uploads a different one to the console.
- Memory: ~273 kB of 372 kB DRAM with certificates (the mbedTLS heap is
  48 kB), ~234 kB with PSK. Signed image ~730 kB (~650 kB with PSK).
