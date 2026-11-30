#!/bin/sh
set -eu
cd "$(dirname "$0")"
sudo apt-get update
sudo apt-get install -y libcpp-httplib-dev libcurl4-openssl-dev python3-venv curl
if ! command -v tailscale >/dev/null 2>&1; then
    installer=$(mktemp)
    trap 'rm -f "$installer"' EXIT
    curl -fsSL https://tailscale.com/install.sh -o "$installer"
    sh "$installer"
fi
if ! tailscale status --json | python3 -c 'import sys,json; sys.exit(json.load(sys.stdin).get("BackendState") != "Running")'; then
    sudo tailscale up
fi
pushenv="$HOME/.config/pi-packet/webpush-env"
python3 -m venv "$pushenv"
"$pushenv/bin/python" -m pip install 'pywebpush>=2.0,<3'
"$pushenv/bin/python" setup.py --remote
port=$(python3 -c 'import json,pathlib; print(json.loads((pathlib.Path.home()/".config/pi-packet/mobile.json").read_text())["port"])')
sudo tailscale serve --bg "http://127.0.0.1:$port"
tailscale serve status
