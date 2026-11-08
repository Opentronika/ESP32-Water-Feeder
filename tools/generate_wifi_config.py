#!/usr/bin/env python3
"""Generate main/wifi_config.h from a .env file.

The build calls this script automatically. It can also be run manually:

    python3 tools/generate_wifi_config.py --template main/wifi_config.h.in \
        --output main/wifi_config.h .env
"""

import argparse
import os
import sys


def parse_env(path):
    values = {}
    if not path:
        return values

    with open(path, encoding="utf-8") as env_file:
        for raw_line in env_file:
            line = raw_line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue

            key, value = line.split("=", 1)
            key = key.strip()
            value = value.strip()

            # Strip matching quotes so values may contain spaces/#/;.
            if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
                value = value[1:-1]

            values[key] = value

    return values


def c_escape(value):
    return (
        value.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--template", required=True, help="Path to wifi_config.h.in")
    parser.add_argument("--output", required=True, help="Path to the generated header")
    parser.add_argument("env_file", nargs="?", help="Path to .env (optional)")
    args = parser.parse_args()

    values = parse_env(args.env_file)
    ssid = values.get("WIFI_SSID", os.environ.get("WIFI_SSID", ""))
    password = values.get("WIFI_PASSWORD", os.environ.get("WIFI_PASSWORD", ""))

    if not ssid:
        print(
            "WIFI_SSID is empty. Copy .env.example to .env and set "
            "WIFI_SSID and WIFI_PASSWORD.",
            file=sys.stderr,
        )
        return 1

    with open(args.template, encoding="utf-8") as template_file:
        content = template_file.read()

    content = content.replace("@WIFI_SSID_C@", c_escape(ssid))
    content = content.replace("@WIFI_PASSWORD_C@", c_escape(password))

    with open(args.output, "w", encoding="utf-8") as output_file:
        output_file.write(content)

    return 0


if __name__ == "__main__":
    sys.exit(main())
