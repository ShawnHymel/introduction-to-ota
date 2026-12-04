#!/usr/bin/env python3
"""
Minimal HTTPS file server for testing the OTA pull demos.

Serves <repo>/server/www using the certificate made by
.scripts/make_local_certs.sh. Put version.txt and zephyr.signed.bin there
(.scripts/stage_update.sh does that for you).

Usage (from anywhere):
    python3 .scripts/serve_https.py [--port 8443] [--dir server/www]
"""

import argparse
import functools
import http.server
import ssl
from pathlib import Path

# Repo root is the folder above .scripts/
ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description="HTTPS server for OTA demo")
    parser.add_argument("--port", type=int, default=8443)
    parser.add_argument("--dir", default=str(ROOT / "server" / "www"))
    parser.add_argument("--cert", default=str(ROOT / "server" / "server.pem"))
    parser.add_argument("--key", default=str(ROOT / "server" / "server.key"))
    args = parser.parse_args()

    Path(args.dir).mkdir(parents=True, exist_ok=True)

    # Plain file server (adds Content-Length, which the device needs)
    handler = functools.partial(
        http.server.SimpleHTTPRequestHandler, directory=args.dir
    )
    httpd = http.server.ThreadingHTTPServer(("0.0.0.0", args.port), handler)

    # Wrap the socket in TLS 1.2+ using our server certificate
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(certfile=args.cert, keyfile=args.key)
    httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)

    print(f"Serving {args.dir} on https://0.0.0.0:{args.port}/")
    httpd.serve_forever()


if __name__ == "__main__":
    main()
