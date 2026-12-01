#!/bin/sh
# 휴대폰 원격 패널 설치.
#
#   sh mobile/install.sh               외부 접속(권장): LTE·5G·다른 Wi-Fi 에서도 열린다. Tailscale + 패널 앱 푸시 알림.
#   sh mobile/install.sh --lan         같은 Wi-Fi 에서만 연다(http://<Pi 이름>.local:8088). 알림 없음.
#   sh mobile/install.sh --lan --ntfy  같은 Wi-Fi + ntfy 앱 알림.
#
# 다시 실행해도 접속 키는 유지한다. 끝나면 주소와 접속 키를 출력하고, 같은 내용이 Pi 앱 '휴대폰' 탭에도 보인다.
# 설치 뒤에는 Pi 앱을 다시 시작한다(sh start_pi.sh). start_pi.sh 가 새 라이브러리로 앱을 다시 빌드한다.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

usage() { sed -n '2,9p' "$here/install.sh" | sed 's/^# \{0,1\}//'; }

mode=remote
ntfy=
for arg in "$@"; do
    case "$arg" in
        --lan) mode=lan ;;
        --ntfy) ntfy=--ntfy ;;
        --no-ntfy) ntfy=--no-ntfy ;;
        -h | --help) usage; exit 0 ;;
        *) echo "모르는 옵션: $arg" >&2; usage >&2; exit 2 ;;
    esac
done
if [ "$mode" = remote ] && [ -n "$ntfy" ]; then
    echo "--ntfy 는 --lan 과 함께 씁니다(외부 접속은 패널 앱 푸시로 알린다)." >&2
    exit 2
fi

step() { printf '\n== %s\n' "$1"; }

step "1. 휴대폰 패널 라이브러리 설치 (cpp-httplib, libcurl)"
sudo apt-get update
sudo apt-get install -y libcpp-httplib-dev libcurl4-openssl-dev

if [ "$mode" = lan ]; then
    step "2. 같은 Wi-Fi 방식으로 설정"
    python3 setup.py --mode lan $ntfy
    if command -v tailscale >/dev/null 2>&1 && tailscale serve status 2>/dev/null | grep -q 127.0.0.1; then
        echo "참고: 예전 외부 접속(Tailscale Serve)이 남아 있습니다. 끄려면 sudo tailscale serve reset"
    fi
else
    step "2. Tailscale 설치·연결"
    sudo apt-get install -y python3-venv curl
    if ! command -v tailscale >/dev/null 2>&1; then
        installer=$(mktemp)
        trap 'rm -f "$installer"' EXIT
        curl -fsSL https://tailscale.com/install.sh -o "$installer"
        sh "$installer"
    fi
    if ! tailscale status >/dev/null 2>&1; then
        echo "아래에 나오는 로그인 링크를 열어 이 Pi 를 Tailscale 계정에 연결하세요."
        sudo tailscale up
    fi

    step "3. 푸시 알림용 Python 환경"
    pushenv="$HOME/.config/pi-packet/webpush-env"
    python3 -m venv "$pushenv"
    "$pushenv/bin/python" -m pip install --quiet 'pywebpush>=2.0,<3'

    step "4. 외부 접속 방식으로 설정"
    "$pushenv/bin/python" setup.py --mode remote

    step "5. Tailscale HTTPS 주소 열기"
    port=$(python3 setup.py --field port)
    echo "HTTPS 활성화 링크가 나오면 열어서 승인하세요."
    sudo tailscale serve --bg "http://127.0.0.1:$port"
    tailscale serve status
fi

step "끝"
echo "Pi 앱을 다시 시작하세요: sh start_pi.sh"
echo "휴대폰 Chrome 에서 위 주소를 열고 접속 키를 입력한 뒤, 메뉴의 '홈 화면에 추가'로 설치합니다."
