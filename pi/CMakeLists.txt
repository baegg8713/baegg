#[[
[파일 개요] CMakeLists.txt — pi_app 전체의 빌드 설정

(앱으로서 설명)
  이 파일 하나가 "무엇을, 어떤 라이브러리와 함께, 어떤 순서로 컴파일할지" 를 정한다.
  결과물: 실행 파일 build/pi_app(앱 본체), build/decode_pcap(오프라인 해석 도구),
  build/test_*(계층별 테스트 실행 파일). start_pi.sh 는 이 파일로 build/ 를 설정하고 pi_app 만 빌드한다.

(개발지식을 위한 설명)
  CMake 는 "빌드 시스템 생성기" 다. 직접 컴파일하지 않고 Ninja(build.ninja)나 Make(Makefile) 파일을 만들어 준다.
    1단계 설정(configure): cmake -S . -B build -G Ninja      → build/ 에 CMakeCache.txt, build.ninja 생성
    2단계 빌드(build):     cmake --build build -j6            → 실제 g++ 호출(바뀐 파일만 다시 컴파일)
    3단계 테스트:          ctest --test-dir build -j4          → add_test/catch_discover_tests 로 등록한 테스트 실행
  "타깃(target)" 이 핵심 개념이다. add_library / add_executable 이 타깃을 만들고, target_link_libraries 로
  타깃끼리 의존을 잇는다. PUBLIC 으로 이은 include 경로·링크 대상은 그 타깃을 쓰는 쪽에도 전파된다.
  이 프로젝트는 "계층마다 정적 라이브러리(.a) 하나" 로 나눠, 링크 관계 자체가 아키텍처(ARCHITECTURE.md §3)를 표현한다.
  예: pi_state 는 pi_decide 를 링크하지 않으므로 상태 계층이 판단 계층 함수를 부르면 링크 단계에서 실패한다.

(언어/문법 설명)
  지금 읽는 이 블록은 CMake 의 블록 주석이다: 샵 + 여는 대괄호 두 개로 시작해 닫는 대괄호 두 개로 끝난다
  (블록 안에 닫는 대괄호 두 개를 연달아 쓰면 거기서 주석이 끝나 버리므로 쓰지 않는다).
  CMake 언어는 모든 것이 "명령(인자...)" 형태이고, 변수는 set(이름 값), 값 참조는 ${이름} 이다.
  인자는 공백으로 구분된 문자열 목록이며, 목록(list)은 내부적으로 세미콜론으로 이어진 문자열이다.
]]
# pi_app: Raspberry Pi 거상 자동 입력 앱 (C++ 판).
# 구조와 계층 규칙은 ARCHITECTURE.md. 계층 사이의 include 규칙은 tools/check_layers.cmake 가 테스트로 검사한다.
cmake_minimum_required(VERSION 3.20)  # (개발지식을 위한 설명) 이보다 낮은 CMake 로는 설정을 거부한다. 3.20 이후 기능(CONFIGURE_DEPENDS 등)의 동작을 고정한다.
project(pi_app LANGUAGES CXX)  # (언어/문법 설명) 프로젝트 이름과 언어. CXX = C++. C 컴파일러는 찾지 않는다.

# (언어/문법 설명) C++20 표준을 쓴다. REQUIRED ON 은 컴파일러가 C++20 을 못 하면 오류, EXTENSIONS OFF 는 -std=gnu++20 대신 -std=c++20(표준만).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# (개발지식을 위한 설명) build/compile_commands.json 을 만든다. clangd·VS Code 같은 편집기가 이 파일로 include 경로와 플래그를 알아
#   "정의로 이동"·자동완성을 정확히 해 준다. 공부할 때 편집기에 build/ 를 지정하면 코드 탐색이 훨씬 쉽다.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# (개발지식을 위한 설명) 빌드 종류를 안 주면 Release(-O3 -DNDEBUG, 최적화·assert 끔)로 한다.
#   디버거(gdb)로 한 줄씩 따라가며 공부하려면 별도 디렉터리에 -DCMAKE_BUILD_TYPE=Debug 로 설정한다(예: build-debug/).
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# (언어/문법 설명) option(이름 "설명" 기본값) 은 -D이름=ON/OFF 로 바꿀 수 있는 불리언 캐시 변수다.
# (앱으로서 설명) Pi 에서는 start_pi.sh 가 PI_BUILD_TESTS=OFF 로 테스트를 빼고, 개발 PC 에서는 기본값 ON 으로 테스트까지 빌드한다.
option(PI_BUILD_TESTS "테스트 빌드" ON)
option(PI_BUILD_UI "ImGui/SDL2 화면 빌드 (끄면 화면 없이 엔진만 실행)" ON)

#[[
(개발지식을 위한 설명) 외부 라이브러리 찾기
  find_package 는 라이브러리가 설치한 CMake 설정 파일(xxxConfig.cmake)로 찾고, pkg_check_modules 는 pkg-config(.pc 파일)로 찾는다.
  IMPORTED_TARGET 을 주면 PkgConfig::OPENCV 처럼 "가져온 타깃" 이 생겨, 링크만 하면 include 경로·링크 플래그가 함께 붙는다.
  REQUIRED 는 못 찾으면 설정 단계에서 바로 실패시킨다(빌드 중간에 헤더가 없다는 오류보다 원인이 분명하다).
(앱으로서 설명) 각 라이브러리의 용도
  Threads       std::thread(pthread)   — 엔진·캡처·판독·HID 등 여러 스레드
  nlohmann_json JSON                   — 시퀀스·설정 파일·패킷 레코드
  opencv4       영상 처리              — 노트북 화면(JPEG) 판독(미니맵·체력바·퇴각 창), PNG 저장
  libpcap       패킷 캡처              — 노트북↔게임 서버 TCP 를 Pi 에서 엿봄
  gio-2.0       GLib D-Bus             — BlueZ(리눅스 블루투스 데몬)에 BLE HID 장치 등록
]]
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.9 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENCV REQUIRED IMPORTED_TARGET opencv4)
pkg_check_modules(PCAP REQUIRED IMPORTED_TARGET libpcap)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)

# (개발지식을 위한 설명) 경고를 넓게 켠다(-Wall -Wextra). 사용하지 않는 매개변수 경고만 끈다(인터페이스 구현에서 흔해 잡음이 많다).
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

#[[
(개발지식을 위한 설명) pi_layer — 계층 하나를 정적 라이브러리 하나로 만드는 함수
  사용: pi_layer(<타깃 이름> <src 아래 디렉터리> <의존 타깃...>)
  - file(GLOB_RECURSE ... CONFIGURE_DEPENDS) 로 디렉터리의 .cpp 를 모두 모은다. CONFIGURE_DEPENDS 덕분에 .cpp 를 새로 만들어도
    다음 빌드 때 CMake 가 다시 globbing 해 자동으로 포함한다(CMakeLists 를 고치지 않아도 된다).
  - .cpp 가 있으면 STATIC 라이브러리(lib<이름>.a), 헤더만 있으면 INTERFACE 라이브러리(컴파일 결과 없이 include 경로·의존만 전파).
    예: messages/ 는 값 struct 헤더뿐이라 INTERFACE 가 된다.
  - target_include_directories(... src) 덕분에 모든 코드가 #include "bus/bus.hpp" 처럼 src/ 기준 경로로 include 한다.
(언어/문법 설명)
  function(이름 인자1 인자2) 에서 선언하지 않은 나머지 인자는 ${ARGN} 으로 받는다. 여기서는 의존 타깃 목록이 ARGN 이다.
  if(sources) 는 목록이 비어 있지 않으면 참이다.
]]
# 계층마다 정적 라이브러리 하나. 디렉터리의 .cpp 를 모두 넣는다(파일을 더해도 CMake 를 고치지 않게).
# 뒤의 인자는 의존 대상이다. 아직 .cpp 가 없는 계층은 INTERFACE 라이브러리가 된다.
function(pi_layer name dir)
    file(GLOB_RECURSE sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/${dir}/*.cpp)
    if(sources)
        add_library(${name} STATIC ${sources})
        target_include_directories(${name} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(${name} PUBLIC ${ARGN})
    else()
        add_library(${name} INTERFACE)
        target_include_directories(${name} INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(${name} INTERFACE ${ARGN})
    endif()
endfunction()

# (앱으로서 설명) 기반 3개: 메시지 버스(bus), 계층 사이 계약인 메시지 struct(messages), 여러 계층이 쓰는 순수 함수(common: 시퀀스 검증 등).
pi_layer(pi_bus bus Threads::Threads)

pi_layer(pi_messages messages nlohmann_json::nlohmann_json)

pi_layer(pi_common common nlohmann_json::nlohmann_json)

# (앱으로서 설명) 해석(interpret: 패킷 바이트·화면 JPEG → 사건/판독) → 상태(state: 월드·내 캐릭터) → 판단(decide: 다음 입력 결정).
#   OpenCV 는 화면 판독을 하는 interpret 만 링크한다. 판단 계층은 영상 라이브러리를 모른다.
# 내부 3계층: 해석 → 상태 → 판단. 서로 링크하지 않고 버스·메시지·common 에만 의존한다.
pi_layer(pi_interpret interpret pi_bus pi_messages pi_common PkgConfig::OPENCV Threads::Threads)

pi_layer(pi_state state pi_bus pi_messages pi_common)

pi_layer(pi_decide decide pi_bus pi_messages pi_common)

# (앱으로서 설명) adapter 는 바깥 세계와 닿는 곳이다: capture=libpcap 패킷, screen=노트북 화면 TCP, hid=BlueZ 블루투스 HID, storage=파일.
# (개발지식을 위한 설명) 외부 라이브러리 의존을 adapter 에 가둔다(헥사고날/포트-어댑터 구조). 예: libpcap 은 pi_adapter_capture 만 링크한다.
# 외부 경계(adapter). 서로 링크하지 않는다.
pi_layer(pi_adapter_capture adapters/capture pi_bus pi_messages pi_common PkgConfig::PCAP Threads::Threads)

pi_layer(pi_adapter_screen adapters/screen pi_bus pi_messages pi_common PkgConfig::OPENCV Threads::Threads)

pi_layer(pi_adapter_hid adapters/hid pi_bus pi_messages pi_common PkgConfig::GIO Threads::Threads)

pi_layer(pi_adapter_storage adapters/storage pi_bus pi_messages pi_common PkgConfig::OPENCV Threads::Threads)

set(PI_ADAPTERS pi_adapter_capture pi_adapter_screen pi_adapter_hid pi_adapter_storage)  # (언어/문법 설명) 목록 변수. 아래에서 ${PI_ADAPTERS} 로 한 번에 링크한다.

# (앱으로서 설명) 화면(UI)은 Dear ImGui(즉시 모드 GUI) + SDL2(창·입력) + OpenGL(그리기)이다. 끄면(-DPI_BUILD_UI=OFF) 화면 없이 엔진만 돈다.
if(PI_BUILD_UI)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    pkg_check_modules(IMGUI REQUIRED IMPORTED_TARGET imgui)
    find_package(OpenGL REQUIRED)
    pi_layer(pi_ui ui pi_bus pi_messages pi_common PkgConfig::SDL2 PkgConfig::IMGUI OpenGL::GL)
endif()

#[[
(앱으로서 설명) 조립 지점(app)
  src/app/app.cpp 의 App 이 모든 계층·adapter 객체를 만들어 하나의 Bus 에 붙이고 엔진 스레드를 돌린다.
  main.cpp 는 프로세스 시작(시그널·CPU 예약·UI 루프)만 맡는다.
(개발지식을 위한 설명)
  main.cpp 를 뺀 app/*.cpp 를 pi_app_core 라이브러리로 묶는 이유: 통합 테스트(tests/app)가 운영과 "똑같은 조립 코드" 를 링크해
  검증하게 하려는 것이다. 테스트용 조립을 따로 만들면 운영 조립과 어긋나도 테스트가 모른다.
  target_compile_definitions(... PI_APP_ROOT_DEFAULT="...") 는 컴파일러에 -DPI_APP_ROOT_DEFAULT="/경로/pi" 를 넘겨
  코드에서 그 이름을 문자열 상수처럼 쓰게 한다(소스 디렉터리를 실행 파일에 박아 넣음. 실행 때 PI_APP_ROOT 환경 변수로 덮어쓴다).
(언어/문법 설명)
  list(FILTER 목록 EXCLUDE REGEX 정규식) 은 정규식에 맞는 항목을 목록에서 뺀다. "/main\\.cpp$" 의 \\. 는 CMake 문자열 이스케이프를 거쳐 정규식 \. (점 문자)가 된다.
  PRIVATE 링크는 이 타깃에만 적용되고 쓰는 쪽으로 전파되지 않는다.
]]
# 조립 지점: 모든 계층과 adapter 를 버스에 붙이고 엔진 루프를 돈다.
# main.cpp 밖의 조립 코드(App)는 pi_app_core 라이브러리로 묶어 통합 테스트(test_app)가 운영과 같은 조립을 쓰게 한다.
# pi_app_core 는 UI 를 모른다(UI 는 main 이 PI_WITH_UI 일 때만 붙인다).
file(GLOB app_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/app/*.cpp)
list(FILTER app_sources EXCLUDE REGEX "/main\\.cpp$")
if(app_sources)
    add_library(pi_app_core STATIC ${app_sources})
    pkg_check_modules(MOBILE_HTTP QUIET IMPORTED_TARGET cpp-httplib)
    pkg_check_modules(MOBILE_CURL QUIET IMPORTED_TARGET libcurl)
    if(MOBILE_HTTP_FOUND AND MOBILE_CURL_FOUND)
        target_compile_definitions(pi_app_core PRIVATE PI_MOBILE_HTTP)
        target_link_libraries(pi_app_core PRIVATE PkgConfig::MOBILE_HTTP PkgConfig::MOBILE_CURL)
    endif()
    target_include_directories(pi_app_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(pi_app_core PUBLIC pi_interpret pi_state pi_decide ${PI_ADAPTERS})
    # 기본 pi 디렉터리(logs/·포만감.json·gersang_lookup.json)는 소스 트리다. 실행 때 PI_APP_ROOT 로 바꿀 수 있다.
    target_compile_definitions(pi_app_core PRIVATE PI_APP_ROOT_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()
# (앱으로서 설명) 실행 파일 pi_app = main.cpp + pi_app_core (+ UI). PI_WITH_UI=1 매크로가 있으면 main.cpp 가 #if 로 UI 코드를 켠다.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/app/main.cpp AND TARGET pi_app_core)
    add_executable(pi_app ${CMAKE_CURRENT_SOURCE_DIR}/src/app/main.cpp)
    target_link_libraries(pi_app PRIVATE pi_app_core)
    if(PI_BUILD_UI)
        target_link_libraries(pi_app PRIVATE pi_ui)
        target_compile_definitions(pi_app PRIVATE PI_WITH_UI=1)
    endif()
endif()

# (언어/문법 설명) foreach 로 tools/*.cpp 마다 같은 이름의 실행 파일을 만든다. NAME_WE = 확장자 뺀 파일 이름(decode_pcap.cpp → decode_pcap).
# 도구: 오프라인 pcapng 해석(Python gersang_pcap_offline_decoder 대신).
file(GLOB tool_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp)
foreach(tool ${tool_sources})
    get_filename_component(tool_name ${tool} NAME_WE)
    add_executable(${tool_name} ${tool})
    target_link_libraries(${tool_name} PRIVATE pi_interpret)
endforeach()

#[[
(개발지식을 위한 설명) 테스트 구성
  - Catch2 v3 테스트 프레임워크를 쓴다. Catch2::Catch2WithMain 을 링크하면 main() 을 직접 쓰지 않아도 된다.
  - include(CTest) 가 enable_testing() 과 ctest 연동을, include(Catch) 가 catch_discover_tests 를 제공한다.
    catch_discover_tests 는 빌드 뒤 테스트 실행 파일에게 TEST_CASE 목록을 물어 케이스 하나하나를 ctest 테스트로 등록한다
    (그래서 ctest 출력에 영어 문장 이름이 363개쯤 보인다).
  - 계층마다 테스트 실행 파일 하나이고 그 계층 라이브러리만 링크한다 → 테스트가 다른 계층에 몰래 기대지 못한다.
  - PI_TEST_DATA 매크로로 tests/data 절대 경로를 넘겨, 어느 디렉터리에서 ctest 를 돌려도 골든 데이터를 찾는다.
  - architecture_layers 는 C++ 가 아니라 cmake -P 로 tools/check_layers.cmake 스크립트를 실행하는 테스트다(include 규칙 검사).
  특정 테스트만: ctest --test-dir build -R "Bus" --output-on-failure   또는   build/test_bus "테스트 이름"
]]
if(PI_BUILD_TESTS)
    find_package(Catch2 3 REQUIRED)
    include(CTest)
    include(Catch)
    # tests/<계층>/*.cpp 를 계층마다 테스트 실행 파일 하나로 만든다. 테스트는 그 계층 라이브러리만 링크한다.
    function(pi_tests name dir)
        file(GLOB_RECURSE sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/${dir}/*.cpp)
        if(sources)
            add_executable(${name} ${sources})
            target_link_libraries(${name} PRIVATE ${ARGN} Catch2::Catch2WithMain)
            target_compile_definitions(${name} PRIVATE
                PI_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
                PI_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
            catch_discover_tests(${name})
        endif()
    endfunction()
    pi_tests(test_bus bus pi_bus pi_messages)
    pi_tests(test_common common pi_common)
    pi_tests(test_interpret interpret pi_interpret)
    pi_tests(test_state state pi_state)
    pi_tests(test_decide decide pi_decide)
    pi_tests(test_adapters adapters ${PI_ADAPTERS})
    if(PI_BUILD_UI)
        pi_tests(test_ui ui pi_ui)
    endif()
    if(TARGET pi_app_core)
        pi_tests(test_app app pi_app_core)
        # 휴대폰 패널을 함께 빌드했으면 테스트도 HTTP 클라이언트로 실제 요청을 보내 확인한다(test_mobile_panel.cpp).
        if(MOBILE_HTTP_FOUND AND MOBILE_CURL_FOUND)
            target_compile_definitions(test_app PRIVATE PI_MOBILE_HTTP)
            target_link_libraries(test_app PRIVATE PkgConfig::MOBILE_HTTP)
        endif()
    endif()
    add_test(NAME architecture_layers
             COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_layers.cmake)
endif()
