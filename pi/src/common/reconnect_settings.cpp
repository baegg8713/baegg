// 주기적 재접속 설정 구현입니다(reconnect_settings.hpp 설명 참고).
#include "common/reconnect_settings.hpp"

#include <cmath>
#include <filesystem>
#include <stdexcept>

namespace pi::common {

using nlohmann::json;

namespace {

// number_at 은 객체의 숫자 키를 읽습니다(없으면 fallback, 숫자가 아니면 std::invalid_argument).
// 키마다 같은 형식 오류 문구를 내려고 한 곳에 둔다.
double number_at(const json& data, const char* key, double fallback) {
    if (!data.contains(key)) return fallback;
    if (!data[key].is_number()) throw std::invalid_argument(std::string(key) + " 은 숫자여야 합니다.");
    return data[key].get<double>();
}

// string_at 은 객체의 문자열 키를 읽습니다(없으면 fallback, 문자열이 아니면 std::invalid_argument).
// 경로 키가 숫자 등으로 잘못 적혀도 조용히 기본 경로를 쓰지 않게 거절한다.
std::string string_at(const json& data, const char* key, const std::string& fallback) {
    if (!data.contains(key)) return fallback;
    if (!data[key].is_string()) throw std::invalid_argument(std::string(key) + " 은 문자열이어야 합니다.");
    return data[key].get<std::string>();
}

// check_delay 는 대기 시간이 0~상한 사이인지 검사합니다.
// 음수·무한대·너무 큰 값은 재접속을 멈춘 것처럼 보이게 해서 거절한다.
void check_delay(const char* label, double seconds) {
    if (!std::isfinite(seconds) || seconds < 0 || seconds > kMaxReconnectDelaySeconds)
        throw std::invalid_argument(std::string(label) + "는 0~" + std::to_string(static_cast<int>(kMaxReconnectDelaySeconds)) +
                                    "초 사이여야 합니다.");
}

}  // namespace

ReconnectSettings ReconnectSettings::from_json(const json& data) {
    if (!data.is_object()) throw std::invalid_argument("재접속 설정은 JSON 객체여야 합니다.");
    static const char* const kKeys[] = {"enabled",  "interval_seconds", "sequence_1",         "sequence_2",
                                        "command",  "photo_delay_seconds", "login_delay_seconds"};
    for (const auto& [key, value] : data.items()) {
        bool known = false;
        for (const char* name : kKeys) known = known || key == name;
        if (!known) throw std::invalid_argument("모르는 재접속 설정 키: " + key);
    }
    ReconnectSettings settings;
    if (data.contains("enabled") && !data["enabled"].is_boolean())
        throw std::invalid_argument("enabled 는 true/false 여야 합니다.");
    settings.enabled = data.value("enabled", true);
    settings.interval_seconds = number_at(data, "interval_seconds", settings.interval_seconds);
    settings.sequence_1 = string_at(data, "sequence_1", settings.sequence_1);
    settings.sequence_2 = string_at(data, "sequence_2", settings.sequence_2);
    if (data.contains("command")) {
        const auto& command = data["command"];
        if (!command.is_array()) throw std::invalid_argument("command 는 문자열 목록이어야 합니다.");
        settings.command.clear();
        for (const auto& part : command) {
            if (!part.is_string()) throw std::invalid_argument("command 는 문자열 목록이어야 합니다.");
            settings.command.push_back(part.get<std::string>());
        }
    }
    settings.photo_delay_seconds = number_at(data, "photo_delay_seconds", 0);
    settings.login_delay_seconds = number_at(data, "login_delay_seconds", 0);
    settings.validate();
    return settings;
}

json ReconnectSettings::to_json() const {
    return json{{"enabled", enabled},
                {"interval_seconds", interval_seconds},
                {"sequence_1", sequence_1},
                {"sequence_2", sequence_2},
                {"command", command},
                {"photo_delay_seconds", photo_delay_seconds},
                {"login_delay_seconds", login_delay_seconds}};
}

void ReconnectSettings::validate() const {
    check_delay("사진 전 대기", photo_delay_seconds);
    check_delay("시퀀스 2 전 대기", login_delay_seconds);
    if (!enabled) return;
    if (!std::isfinite(interval_seconds) || interval_seconds <= 0)
        throw std::invalid_argument("재접속 주기는 0보다 큰 초여야 합니다.");
    if (sequence_1.empty() || sequence_2.empty()) throw std::invalid_argument("재접속 시퀀스 1·2 파일을 정하세요.");
    if (command.empty() || command.front().empty()) throw std::invalid_argument("스크립트 명령을 정하세요.");
}

std::string resolve_reconnect_path(const std::string& base, const std::string& path) {
    const std::filesystem::path given(path);
    if (given.is_absolute() || base.empty()) return given.lexically_normal().string();
    return std::filesystem::absolute(std::filesystem::path(base) / given).lexically_normal().string();
}

}  // namespace pi::common
