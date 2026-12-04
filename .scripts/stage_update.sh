#!/usr/bin/env bash
# Copy a built, signed image and a matching version.txt into the local HTTPS
# server's folder (<repo>/server/www), ready for devices to download.
#
# Usage: .scripts/stage_update.sh <project folder>
#   e.g. .scripts/stage_update.sh 05-wifi-ota-pull/wifi-ota-pull
#
# Reads the version from the project's VERSION file and the image from
# <project folder>/build/<project name>/zephyr/zephyr.signed.bin (sysbuild
# names that folder after the project folder).

set -euo pipefail

if [ $# -ne 1 ]; then
    echo "Usage: $0 <project folder>"
    exit 1
fi
PROJECT_DIR="$(cd "$1" && pwd)"
PROJECT_NAME="$(basename "${PROJECT_DIR}")"
REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WWW_DIR="${REPO_DIR}/server/www"

IMAGE="${PROJECT_DIR}/build/${PROJECT_NAME}/zephyr/zephyr.signed.bin"
if [ ! -f "${IMAGE}" ]; then
    echo "ERROR: ${IMAGE} not found. Build with --sysbuild first."
    exit 1
fi

# Version from the VERSION file (e.g. VERSION_MAJOR = 1 ...)
get() { sed -n "s/^$1 *= *\([0-9]*\).*/\1/p" "${PROJECT_DIR}/VERSION"; }
VERSION="$(get VERSION_MAJOR).$(get VERSION_MINOR).$(get PATCHLEVEL)"

mkdir -p "${WWW_DIR}"
cp "${IMAGE}" "${WWW_DIR}/zephyr.signed.bin"
echo "${VERSION}" > "${WWW_DIR}/version.txt"

echo "Staged v${VERSION} in server/www:"
ls -l "${WWW_DIR}"
