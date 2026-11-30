#!/bin/sh
# ---------------------------------------------------------------------------------------------
# [파일 개요] start_pi.sh — Pi 에서 앱을 "빌드하고 권한을 주고 실행" 하는 한 번에 쓰는 스크립트
#
# (앱으로서 설명) 사용자는 `sh start_pi.sh` 만 치면 된다. 순서: ① build/ 가 없으면 cmake 설정 ② pi_app 만 빌드
#   ③ 패킷 캡처 권한(setcap) 확인·부여 ④ OPENBLAS_NUM_THREADS=1 ⑤ exec 로 pi_app 실행(인자는 그대로 전달).
#   개발 PC 에서 테스트까지 돌릴 때는 이 스크립트 대신 ARCHITECTURE.md §13 의 cmake/ctest 명령을 쓴다.
# (개발지식을 위한 설명) 리눅스 "capability" 는 root 권한을 잘게 쪼갠 것이다. 패킷 캡처에는 cap_net_raw·cap_net_admin 만 있으면 되므로
#   앱 전체를 sudo 로 돌리지 않고 실행 파일에만 그 두 권한을 붙인다(최소 권한 원칙). 단, 파일이 다시 링크되면 권한이 지워진다.
# (언어/문법 설명) 이 파일은 POSIX sh 스크립트다(bash 전용 문법을 쓰지 않는다). # 뒤는 주석, $(명령) 은 명령 출력 치환,
#   [ ... ] 는 test 명령, case ... esac 는 패턴 분기, "$@" 는 받은 인자 전체를 따옴표를 지켜 그대로 넘긴다.
# ---------------------------------------------------------------------------------------------
# Pi 앱(C++ 판) 실행 스크립트입니다.
# pi_app 을 build/ 에 빌드하고, 패킷 캡처 권한이 없으면 sudo setcap 으로 준 뒤 pi_app 으로 프로세스를 바꾼다.
# 인자는 그대로 pi_app 에 넘긴다(예: sh start_pi.sh --sequence-builder). 설치와 사용법은 PI_APP_README.md.
# 오류에서 멈추고(-e) 정의되지 않은 변수를 오류로 본다(-u).
set -eu
# 상대 경로(build, CMakeLists.txt)가 어디서 실행하든 맞도록 스크립트 위치로 옮긴다.
cd "$(dirname "$0")"

# (언어/문법 설명) 셸 변수 대입은 = 양쪽에 공백이 없어야 한다. 쓸 때는 "$BUILD_DIR" 처럼 따옴표로 감싼다(공백 경로 대비).
BUILD_DIR=build
# CMake 캐시에는 소스·빌드 절대 경로가 남는다. 복사된 캐시는 보존하고 이 위치에서 만든 캐시만 재사용한다.
source_dir=$(pwd -P)
while [ -f "$BUILD_DIR/CMakeCache.txt" ]; do
    cache="$BUILD_DIR/CMakeCache.txt"
    if grep -Fqx "CMAKE_HOME_DIRECTORY:INTERNAL=$source_dir" "$cache" &&
       grep -Fqx "CMAKE_CACHEFILE_DIR:INTERNAL=$(cd "$BUILD_DIR" && pwd -P)" "$cache"; then
        break
    fi
    echo "현재 경로와 다른 CMake 캐시를 보존합니다: $BUILD_DIR" >&2
    BUILD_DIR="$BUILD_DIR-local"
done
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

# 모바일 설정을 나중에 추가한 기존 빌드도 설치한 HTTP 라이브러리를 다시 찾는다.
if [ -f "$HOME/.config/pi-packet/mobile.json" ] &&
    { ! grep -q '^MOBILE_HTTP_FOUND:INTERNAL=1$' "$BUILD_DIR/CMakeCache.txt" ||
      ! grep -q '^MOBILE_CURL_FOUND:INTERNAL=1$' "$BUILD_DIR/CMakeCache.txt"; }; then
    cmake -S . -B "$BUILD_DIR"
fi

# 앱 실행 파일만 빌드한다(테스트·도구는 빌드하지 않는다). --parallel 2 는 Pi 의 메모리와 발열을 고려한 값이다.
cmake --build "$BUILD_DIR" --parallel 2 --target pi_app

# 일반 사용자로 패킷을 캡처하려면 실행 파일에 cap_net_raw·cap_net_admin 이 있어야 한다.
# 다시 링크하면 파일 권한(capability)이 사라지므로 매번 확인하고, 이미 있으면 sudo 를 묻지 않으려고 건너뛴다.
# getcap 은 /usr/sbin 에 있어 일반 사용자의 PATH 에 없을 수 있다.
# (언어/문법 설명) command -v 이름 은 명령의 경로를 찾는다(which 의 POSIX 판). 없으면 실패하므로 || 뒤의 기본 경로를 쓴다.
GETCAP=$(command -v getcap || echo /usr/sbin/getcap)
CAPS=$("$GETCAP" "$APP" 2>/dev/null || true)
# (언어/문법 설명) case 패턴의 * 는 아무 문자열. 두 권한이 어떤 순서로 나오든 eip(유효·상속·허용)와 함께 있으면 아무것도 하지 않는다(;; 로 끝).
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
# (개발지식을 위한 설명) 환경 변수는 export 해야 자식 프로세스(pi_app)에 전달된다. 대입만 하면 이 셸 안에서만 보인다.
OPENBLAS_NUM_THREADS=1
export OPENBLAS_NUM_THREADS

# exec 로 셸을 바꿔 SIGINT·SIGTERM 이 pi_app 에 바로 가게 한다(앱이 받아 키 해제 뒤 끝난다).
exec "$APP" "$@"
