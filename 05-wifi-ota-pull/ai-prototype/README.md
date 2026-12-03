# WiFi OTA Pull Demo (Zephyr 4.5 + MCUboot, XIAO ESP32-S3)

In the push demos, your computer sends the update to the board. Here the board
**pulls** it: every few minutes it asks a server "what's the latest version?"
over HTTPS, and if the answer is newer than what it's running, it downloads the
signed image straight into MCUboot's slot 1, marks it for a test boot, and
reboots. No MCUmgr, no smpmgr.

## What changed from the WiFi push demo

| WiFi push demo | WiFi pull demo |
|---|---|
| MCUmgr (SMP) over UDP, smpmgr on the computer | HTTPS client on the board (Zephyr HTTP client + `https_get.c`) |
| Computer decides when to update | Board checks `version.txt` every `CONFIG_APP_OTA_CHECK_INTERVAL_SEC` |
| MCUmgr image group writes slot 1 | `flash_img_buffered_write()` writes slot 1 |
| `smpmgr image state-write` | `boot_request_upgrade(BOOT_UPGRADE_TEST)` |
| `smpmgr os reset` | `sys_reboot()` |
| No encryption | TLS 1.2: device checks the server's certificate against root CAs in `certs/` |
| Health check: got an IP address | Health check: WiFi up **and** `version.txt` downloads over HTTPS |

`wifi.c/h`, MCUboot (sysbuild, signing, swap-using-offset, downgrade
prevention), and `boot_write_img_confirmed()` are unchanged.

## How it works

```
boot ─► register root CAs ─► WiFi connect ─► confirm image (if test boot)
                                                    │
        ┌───────────────────────────────────────────┘
        ▼
   GET version.txt (HTTPS) ── same or older ──► blink LED, wait, repeat
        │ newer
        ▼
   already in slot 1 (rolled back before)? ── yes ──► skip
        │ no
        ▼
   GET zephyr.signed.bin ─► write to slot 1 ─► mark for test ─► reboot
```

- `src/https_get.c`: small HTTPS GET helper. Zephyr's HTTP client library
  (`http_client_req()`) builds the request, parses the response and hands the
  body over in 1 kB pieces, so the ~730 kB image never has to fit in RAM. Our
  code sets up the TLS socket (CA list + hostname), parses the URL, and follows
  redirects (GitHub sends a 302 to its download host), which the library
  doesn't do.
- `src/main.c`: version check, download into slot 1, health check, confirm.
- `certs/*.der`: root CAs the device trusts. They're turned into C arrays at
  build time (`generate_inc_file_for_target` in `CMakeLists.txt`) and loaded
  with `tls_credential_add()`. The connection fails if the server's
  certificate doesn't chain up to one of them.
- If an update fails its health check, MCUboot rolls back and the bad image
  ends up back in slot 1. The app reads the version in slot 1's header and
  won't download that same version again (otherwise it would loop forever).

## Configure

Set your WiFi and (optionally) the URLs on the command line so they don't end
up in git:

```sh
west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
  -DCONFIG_APP_WIFI_SSID=\"my_ssid\" \
  -DCONFIG_APP_WIFI_PASSWORD=\"my_password\"
```

| Kconfig | Default |
|---|---|
| `CONFIG_APP_OTA_VERSION_URL` | `https://github.com/ShawnHymel/introduction-to-ota/releases/latest/download/version.txt` |
| `CONFIG_APP_OTA_IMAGE_URL` | `https://github.com/ShawnHymel/introduction-to-ota/releases/latest/download/zephyr.signed.bin` |
| `CONFIG_APP_OTA_CHECK_INTERVAL_SEC` | `300` (it also checks once right after boot) |

## Option A: GitHub Releases

`releases/latest/download/<file>` always points at the newest (non-draft,
non-prerelease) release, so the URLs in the firmware never change. The repo
must be public.

1. Build and flash `1.0.0` (the `VERSION` file) as usual. With no release yet,
   the board logs an error for the version check and keeps running.
2. Bump `VERSION` to `1.0.1` (change the blink count too, so you can see it),
   rebuild, but don't flash.
3. Make a `version.txt` holding just the version:
   ```sh
   echo 1.0.1 > version.txt
   ```
4. Create a release (tag `v1.0.1`) on GitHub and attach **both** files with
   exactly these names: `version.txt` and `zephyr.signed.bin` (from
   `build/wifi-ota-pull/zephyr/zephyr.signed.bin`; the folder is named after
   your project folder). In the web UI: Releases, Draft a new release, drag
   the files in, Publish. Or with the GitHub CLI:
   ```sh
   gh release create v1.0.1 version.txt build/wifi-ota-pull/zephyr/zephyr.signed.bin
   ```
5. Wait for the next check (or reset the board). Expected log:
   ```
   OTA: server has v1.0.1, running v1.0.0
   OTA: downloading https://github.com/.../zephyr.signed.bin
   HTTPS: status 302, ...
   HTTPS: redirected
   OTA: 10% (...)
   ...
   OTA: rebooting into new image...
   ```
   then MCUboot swaps, the new app connects, passes the health check and
   confirms itself.

### Which root CAs does GitHub use?

`certs/` ships the Sectigo/USERTrust ECC + RSA roots and DigiCert Global Root
G2 + G3. GitHub (`github.com`) and its download host
(`release-assets.githubusercontent.com`) have used these families. Check what
they use today from your computer:

```sh
tools/check_root_ca.sh github.com
tools/check_root_ca.sh release-assets.githubusercontent.com
```

The last `i:` line is the root. If it's not one of the files in `certs/`,
download that root (e.g. from the CA's website or your OS trust store), convert
it to DER (`openssl x509 -in root.pem -outform der -out certs/new_root.der`),
add it to `CMakeLists.txt` and `main.c` the same way as the others, and
rebuild. Roots last for decades, but which root a site uses can change, which
is why the device ships with more than one.

## Option B: Local HTTPS server

Good for testing without publishing a release. Your computer acts as the
CA, so the device needs that CA built in.

1. Make the certificates, using your computer's LAN IP (the device checks the
   server's IP against the certificate):
   ```sh
   tools/make_local_certs.sh 192.168.1.50
   ```
   This writes `certs/local_ca.der`, which `CMakeLists.txt` picks up
   automatically (look for "Including local test CA" in the build output).
   Delete it to build without it.
2. Build and flash `1.0.0` pointing at your server:
   ```sh
   west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild -- \
     -DCONFIG_APP_WIFI_SSID=\"my_ssid\" -DCONFIG_APP_WIFI_PASSWORD=\"my_password\" \
     -DCONFIG_APP_OTA_VERSION_URL=\"https://192.168.1.50:8443/version.txt\" \
     -DCONFIG_APP_OTA_IMAGE_URL=\"https://192.168.1.50:8443/zephyr.signed.bin\" \
     -DCONFIG_APP_OTA_CHECK_INTERVAL_SEC=30
   west flash
   ```
3. Bump `VERSION` to `1.0.1`, rebuild with the same options, don't flash. Copy
   the files to the server folder:
   ```sh
   mkdir -p server/www
   cp build/wifi-ota-pull/zephyr/zephyr.signed.bin server/www/
   echo 1.0.1 > server/www/version.txt
   ```
4. Start the server (on the host, so the board can reach it; open port 8443 in
   your firewall if needed):
   ```sh
   python3 tools/serve_https.py
   ```
   Check it from the computer first:
   `curl --cacert server/local_ca.pem https://192.168.1.50:8443/version.txt`

## Things to try on camera

- **Rollback:** release a version whose health check fails (e.g. point
  `CONFIG_APP_OTA_VERSION_URL` at a file that doesn't exist). The board
  downloads it, reboots, fails the check, reverts, and then logs
  `already tried and rolled back, skipping` instead of downloading it again.
- **Bad certificate:** serve with a certificate the device doesn't trust. The
  handshake fails (`ERROR (-103)`), and nothing is downloaded.
- **Downgrade:** publish an older version. The app ignores it (version check),
  and MCUboot would refuse it anyway (`CONFIG_MCUBOOT_DOWNGRADE_PREVENTION`).

## Memory

TLS is the expensive part: mbedTLS gets a 64 kB heap
(`CONFIG_MBEDTLS_HEAP_SIZE`), mostly for the 16 kB receive record buffer, the
handshake and certificate parsing. The build uses about 266 kB of the ESP32-S3's
372 kB DRAM, and the signed image is about 730 kB (slot size is 1.3 MB).
