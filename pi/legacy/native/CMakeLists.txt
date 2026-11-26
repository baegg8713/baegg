# Pi 앱의 네이티브 부품을 빌드하는 CMake 설정입니다(HID 계층·순수 계산 계층의 빌드 도구).
# start_pi.sh 가 native/build 에 Release 로 빌드하며, 산출물은 두 가지다:
#   pi_hid            : HID 실행 프로세스(main.cpp + hid_worker.cpp, Linux 에서는 bluez.cpp 추가). pi_app/native_hid.py 가 띄운다.
#   libpi_decision.so : 좌표 계산 공유 라이브러리(decision_math.cpp). pi_app/algorithms.py 가 ctypes 로 읽는다.
# 시스템 패키지로 nlohmann_json(3.9 이상)과 Linux 의 gio-2.0(pkg-config)이 필요하다.
cmake_minimum_required(VERSION 3.16)
project(pi_native LANGUAGES CXX)

# Threads 는 HidWorker·Replies·BlueZ 루프 스레드에, nlohmann_json 은 IPC JSON 에 쓴다.
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.9 REQUIRED)
add_executable(pi_hid main.cpp hid_worker.cpp)
# 구조적 바인딩·CTAD(std::lock_guard lock(m))·std::optional 을 쓰므로 C++17 이 필요하다.
target_compile_features(pi_hid PRIVATE cxx_std_17)
target_link_libraries(pi_hid PRIVATE Threads::Threads nlohmann_json::nlohmann_json)
# SHARED 로 만들어야 ctypes.CDLL 이 열 수 있다(이름은 Linux 에서 libpi_decision.so).
add_library(pi_decision SHARED decision_math.cpp)
target_compile_features(pi_decision PRIVATE cxx_std_17)
# BlueZ 전송은 Linux 에서만 넣는다. PI_BLUEZ 가 정의되지 않으면 main.cpp 는 --simulate 만 허용한다
# (다른 OS 에서도 모의 전송으로 테스트를 돌릴 수 있게 하려는 분기다).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
    target_sources(pi_hid PRIVATE bluez.cpp)
    target_link_libraries(pi_hid PRIVATE PkgConfig::GIO)
    target_compile_definitions(pi_hid PRIVATE PI_BLUEZ)
endif()
