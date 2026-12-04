#!/usr/bin/env bash
# Show the certificate chain a server presents, so you can check which root
# CA it chains up to (and that the root is one of the files in certs/).
#
# Usage: tools/check_root_ca.sh [host]
#   tools/check_root_ca.sh github.com
#   tools/check_root_ca.sh release-assets.githubusercontent.com
#
# Look at the last "i:" (issuer) line: that's the root the chain ends at.

HOST="${1:-github.com}"
echo | openssl s_client -connect "${HOST}:443" -servername "${HOST}" \
    -showcerts 2>/dev/null | grep -E "^ *[0-9]+ s:|^ *i:"
