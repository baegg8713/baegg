"""휴대폰 원격 패널 설정 파일(~/.config/pi-packet/mobile.json)을 만들고 보여 준다.

보통은 mobile/install.sh 가 부른다. 직접 쓸 때:

    python3 mobile/setup.py --show                  지금 설정(주소·접속 키·알림) 보기
    python3 mobile/setup.py --mode lan [--ntfy]      같은 Wi-Fi 방식으로 바꾸기(ntfy 알림 선택)
    python3 mobile/setup.py --new-key                접속 키 새로 만들기(기존 휴대폰은 다시 입력해야 한다)
    <webpush-env>/bin/python mobile/setup.py --mode remote
                                                     외부 접속(Tailscale) 방식. Web Push 키를 만들므로 pywebpush 가상환경으로 실행한다.

다시 실행해도 접속 키·ntfy 주제·Web Push 키는 유지한다(--new-key 를 줄 때만 키를 바꾼다).
Pi 앱은 시작할 때 이 파일을 읽으므로, 바꾼 뒤에는 앱을 다시 시작한다.
"""
import argparse
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
from tempfile import NamedTemporaryFile

CONFIG_DIR = Path.home() / ".config/pi-packet"
CONFIG_FILE = CONFIG_DIR / "mobile.json"   # Pi 앱 app/mobile_config.hpp 의 kMobileConfigFile 과 같은 이름
DEFAULT_PORT = 8088


def load():
    if CONFIG_FILE.exists():
        return json.loads(CONFIG_FILE.read_text())
    return {"token": secrets.token_hex(12), "port": DEFAULT_PORT, "bind": "0.0.0.0"}


def save(settings):
    # 접속 키가 들어 있으므로 다른 사용자가 읽지 못하게 만들고, 반쯤 쓴 파일이 남지 않게 바꿔 넣는다.
    os.umask(0o077)
    CONFIG_DIR.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile("w", dir=CONFIG_DIR, delete=False) as output:
        json.dump(settings, output, indent=2, ensure_ascii=False)
    os.replace(output.name, CONFIG_FILE)


def tailscale_host():
    try:
        status = json.loads(subprocess.check_output(["tailscale", "status", "--json"]))
    except (OSError, subprocess.CalledProcessError):
        raise SystemExit("tailscale 이 없거나 꺼져 있습니다. sh mobile/install.sh 로 설치하세요.")
    hostname = status.get("Self", {}).get("DNSName", "").rstrip(".")
    if status.get("BackendState") != "Running" or not hostname:
        raise SystemExit("sudo tailscale up 으로 Pi 를 먼저 Tailscale 에 연결하세요.")
    return hostname


def use_remote(settings):
    from web_push import initialize  # pywebpush 가상환경에서만 가져올 수 있다
    settings["panel_url"] = f"https://{tailscale_host()}/"
    settings["webpush_key"] = initialize(CONFIG_DIR)
    settings["bind"] = "127.0.0.1"   # Tailscale Serve 만 패널에 닿게 한다
    settings.pop("ntfy_topic", None)  # 외부 접속은 패널 앱 푸시만 쓴다


def use_lan(settings, ntfy):
    settings["bind"] = "0.0.0.0"
    settings.pop("panel_url", None)
    settings.pop("webpush_key", None)
    if ntfy is True and not settings.get("ntfy_topic"):
        settings["ntfy_topic"] = "pi-" + secrets.token_hex(16)
    elif ntfy is False:
        settings.pop("ntfy_topic", None)


def show(settings):
    remote = bool(settings.get("webpush_key"))
    address = settings["panel_url"] if remote else f"http://{socket.gethostname()}.local:{settings['port']}/"
    if remote:
        notify = "패널 앱 푸시 (휴대폰 패널 '알림·기기' 화면에서 켭니다)"
    elif settings.get("ntfy_topic"):
        notify = f"ntfy 앱 · 구독 주제 {settings['ntfy_topic']}"
    else:
        notify = "끔"
    print()
    print("  방식     : " + ("외부 접속 (Tailscale)" if remote else "같은 Wi-Fi"))
    print("  휴대폰 주소: " + address)
    print("  접속 키   : " + settings["token"])
    print("  알림     : " + notify)
    print()
    print("  같은 내용이 Pi 앱 '휴대폰' 탭에도 보입니다.")


def main():
    parser = argparse.ArgumentParser(description="휴대폰 원격 패널 설정")
    parser.add_argument("--mode", choices=["remote", "lan"], help="remote=외부 접속(Tailscale), lan=같은 Wi-Fi")
    parser.add_argument("--ntfy", action=argparse.BooleanOptionalAction, default=None,
                        help="같은 Wi-Fi 방식에서 ntfy.sh 알림 켜기/끄기")
    parser.add_argument("--new-key", action="store_true", help="접속 키를 새로 만든다")
    parser.add_argument("--show", action="store_true", help="설정을 바꾸지 않고 보여 준다")
    parser.add_argument("--field", help="설정 값 하나만 출력한다(install.sh 용, 예: port)")
    args = parser.parse_args()

    if args.field:
        print(load()[args.field])
        return
    if args.show or (args.mode is None and args.ntfy is None and not args.new_key):
        if not CONFIG_FILE.exists():
            raise SystemExit("휴대폰 패널이 아직 설정되지 않았습니다. sh mobile/install.sh 를 실행하세요.")
        show(load())
        return
    if args.ntfy is not None and args.mode == "remote":
        parser.error("--ntfy 는 같은 Wi-Fi 방식(--mode lan)에서만 씁니다.")

    settings = load()
    if args.new_key:
        settings["token"] = secrets.token_hex(12)
    mode = args.mode or ("remote" if settings.get("webpush_key") else "lan")
    if mode == "remote":
        use_remote(settings)
    else:
        use_lan(settings, args.ntfy)
    save(settings)
    show(settings)


if __name__ == "__main__":
    main()
