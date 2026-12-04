#!/usr/bin/env bash
# Create certificates for testing OTA pull against a local HTTPS server.
#
# Usage: .scripts/make_local_certs.sh <server IP> <project folder>
#   e.g. .scripts/make_local_certs.sh 192.168.1.50 05-wifi-ota-pull/wifi-ota-pull
#
# Creates (in <repo>/server/):
#   local_ca.key / local_ca.pem   Certificate authority (made once, then reused)
#   server.key / server.pem       Server certificate for <server IP>
# and copies the CA, in DER format, into the project so the firmware trusts it:
#   <project folder>/certs/local_ca.der
#
# If your computer's IP changes, run this again with the new IP: only the
# server certificate is remade, so you don't need to rebuild the firmware.
# Keep server/local_ca.key private: anyone with it can impersonate your server.

set -euo pipefail

if [ $# -ne 2 ]; then
    echo "Usage: $0 <server IP> <project folder>"
    exit 1
fi
SERVER_IP="$1"
PROJECT_DIR="$(cd "$2" && pwd)"

# Repo root is the folder above .scripts/
REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
SERVER_DIR="${REPO_DIR}/server"
mkdir -p "${SERVER_DIR}/www" "${PROJECT_DIR}/certs"

# Let any user write to www/ (it only holds public files). The container user,
# root (sudo), and your host user may all differ, and each needs access.
chmod a+rwx "${SERVER_DIR}/www"

# Move to server directory
cd "${SERVER_DIR}"

# 1. Certificate authority (P-256 ECDSA key, valid 10 years). Reuse it if it
#    already exists, so firmware built with it keeps working.
if [ ! -f local_ca.key ]; then
    echo "Creating local CA..."
    openssl ecparam -name prime256v1 -genkey -noout -out local_ca.key
    openssl req -x509 -new -key local_ca.key -sha256 -days 3650 \
        -subj "/CN=OTA Demo Local CA" -out local_ca.pem
else
    echo "Reusing existing local CA (server/local_ca.pem)"
fi

# 2. Server key and certificate signing request
openssl ecparam -name prime256v1 -genkey -noout -out server.key
openssl req -new -key server.key -subj "/CN=${SERVER_IP}" -out server.csr

# 3. CA signs the server certificate. The device checks the server's address
#    against the subjectAltName, so it must match the IP in the device's URLs.
cat > server.ext <<EXT
basicConstraints = CA:FALSE
keyUsage = digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = IP:${SERVER_IP}
EXT
openssl x509 -req -in server.csr -CA local_ca.pem -CAkey local_ca.key \
    -CAcreateserial -days 825 -sha256 -extfile server.ext -out server.pem
rm -f server.csr server.ext local_ca.srl

# 4. CA in DER format for the firmware (the project's CMakeLists.txt picks it up)
openssl x509 -in local_ca.pem -outform der -out "${PROJECT_DIR}/certs/local_ca.der"

echo
echo "Server certificate for ${SERVER_IP}: server/server.pem"
echo "CA for the firmware: ${PROJECT_DIR}/certs/local_ca.der"
echo "Rebuild the firmware if this is a new CA (west build -p always ...)."
