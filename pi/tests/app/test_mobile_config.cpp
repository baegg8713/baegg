// 휴대폰 원격 패널 설정(mobile.json) 읽기 테스트입니다.
#include <catch2/catch_test_macros.hpp>

#include <stdexcept>

#include "app/mobile_config.hpp"

using pi::app::MobileConfig;
using Json = nlohmann::json;

// (앱으로서 설명) 같은 LAN 방식은 .local 주소를 보이고, ntfy 주제가 있으면 그 주제를 알림 방식으로 보인다.
TEST_CASE("a LAN panel config gives a .local address and the ntfy topic") {
    auto config = MobileConfig::from_json(Json::parse(
        R"({"token": "0123456789abcdef0123", "port": 8088, "bind": "0.0.0.0", "ntfy_topic": "pi-0123456789abcdef"})"));

    CHECK(config.address("gersang-pi") == "http://gersang-pi.local:8088/");
    CHECK(config.ntfy());
    CHECK_FALSE(config.web_push());
    CHECK(config.notify_text() == "ntfy 앱 · 구독 주제 pi-0123456789abcdef");
}

// (앱으로서 설명) 외부 접속 방식은 Tailscale HTTPS 주소를 보이고, ntfy 주제가 남아 있어도 앱 푸시만 쓴다.
TEST_CASE("a remote panel config uses the https address and only web push") {
    auto config = MobileConfig::from_json(Json::parse(
        R"({"token": "0123456789abcdef0123", "bind": "127.0.0.1", "panel_url": "https://pi.tail.ts.net/",
            "webpush_key": "BKEY", "ntfy_topic": "pi-0123456789abcdef"})"));

    CHECK(config.address("gersang-pi") == "https://pi.tail.ts.net/");
    CHECK(config.web_push());
    CHECK_FALSE(config.ntfy());
}

// (앱으로서 설명) 짧은 키·틀린 포트·주소 없는 외부 접속·이상한 ntfy 주제는 패널을 띄우기 전에 거절한다.
TEST_CASE("broken panel configs are refused before the panel starts") {
    CHECK_THROWS_AS(MobileConfig::from_json(Json::parse(R"({"token": "short"})")), std::invalid_argument);
    CHECK_THROWS_AS(MobileConfig::from_json(Json::parse(R"({"token": "0123456789abcdef", "port": 0})")),
                    std::invalid_argument);
    CHECK_THROWS_AS(MobileConfig::from_json(Json::parse(R"({"token": "0123456789abcdef", "port": "8088"})")),
                    std::invalid_argument);
    CHECK_THROWS_AS(MobileConfig::from_json(Json::parse(R"({"token": "0123456789abcdef", "webpush_key": "K"})")),
                    std::invalid_argument);
    CHECK_THROWS_AS(MobileConfig::from_json(Json::parse(R"({"token": "0123456789abcdef", "ntfy_topic": "a/b"})")),
                    std::invalid_argument);
    CHECK(MobileConfig::from_json(Json::parse(R"({"token": "0123456789abcdef"})")).notify_text() ==
          "끔 (알림 없이 패널만 사용)");
}
