#!/usr/bin/env bash
# Create a local certificate authority (CA) and a server certificate for
# testing the OTA pull demo with tools/serve_https.py.
#
# Usage: tools/make_local_certs.sh <server IP address>
#   e.g. tools/make_local_certs.sh 192.168.1.50
#
# Outputs:
#   certs/local_ca.der        CA cert the device trusts (built into firmware)
#   server/local_ca.pem       same CA in PEM (for curl --cacert)
#   server/server.pem/.key    certificate + key the server presents
#
# Keep server/local_ca.key private: anyone with it can impersonate your server.

set -euo pipefail

if [ $# -ne 1 ]; then
    echo "Usage: $0 <server IP address>"
    exit 1
fi
SERVER_IP="$1"

cd "$(dirname "$0")/.."
mkdir -p certs server

# 1. Certificate authority (P-256 ECDSA key, valid 10 years)
openssl ecparam -name prime256v1 -genkey -noout -out server/local_ca.key
openssl req -x509 -new -key server/local_ca.key -sha256 -days 3650 \
    -subj "/CN=OTA Demo Local CA" -out server/local_ca.pem

# 2. Server key and certificate signing request
openssl ecparam -name prime256v1 -genkey -noout -out server/server.key
openssl req -new -key server/server.key -subj "/CN=${SERVER_IP}" \
    -out server/server.csr

# 3. CA signs the server certificate. The device checks the server's address
#    against the subjectAltName, so it must match the IP in the device's URLs.
cat > server/server.ext <<EXT
basicConstraints = CA:FALSE
keyUsage = digitalSignature
extendedKeyUsage = serverAuth
subjectAltName = IP:${SERVER_IP}
EXT
openssl x509 -req -in server/server.csr -CA server/local_ca.pem \
    -CAkey server/local_ca.key -CAcreateserial -days 825 -sha256 \
    -extfile server/server.ext -out server/server.pem

# 4. CA in DER format for the firmware (CMakeLists.txt picks it up)
openssl x509 -in server/local_ca.pem -outform der -out certs/local_ca.der

rm -f server/server.csr server/server.ext server/local_ca.srl
echo
echo "Done. Rebuild the firmware (west build -p always ...) to include"
echo "certs/local_ca.der, and point the OTA URLs at https://${SERVER_IP}:8443/"
