#!/bin/sh
# Pi 앱 실행 스크립트입니다(도구 계층, 진입점).
# 네이티브 부품(pi_hid, libpi_decision.so)을 native/build 에 빌드한 뒤 run_pi_app.py(Tk 앱)로 프로세스를 바꾼다.
# PI_HID_BINARY 로 미리 빌드한 실행 파일을 지정하면 빌드를 건너뛴다(DEVELOPMENT.md).
# 오류에서 멈추고(-e) 정의되지 않은 변수를 오류로 본다(-u).
set -eu
# 상대 경로(native, run_pi_app.py)가 어디서 실행하든 맞도록 스크립트 위치로 옮긴다.
cd "$(dirname "$0")"
# 빌드는 매번 하지만 CMake 가 바뀐 파일만 다시 컴파일한다. --parallel 2 는 Pi 의 메모리·발열을 고려한 값으로 보인다.
if [ -z "${PI_HID_BINARY:-}" ]; then
    cmake -S native -B native/build -DCMAKE_BUILD_TYPE=Release
    cmake --build native/build --parallel 2
fi
# 시스템 OpenCV(python3-opencv)를 쓰려고 가상환경이 아닌 /usr/bin/python3 로 실행한다(PI_APP_README.md).
# exec 로 셸을 바꿔 시그널이 Python 앱에 바로 전달되게 한다.
exec /usr/bin/python3 run_pi_app.py
