#!/usr/bin/env python3
"""Serve a water-feeder firmware image and a matching OTA manifest.

Run from the project root after `idf.py build`:

    python3 tools/serve_ota.py --version 1.1.0

It serves build/water_feeder.bin and a generated manifest.json on port 8000.
Use the printed manifest URL in Home Assistant (OTA manifest URL entity) or
with mosquitto_pub on water_feeder/cmd/ota_manifest.

Only intended for a trusted local network. Use HTTPS and a real release host
for production updates.
"""

import argparse
import functools
import http.server
import json
import re
import socket
import sys
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD_DIR = PROJECT_ROOT / "build"
DEFAULT_FILENAME = "water_feeder.bin"


def detect_version():
    """Read PROJECT_VER from CMakeLists.txt or the generated header."""
    cmake = PROJECT_ROOT / "CMakeLists.txt"
    try:
        text = cmake.read_text(encoding="utf-8")
        match = re.search(r'^\s*set\s*\(\s*PROJECT_VER\s+"([^"]+)"', text, re.M)
        if match:
            return match.group(1)
    except OSError:
        pass

    header = PROJECT_ROOT / "main" / "firmware_version.h"
    try:
        text = header.read_text(encoding="utf-8")
        match = re.search(r'#define\s+WF_SW_VERSION\s+"([^"]+)"', text)
        if match:
            return match.group(1)
    except OSError:
        pass

    return "dev"


def detect_lan_ip():
    """Best-effort address of the interface used for outgoing traffic."""
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            # No packets are sent for a UDP connect().
            sock.connect(("8.8.8.8", 80))
            return sock.getsockname()[0]
        finally:
            sock.close()
    except OSError:
        try:
            return socket.gethostbyname(socket.gethostname())
        except OSError:
            return "127.0.0.1"


def make_handler(manifest):
    class ManifestHandler(http.server.SimpleHTTPRequestHandler):
        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path in ("/manifest.json", "/manifest"):
                body = json.dumps(manifest, indent=2).encode("utf-8") + b"\n"
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            super().do_GET()

        def end_headers(self):
            # Avoid a cached firmware image during repeated tests.
            self.send_header("Cache-Control", "no-store")
            super().end_headers()

        def log_message(self, fmt, *args):
            sys.stderr.write("[ota] " + fmt % args + "\n")

    return ManifestHandler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", default=None,
                       help="manifest version (default: PROJECT_VER from CMakeLists)")
    parser.add_argument("--host", default=None,
                       help="host/IP written into the manifest URL (default: LAN IP)")
    parser.add_argument("--port", type=int, default=8000,
                       help="HTTP port (default: 8000)")
    parser.add_argument("--dir", default=str(DEFAULT_BUILD_DIR),
                       help="directory to serve (default: build/)")
    parser.add_argument("--filename", default=DEFAULT_FILENAME,
                       help="firmware file name (default: water_feeder.bin)")
    parser.add_argument("--release-url", default="",
                       help="optional release notes URL")
    parser.add_argument("--release-summary", default="Local OTA test build",
                       help="optional release summary")
    args = parser.parse_args()

    serve_dir = Path(args.dir).resolve()
    image = serve_dir / args.filename
    if not image.is_file():
        sys.exit(f"firmware image not found: {image}\nRun 'idf.py build' first.")

    version = args.version or detect_version()
    host = args.host or detect_lan_ip()
    base = f"http://{host}:{args.port}"
    manifest = {
        "version": version,
        "url": f"{base}/{args.filename}",
        "release_url": args.release_url,
        "release_summary": args.release_summary,
    }
    manifest_path = serve_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n",
                             encoding="utf-8")

    handler = functools.partial(make_handler(manifest), directory=str(serve_dir))
    server = http.server.ThreadingHTTPServer(("0.0.0.0", args.port), handler)

    print(f"Firmware : {image}")
    print(f"Version  : {version}")
    print(f"Image URL: {manifest['url']}")
    print(f"Manifest : {base}/manifest.json")
    print("Press Ctrl+C to stop.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
