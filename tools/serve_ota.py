#!/usr/bin/env python3
"""Serve a water-feeder firmware image, then publish the OTA commands.

Run from the project root after `idf.py build`:

    python3 tools/serve_ota.py --version 1.2.0

The script serves build/water_feeder.bin and a generated manifest.json, and
publishes the manifest URL to the device over MQTT so Home Assistant shows the
update immediately. Add --install to also press "Install" for you.

Edit the constants below (OTA_HOST, OTA_PORT, MQTT_HOST, MQTT_PORT, ...) for
your network, or override them with the matching command-line flags.

It does not require paho-mqtt or any other package. Only intended for a
trusted local network. Use HTTPS and a real release host for production.
"""

import argparse
import functools
import http.server
import json
import os
import re
import socket
import struct
import sys
import threading
import time
from pathlib import Path

# --- Network defaults: edit these for your setup --------------------------
# Leave OTA_HOST empty to auto-detect this PC's LAN address.
OTA_HOST = ""
# Port must be reachable by the ESP32. Port 8000 is blocked by some PC
# firewalls; 8080 is a good fallback.
OTA_PORT = 8080
MQTT_HOST = "192.168.1.8"
MQTT_PORT = 1883
MQTT_USERNAME = ""
MQTT_PASSWORD = ""
MQTT_BASE_TOPIC = "water_feeder"
# True = publish the "install" command after the manifest check.
AUTO_INSTALL = False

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


def _mqtt_length(value):
    out = bytearray()
    while True:
        digit = value % 128
        value //= 128
        if value:
            digit |= 0x80
        out.append(digit)
        if not value:
            return bytes(out)


def _mqtt_packet(packet_type, body):
    return bytes([packet_type]) + _mqtt_length(len(body)) + body


def _mqtt_read(sock):
    header = sock.recv(1)
    if not header:
        return None, None
    multiplier = 1
    length = 0
    while True:
        digit = sock.recv(1)[0]
        length += (digit & 0x7F) * multiplier
        if not (digit & 0x80):
            break
        multiplier *= 128
    body = b""
    while len(body) < length:
        chunk = sock.recv(length - len(body))
        if not chunk:
            break
        body += chunk
    return header[0], body


def mqtt_publish(host, port, username, password, topic, payload, timeout=5):
    """Publish one QoS 1 message without external dependencies."""
    client_id = f"water-feeder-ota-{os.getpid()}".encode()
    connect_flags = 0x02  # clean session
    if username:
        connect_flags |= 0x80
        if password:
            connect_flags |= 0x40

    variable_header = (
        b"\x00\x04MQTT\x04" + bytes([connect_flags]) + struct.pack(">H", 60)
    )
    connect_body = struct.pack(">H", len(client_id)) + client_id
    if username:
        user = username.encode()
        connect_body += struct.pack(">H", len(user)) + user
        if password:
            secret = password.encode()
            connect_body += struct.pack(">H", len(secret)) + secret

    with socket.create_connection((host, port), timeout) as sock:
        sock.sendall(_mqtt_packet(0x10, variable_header + connect_body))
        packet_type, body = _mqtt_read(sock)
        if packet_type is None or packet_type >> 4 != 2:
            raise OSError("no CONNACK from broker")
        if len(body) < 2 or body[1] != 0:
            raise OSError(f"MQTT rejected the connection: {body!r}")

        topic_bytes = topic.encode()
        publish_body = (
            struct.pack(">H", len(topic_bytes))
            + topic_bytes
            + struct.pack(">H", 1)
            + payload.encode()
        )
        sock.sendall(_mqtt_packet(0x32, publish_body))  # PUBLISH, QoS 1
        packet_type, body = _mqtt_read(sock)
        if packet_type is None or packet_type >> 4 != 4:
            raise OSError("no PUBACK from broker")
        sock.sendall(_mqtt_packet(0xE0, b""))  # DISCONNECT


def publish_ota_commands(args, manifest_url):
    """Tell the device where the manifest is, and optionally install it."""
    if args.no_mqtt:
        print("MQTT     : disabled (--no-mqtt); set the URL manually if needed.")
        return

    commands = [
        (f"{args.base_topic}/cmd/ota_manifest", manifest_url),
        (f"{args.base_topic}/cmd/ota_check", ""),
    ]
    if args.install:
        # Give the device time to fetch the manifest before installing.
        commands.append((f"{args.base_topic}/cmd/ota", "install"))

    for index, (topic, payload) in enumerate(commands):
        if args.install and index == len(commands) - 1:
            time.sleep(3)
        try:
            mqtt_publish(
                args.mqtt_host,
                args.mqtt_port,
                args.mqtt_username,
                args.mqtt_password,
                topic,
                payload,
            )
            shown = payload if payload else "(empty)"
            print(f"MQTT     : {topic} <- {shown}")
        except OSError as exc:
            print(f"MQTT publish failed: {exc}", file=sys.stderr)
            print(
                "Set the manifest URL manually in Home Assistant, or run "
                "mosquitto_pub with the printed URL.",
                file=sys.stderr,
            )
            return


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
    # Keep the printed URLs and MQTT actions visible when output is piped.
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", default=None,
                        help="manifest version (default: PROJECT_VER)")
    parser.add_argument("--host", default=OTA_HOST or None,
                        help="host/IP written into the manifest URL")
    parser.add_argument("--port", type=int, default=OTA_PORT,
                        help=f"HTTP port (default: {OTA_PORT})")
    parser.add_argument("--dir", default=str(DEFAULT_BUILD_DIR),
                        help="directory to serve (default: build/)")
    parser.add_argument("--filename", default=DEFAULT_FILENAME,
                        help=f"firmware file name (default: {DEFAULT_FILENAME})")
    parser.add_argument("--release-url", default="",
                        help="optional release notes URL")
    parser.add_argument("--release-summary", default="Local OTA test build",
                        help="optional release summary")
    parser.add_argument("--mqtt-host", default=MQTT_HOST,
                        help=f"MQTT broker (default: {MQTT_HOST})")
    parser.add_argument("--mqtt-port", type=int, default=MQTT_PORT,
                        help=f"MQTT port (default: {MQTT_PORT})")
    parser.add_argument("--mqtt-username", default=MQTT_USERNAME,
                        help="MQTT username, if required")
    parser.add_argument("--mqtt-password", default=MQTT_PASSWORD,
                        help="MQTT password, if required")
    parser.add_argument("--base-topic", default=MQTT_BASE_TOPIC,
                        help=f"device base topic (default: {MQTT_BASE_TOPIC})")
    parser.add_argument("--no-mqtt", action="store_true",
                        help="only serve the files; do not publish commands")
    parser.add_argument("--install", action="store_true", default=AUTO_INSTALL,
                        help="publish 'install' after the manifest check")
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

    manifest_url = f"{base}/manifest.json"
    print(f"Firmware : {image}")
    print(f"Version  : {version}")
    print(f"Image URL: {manifest['url']}")
    print(f"Manifest : {manifest_url}")
    print(f"MQTT     : {args.mqtt_host}:{args.mqtt_port} "
          f"({args.base_topic}/cmd/#)")

    # Publish after the server socket is bound (the constructor binds it).
    publisher = threading.Thread(
        target=publish_ota_commands,
        args=(args, manifest_url),
        daemon=True,
    )
    publisher.start()

    print("Press Ctrl+C to stop.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
