#include "app/app_options.hpp"

#include <cstdlib>
#include <filesystem>

#ifndef PI_APP_ROOT_DEFAULT
#define PI_APP_ROOT_DEFAULT "."
#endif

namespace pi::app {

namespace {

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

AppOptions options_for_root(const std::string& root) {
    namespace fs = std::filesystem;
    const fs::path base(root);
    AppOptions options;
    options.root = root;
    options.lookup_path = (base / "gersang_lookup.json").string();
    options.storage.log_dir = (base / "logs").string();
    options.storage.satiety_sequence = (base / "포만감.json").string();
    options.capture.snapshot_dir = (base / "logs" / "packet_snapshots").string();
    return options;
}

AppOptions options_from_environment(const std::string& root) {
    AppOptions options = options_for_root(root);
    if (std::string adapter = env_text("PI_HID_ADAPTER"); !adapter.empty()) options.hid.adapter = adapter;
    options.hid.simulate = env_text("PI_HID_SIMULATE") == "1";
    return options;
}

}  // namespace pi::app
