"""Create the mobile panel settings for the current Pi user."""
import argparse
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
from tempfile import NamedTemporaryFile

parser = argparse.ArgumentParser()
parser.add_argument("--notify", action="store_true", help="enable Android notifications via ntfy.sh")
parser.add_argument("--remote", action="store_true", help="configure HTTPS via Tailscale Serve and app Web Push")
args = parser.parse_args()
path = Path.home() / ".config/pi-packet/mobile.json"
path.parent.mkdir(parents=True, exist_ok=True)
settings = json.loads(path.read_text()) if path.exists() else {
    "token": secrets.token_hex(12), "port": 8088, "bind": "0.0.0.0"
}
if args.notify and not settings.get("ntfy_topic"):
    settings["ntfy_topic"] = "pi-" + secrets.token_hex(16)
if args.remote:
    from web_push import initialize
    status = json.loads(subprocess.check_output(["tailscale", "status", "--json"]))
    hostname = status["Self"]["DNSName"].rstrip(".")
    if status.get("BackendState") != "Running" or not hostname:
        parser.exit(1, "sudo tailscale up 으로 Pi를 먼저 연결하세요.\n")
    os.umask(0o077)
    settings["webpush_key"] = initialize(path.parent)
    settings["panel_url"] = f"https://{hostname}/"
    settings["bind"] = "127.0.0.1"
with NamedTemporaryFile("w", dir=path.parent, delete=False) as output:
    json.dump(settings, output)
os.replace(output.name, path)
if settings.get("webpush_key"):
    print(f"휴대폰 접속: {settings['panel_url']}")
else:
    print(f"휴대폰 접속: http://{socket.gethostname()}.local:{settings['port']}/")
print(f"접속 키: {settings['token']}")
if settings.get("ntfy_topic") and not settings.get("webpush_key"):
    print(f"Android ntfy 구독 주제: {settings['ntfy_topic']}")
