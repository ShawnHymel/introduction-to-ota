# Introduction to OTA Firmware Updates

Demo code for the Introduction to OTA Firmware Updates video series.

| Folder | Description |
|--------|-------------|
| [01-zephyr-mcuboot-ota](01-zephyr-mcuboot-ota/) | WiFi push OTA with MCUboot test boot and rollback (XIAO ESP32-S3), using MCUmgr/smpmgr |

## Development environment (Zephyr demos)

The Zephyr demos use a Docker image with Zephyr RTOS v4.5.0, Zephyr SDK v1.0.1 (ESP32-S3 toolchain), MCUboot, esptool, imgtool, smpmgr, and the Golioth Firmware SDK v0.23.0 (patched for Zephyr 4.5, see `.patches/`). You work in it through the VS Code [Dev Containers](https://marketplace.visualstudio.com/items?itemName=ms-vscode-remote.remote-containers) extension: no SSH or browser-based VS Code needed.

1. Install [Docker Desktop](https://www.docker.com/products/docker-desktop/) (or Docker Engine on Linux), [VS Code](https://code.visualstudio.com/), and the Dev Containers extension.
2. Build the image (one time, takes a while):

   ```sh
   docker build -t env-zephyr-ota .
   ```

3. Open this folder in VS Code and click **Reopen in Container** (or run *Dev Containers: Reopen in Container* from the command palette). The repository is mounted at `/home/student/workspace`.
4. Open a terminal in VS Code and build a demo, for example:

   ```sh
   cd 01-zephyr-mcuboot-ota
   west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild
   ```

You can also use the image without VS Code:

```sh
docker run --rm -it -v "$(pwd)":/home/student/workspace env-zephyr-ota
```

USB serial ports are generally not available inside Docker on macOS and Windows, so flash the first image from your host with esptool (see the demo's README). After that, updates go over WiFi from inside the container.
