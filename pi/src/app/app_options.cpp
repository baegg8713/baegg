/*
 * [파일 개요] src/app/app_options.cpp — 경로 규칙과 환경 변수 읽기 구현
 *
 * (앱으로서 설명)
 *   root(=pi 디렉터리) 아래에 gersang_lookup.json, logs/, 포만감.json, logs/packet_snapshots 경로를 만든다.
 *   root 의 기본값은 CMake 가 컴파일할 때 넣은 소스 디렉터리(PI_APP_ROOT_DEFAULT)이고, 환경 변수 PI_APP_ROOT 로 바꿀 수 있다.
 *
 * (개발지식을 위한 설명)
 *   빌드 시스템이 컴파일 정의(-DPI_APP_ROOT_DEFAULT="...")로 값을 넣어 주는 기법. CMakeLists.txt 의 target_compile_definitions 참고.
 *
 * (언어/문법 설명) 전처리기 #ifndef/#define, std::filesystem::path 의 / 연산자(경로 이어 붙이기), if 초기화문이 쓰인다.
 */
#include "app/app_options.hpp"

#include <cstdlib>
#include <filesystem>
// (언어/문법 설명) #ifndef X / #define X 값 / #endif : 빌드가 X 를 정의해 주지 않았을 때만 기본값 "." 을 정의한다(전처리기 단계).

#ifndef PI_APP_ROOT_DEFAULT
#define PI_APP_ROOT_DEFAULT "."
#endif

namespace pi::app {

namespace {

// (언어/문법 설명) std::getenv 는 변수가 없으면 nullptr 를 돌려준다. nullptr 로 std::string 을 만들면 미정의 동작이라 삼항 연산자로 먼저 검사한다.
// env_text 는 환경 변수 값입니다(없거나 비어 있으면 빈 문자열).
// 빈 값을 "지정하지 않음" 으로 보아 셸에서 VAR= 로 지운 경우도 기본값을 쓰게 한다.
std::string env_text(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

}  // namespace

std::string default_root() {
    std::string root = env_text("PI_APP_ROOT");
    if (root.empty()) root = PI_APP_ROOT_DEFAULT;
    return root;
}

// (언어/문법 설명) namespace fs = std::filesystem; 는 네임스페이스 별칭. base / "logs" 는 경로 구분자를 알아서 붙여 주는 operator/ 다.
AppOptions options_for_root(const std::string& root) {
    namespace fs = std::filesystem;
    const fs::path base(root);
    AppOptions options;
    options.root = root;
    options.screen.shuffle_script = (base / ".." / "shuffle_live.py").string();
    options.lookup_path = (base / "gersang_lookup.json").string();
    options.storage.log_dir = (base / "logs").string();
    options.storage.satiety_sequence = (base / "포만감.json").string();
    options.storage.reconnect = (base / "reconnect.json").string();
    options.capture.snapshot_dir = (base / "logs" / "packet_snapshots").string();
    return options;
}

AppOptions options_from_environment(const std::string& root) {
    AppOptions options = options_for_root(root);
    // (언어/문법 설명) if (std::string adapter = ...; !adapter.empty()) : C++17 if 초기화문. adapter 변수는 이 if 안에서만 존재한다.
    if (std::string adapter = env_text("PI_HID_ADAPTER"); !adapter.empty()) options.hid.adapter = adapter;
    options.hid.simulate = env_text("PI_HID_SIMULATE") == "1";
    return options;
}

}  // namespace pi::app
