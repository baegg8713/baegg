// 휴대폰 원격 패널 설정 구현입니다(mobile_config.hpp 설명 참고).
#include "app/mobile_config.hpp"

#include <stdexcept>

namespace pi::app {

namespace {

// text_at 은 문자열 키를 읽습니다(없으면 빈 문자열, 문자열이 아니면 std::invalid_argument).
// 손으로 고친 파일에서 숫자·null 이 조용히 빈 값으로 읽혀 다른 방식으로 뜨지 않게 거절한다.
std::string text_at(const nlohmann::json& data, const char* key) {
    if (!data.contains(key) || data[key].is_null()) return "";
    if (!data[key].is_string()) throw std::invalid_argument(std::string(key) + " 은 문자열이어야 합니다.");
    return data[key].get<std::string>();
}

// kTopicChars 는 ntfy 주제 이름에 쓸 수 있는 글자입니다.
// URL 경로에 그대로 붙이므로 '/'·'?' 같은 글자가 들어가 다른 주소로 보내지 않게 한다.
constexpr const char* kTopicChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";

}  // namespace

MobileConfig MobileConfig::from_json(const nlohmann::json& data) {
    if (!data.is_object()) throw std::invalid_argument("mobile.json 은 JSON 객체여야 합니다.");
    MobileConfig config;
    config.token = text_at(data, "token");
    if (config.token.size() < 16) throw std::invalid_argument("접속 키(token)는 16자 이상이어야 합니다.");
    if (data.contains("bind")) config.bind = text_at(data, "bind");
    if (data.contains("port")) {
        if (!data["port"].is_number_integer()) throw std::invalid_argument("port 는 정수여야 합니다.");
        config.port = data["port"].get<int>();
    }
    if (config.port < 1 || config.port > 65535) throw std::invalid_argument("port 는 1~65535 사이여야 합니다.");
    config.panel_url = text_at(data, "panel_url");
    config.webpush_key = text_at(data, "webpush_key");
    config.ntfy_topic = text_at(data, "ntfy_topic");
    if (config.web_push() && config.panel_url.rfind("https://", 0) != 0)
        throw std::invalid_argument("외부 접속 설정에 panel_url(https://…)이 없습니다. sh mobile/install.sh 를 다시 실행하세요.");
    if (config.ntfy() && (config.ntfy_topic.size() < 16 || config.ntfy_topic.size() > 64 ||
                          config.ntfy_topic.find_first_not_of(kTopicChars) != std::string::npos))
        throw std::invalid_argument("ntfy 주제(ntfy_topic)는 영문·숫자·_- 로 16~64자여야 합니다.");
    return config;
}

std::string MobileConfig::address(const std::string& host_name) const {
    if (web_push()) return panel_url;
    return "http://" + host_name + ".local:" + std::to_string(port) + "/";
}

std::string MobileConfig::notify_text() const {
    if (web_push()) return "패널 앱 푸시(Web Push) · 휴대폰 패널의 '알림·기기' 화면에서 켭니다";
    if (ntfy()) return "ntfy 앱 · 구독 주제 " + ntfy_topic;
    return "끔 (알림 없이 패널만 사용)";
}

}  // namespace pi::app
