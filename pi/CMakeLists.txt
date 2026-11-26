# pi_app: Raspberry Pi 거상 자동 입력 앱 (C++ 판).
# 구조와 계층 규칙은 ARCHITECTURE.md. 계층 사이의 include 규칙은 tools/check_layers.cmake 가 테스트로 검사한다.
cmake_minimum_required(VERSION 3.20)
project(pi_app LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(PI_BUILD_TESTS "테스트 빌드" ON)
option(PI_BUILD_UI "ImGui/SDL2 화면 빌드 (끄면 화면 없이 엔진만 실행)" ON)

find_package(Threads REQUIRED)
find_package(nlohmann_json 3.9 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENCV REQUIRED IMPORTED_TARGET opencv4)
pkg_check_modules(PCAP REQUIRED IMPORTED_TARGET libpcap)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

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

pi_layer(pi_bus bus Threads::Threads)

pi_layer(pi_messages messages nlohmann_json::nlohmann_json)

pi_layer(pi_common common nlohmann_json::nlohmann_json)

# 내부 3계층: 해석 → 상태 → 판단. 서로 링크하지 않고 버스·메시지·common 에만 의존한다.
pi_layer(pi_interpret interpret pi_bus pi_messages pi_common PkgConfig::OPENCV Threads::Threads)

pi_layer(pi_state state pi_bus pi_messages pi_common)

pi_layer(pi_decide decide pi_bus pi_messages pi_common)

# 외부 경계(adapter). 서로 링크하지 않는다.
pi_layer(pi_adapter_capture adapters/capture pi_bus pi_messages pi_common PkgConfig::PCAP Threads::Threads)

pi_layer(pi_adapter_screen adapters/screen pi_bus pi_messages pi_common Threads::Threads)

pi_layer(pi_adapter_hid adapters/hid pi_bus pi_messages pi_common PkgConfig::GIO Threads::Threads)

pi_layer(pi_adapter_storage adapters/storage pi_bus pi_messages pi_common PkgConfig::OPENCV Threads::Threads)

set(PI_ADAPTERS pi_adapter_capture pi_adapter_screen pi_adapter_hid pi_adapter_storage)

if(PI_BUILD_UI)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    pkg_check_modules(IMGUI REQUIRED IMPORTED_TARGET imgui)
    find_package(OpenGL REQUIRED)
    pi_layer(pi_ui ui pi_bus pi_messages pi_common PkgConfig::SDL2 PkgConfig::IMGUI PkgConfig::OPENCV OpenGL::GL)
endif()

# 조립 지점: 모든 계층과 adapter 를 버스에 붙이고 엔진 루프를 돈다.
# main.cpp 밖의 조립 코드(App)는 pi_app_core 라이브러리로 묶어 통합 테스트(test_app)가 운영과 같은 조립을 쓰게 한다.
# pi_app_core 는 UI 를 모른다(UI 는 main 이 PI_WITH_UI 일 때만 붙인다).
file(GLOB app_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/app/*.cpp)
list(FILTER app_sources EXCLUDE REGEX "/main\\.cpp$")
if(app_sources)
    add_library(pi_app_core STATIC ${app_sources})
    target_include_directories(pi_app_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(pi_app_core PUBLIC pi_interpret pi_state pi_decide ${PI_ADAPTERS})
    # 기본 pi 디렉터리(logs/·포만감.json·gersang_lookup.json)는 소스 트리다. 실행 때 PI_APP_ROOT 로 바꿀 수 있다.
    target_compile_definitions(pi_app_core PRIVATE PI_APP_ROOT_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/app/main.cpp AND TARGET pi_app_core)
    add_executable(pi_app ${CMAKE_CURRENT_SOURCE_DIR}/src/app/main.cpp)
    target_link_libraries(pi_app PRIVATE pi_app_core)
    if(PI_BUILD_UI)
        target_link_libraries(pi_app PRIVATE pi_ui)
        target_compile_definitions(pi_app PRIVATE PI_WITH_UI=1)
    endif()
endif()

# 도구: 오프라인 pcapng 해석(Python gersang_pcap_offline_decoder 대신).
file(GLOB tool_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp)
foreach(tool ${tool_sources})
    get_filename_component(tool_name ${tool} NAME_WE)
    add_executable(${tool_name} ${tool})
    target_link_libraries(${tool_name} PRIVATE pi_interpret)
endforeach()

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
    endif()
    add_test(NAME architecture_layers
             COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_layers.cmake)
endif()
