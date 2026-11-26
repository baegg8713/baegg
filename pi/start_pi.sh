#!/bin/sh
# Pi 앱(C++ 판) 실행 스크립트입니다.
# pi_app 을 build/ 에 빌드하고, 패킷 캡처 권한이 없으면 sudo setcap 으로 준 뒤 pi_app 으로 프로세스를 바꾼다.
# 인자는 그대로 pi_app 에 넘긴다(예: sh start_pi.sh --sequence-builder). 설치와 사용법은 PI_APP_README.md.
# 오류에서 멈추고(-e) 정의되지 않은 변수를 오류로 본다(-u).
set -eu
# 상대 경로(build, CMakeLists.txt)가 어디서 실행하든 맞도록 스크립트 위치로 옮긴다.
cd "$(dirname "$0")"

BUILD_DIR=build
APP="$BUILD_DIR/pi_app"

# 설정은 빌드 디렉터리를 처음 만들 때 한 번만 한다. 이미 있으면 사용자가 바꾼 옵션(PI_BUILD_TESTS 등)을 덮어쓰지 않고,
# 이후 CMakeLists.txt 가 바뀌면 cmake --build 가 알아서 다시 설정한다.
# 테스트는 끈다: Pi 에서 앱만 빌드하면 시간이 짧고 Catch2 가 없어도 된다. 생성기는 같은 디렉터리에서 바꿀 수 없어 이때만 고른다.
if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
    if command -v ninja >/dev/null 2>&1; then
        # Ninja 가 있으면 쓴다. 바뀐 파일만 다시 컴파일하는 판단이 make 보다 빠르다.
        cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPI_BUILD_UI=ON -DPI_BUILD_TESTS=OFF
    else
        cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DPI_BUILD_UI=ON -DPI_BUILD_TESTS=OFF
    fi
fi

# 앱 실행 파일만 빌드한다(테스트·도구는 빌드하지 않는다). --parallel 2 는 Pi 의 메모리와 발열을 고려한 값이다.
cmake --build "$BUILD_DIR" --parallel 2 --target pi_app

# 일반 사용자로 패킷을 캡처하려면 실행 파일에 cap_net_raw·cap_net_admin 이 있어야 한다.
# 다시 링크하면 파일 권한(capability)이 사라지므로 매번 확인하고, 이미 있으면 sudo 를 묻지 않으려고 건너뛴다.
# getcap 은 /usr/sbin 에 있어 일반 사용자의 PATH 에 없을 수 있다.
GETCAP=$(command -v getcap || echo /usr/sbin/getcap)
CAPS=$("$GETCAP" "$APP" 2>/dev/null || true)
case "$CAPS" in
    *cap_net_admin*cap_net_raw*eip* | *cap_net_raw*cap_net_admin*eip*) ;;
    *)
        echo "패킷 캡처 권한을 주려고 sudo setcap 을 실행합니다: $APP" >&2
        # 실패해도(sudo 취소 등) 앱은 띄운다. 캡처 시작만 '캡처 권한이 없습니다' 로 실패하고 BLE·시퀀스는 쓸 수 있다.
        sudo setcap cap_net_raw,cap_net_admin+eip "$APP" ||
            echo "캡처 권한을 주지 못했습니다. 캡처 시작이 실패합니다(PI_APP_README.md 문제 해결)." >&2
        ;;
esac

# OpenCV 가 링크한 OpenBLAS 는 main 전에 작업 스레드를 만들어 HID 전용 CPU 예약(PI_HID_CPU)을 물려받지 않는다.
# 스레드를 하나만 쓰게 해 HID 실행 스레드가 고정된 CPU 를 비워 둔다.
OPENBLAS_NUM_THREADS=1
export OPENBLAS_NUM_THREADS

# exec 로 셸을 바꿔 SIGINT·SIGTERM 이 pi_app 에 바로 가게 한다(앱이 받아 키 해제 뒤 끝난다).
exec "$APP" "$@"
