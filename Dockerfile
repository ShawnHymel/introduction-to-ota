# Docker image for Introduction to OTA Firmware Updates video series
#
# Zephyr RTOS + MCUboot development environment for Espressif targets (e.g.
# XIAO ESP32-S3). Designed to be used with the VS Code Dev Containers
# extension (see .devcontainer/devcontainer.json).
#
# Build:
#   docker build -t env-zephyr-ota .

# Settings
ARG DEBIAN_VERSION=trixie-slim
ARG ZEPHYR_VERSION=4.5.0
ARG ZEPHYR_SDK_VERSION=1.0.1
ARG TOOLCHAIN_LIST="-t xtensa-espressif_esp32s3_zephyr-elf"
ARG WEST_PROJECT_FILTER="-.*,+hal_espressif,+hal_xtensa,+mcuboot,+mbedtls,+tf-psa-crypto,+zcbor,+hostap"
ARG SMPMGR_VERSION=0.20.2
ARG GOLIOTH_SDK_VERSION=0.23.0
ARG USER=student
ARG WGET_ARGS="-q --show-progress --progress=bar:force:noscroll"

#-------------------------------------------------------------------------------
# Base Image and Dependencies

# Use Debian as the base image
FROM debian:${DEBIAN_VERSION}

# Redeclare arguments after FROM
ARG TARGETARCH
ARG ZEPHYR_VERSION
ARG ZEPHYR_SDK_VERSION
ARG TOOLCHAIN_LIST
ARG WEST_PROJECT_FILTER
ARG SMPMGR_VERSION
ARG GOLIOTH_SDK_VERSION
ARG USER
ARG WGET_ARGS

# Set default shell during Docker image build to bash
SHELL ["/bin/bash", "-c"]

# Check if the target architecture is either x86_64 (amd64) or arm64 (aarch64)
RUN if [ "$TARGETARCH" = "amd64" ] || [ "$TARGETARCH" = "arm64" ]; then \
        echo "Architecture $TARGETARCH is supported."; \
    else \
        echo "Unsupported architecture: $TARGETARCH"; \
        exit 1; \
    fi

# Set environment variables
ENV DEBIAN_FRONTEND=noninteractive \
    USER=${USER} \
    USER_UID=1000 \
    USER_GID=1000 \
    VIRTUAL_ENV=/opt/venv \
    ZEPHYR_VERSION=${ZEPHYR_VERSION} \
    ZEPHYR_SDK_VERSION=${ZEPHYR_SDK_VERSION} \
    ZEPHYR_BASE=/opt/zephyr/zephyr \
    ZEPHYR_SDK_INSTALL_DIR=/opt/zephyr-sdk-${ZEPHYR_SDK_VERSION} \
    GOLIOTH_SDK_DIR=/opt/zephyr/modules/lib/golioth-firmware-sdk
ENV PATH="${VIRTUAL_ENV}/bin:${PATH}"

# Install system dependencies
RUN apt-get update && apt-get install --no-install-recommends -y \
        build-essential \
        ca-certificates \
        ccache \
        cmake \
        device-tree-compiler \
        dos2unix \
        file \
        git \
        gperf \
        iputils-ping \
        less \
        libmagic1 \
        locales \
        nano \
        ninja-build \
        openssl \
        python3 \
        python3-dev \
        python3-pip \
        python3-venv \
        sudo \
        unzip \
        vim \
        wget \
        xz-utils

# Clean up APT when done
RUN apt-get clean && \
    apt-get autoclean && \
    apt-get autoremove -y && \
    rm -rf /var/lib/apt/lists/*

# Initialise system locale (required by menuconfig)
RUN sed -i '/^#.*en_US.UTF-8/s/^#//' /etc/locale.gen && \
    locale-gen en_US.UTF-8 && \
    update-locale LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8
ENV LANG=en_US.UTF-8 \
    LC_ALL=en_US.UTF-8

# Create non-root user (dialout lets the user access serial ports when passed in)
RUN groupadd --gid $USER_GID $USER && \
    useradd --uid $USER_UID --gid $USER_GID -G dialout -m -s /bin/bash $USER && \
    echo "$USER ALL=(ALL) NOPASSWD:ALL" >> /etc/sudoers

# Set up the Python virtual environment and install west
RUN mkdir -p ${VIRTUAL_ENV} /opt/zephyr && \
    chown -R $USER:$USER ${VIRTUAL_ENV} /opt/zephyr
USER $USER
RUN python3 -m venv ${VIRTUAL_ENV} && \
    python3 -m pip install --no-cache-dir west

#-------------------------------------------------------------------------------
# Zephyr RTOS

# Initialize the west workspace at the given Zephyr release, but only pull the
# modules needed for ESP32-S3 + MCUboot + WiFi (keeps the image small)
RUN cd /opt/zephyr && \
    west init -m https://github.com/zephyrproject-rtos/zephyr --mr v${ZEPHYR_VERSION} && \
    west config manifest.project-filter -- "${WEST_PROJECT_FILTER}" && \
    west update --narrow -o=--depth=1

# Install Zephyr (build only) and MCUboot Python dependencies, plus esptool
# (flashing Espressif parts) and imgtool (signing images by hand)
RUN cd /opt/zephyr && \
    python3 -m pip install --no-cache-dir \
        -r zephyr/scripts/requirements-base.txt \
        -r zephyr/scripts/requirements-build-test.txt \
        -r bootloader/mcuboot/scripts/requirements.txt \
        esptool \
        imgtool

# Install Espressif binary blobs (WiFi/BLE libraries). Zephyr verifies that
# all hal_espressif blobs are present, so fetch them all.
RUN cd /opt/zephyr && \
    west blobs fetch hal_espressif --auto-accept

# Install SMP client for pushing OTA updates (MCUmgr protocol)
RUN python3 -m pip install --no-cache-dir smpmgr==${SMPMGR_VERSION}

#-------------------------------------------------------------------------------
# Golioth Firmware SDK

# Golioth's SDK is a Zephyr module, used by the Golioth OTA demo (projects find
# it through GOLIOTH_SDK_DIR). Golioth tests it on Zephyr 4.3, so apply a small
# patch to build it on Zephyr 4.5 (mbedTLS 4 SHA-256 API, renamed TLS
# credential type). Change GOLIOTH_SDK_VERSION only together with the patch.
COPY --chown=${USER}:${USER} .patches/ /tmp/patches/
RUN git clone --depth 1 -b v${GOLIOTH_SDK_VERSION} \
        https://github.com/golioth/golioth-firmware-sdk ${GOLIOTH_SDK_DIR} && \
    git -C ${GOLIOTH_SDK_DIR} apply \
        /tmp/patches/golioth-sdk-v${GOLIOTH_SDK_VERSION}-zephyr-4.5.patch && \
    rm -rf /tmp/patches

#-------------------------------------------------------------------------------
# Zephyr SDK

# Install minimal Zephyr SDK, the required toolchain(s), and the host tools
USER root
RUN cd /opt && \
    wget ${WGET_ARGS} https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v${ZEPHYR_SDK_VERSION}/zephyr-sdk-${ZEPHYR_SDK_VERSION}_linux-${HOSTTYPE}_minimal.tar.xz && \
    tar xf zephyr-sdk-${ZEPHYR_SDK_VERSION}_linux-${HOSTTYPE}_minimal.tar.xz && \
    rm zephyr-sdk-${ZEPHYR_SDK_VERSION}_linux-${HOSTTYPE}_minimal.tar.xz && \
    chown -R $USER:$USER ${ZEPHYR_SDK_INSTALL_DIR}
USER $USER
RUN cd ${ZEPHYR_SDK_INSTALL_DIR} && \
    bash setup.sh ${TOOLCHAIN_LIST} -h -c

#-------------------------------------------------------------------------------
# Entrypoint

# Copy entrypoint script
USER root
COPY .scripts/entrypoint.sh /usr/local/bin/entrypoint.sh
RUN chmod +x /usr/local/bin/entrypoint.sh && \
    dos2unix /usr/local/bin/entrypoint.sh

# Activate the Python and Zephyr environments for shell sessions
RUN echo "source ${VIRTUAL_ENV}/bin/activate" >> /home/$USER/.bashrc && \
    echo "source ${ZEPHYR_BASE}/zephyr-env.sh" >> /home/$USER/.bashrc

# Switch back to the non-root user
USER $USER

# Set working directory
RUN mkdir -p /home/$USER/workspace
WORKDIR /home/$USER/workspace

# Run entrypoint script
CMD ["/usr/local/bin/entrypoint.sh"]
