#!/bin/bash

echo "Welcome to the Introduction to OTA Firmware Updates development environment!"
echo ""
echo "  Zephyr RTOS: v${ZEPHYR_VERSION} (${ZEPHYR_BASE})"
echo "  Zephyr SDK:  v${ZEPHYR_SDK_VERSION} (${ZEPHYR_SDK_INSTALL_DIR})"
echo ""
echo "To build the Zephyr OTA demo (app + MCUboot) for the XIAO ESP32-S3:"
echo "  cd /home/$USER/workspace/01-zephyr-mcuboot-ota"
echo "  west build -p always -b xiao_esp32s3/esp32s3/procpu --sysbuild"
echo ""

# Keep container running with interactive bash when run outside of VS Code
if [ -t 0 ]; then
    cd /home/$USER/workspace
    exec /bin/bash
fi
