// 주기적 재접속 설정의 읽기·검사·경로 해석 테스트입니다.
#include <catch2/catch_test_macros.hpp>

#include <stdexcept>

#include "common/reconnect_settings.hpp"

using pi::common::ReconnectSettings;
using Json = nlohmann::json;

// (앱으로서 설명) enabled 가 없는 예전 reconnect.json 은 켜진 것으로 읽고, 새 대기 시간은 0 이다.
TEST_CASE("old reconnect files without enabled are read as enabled with no delays") {
    const auto settings = ReconnectSettings::from_json(Json::parse(
        R"({"interval_seconds": 1800, "sequence_1": "a.json", "sequence_2": "b.json", "command": ["python3", "x.py"]})"));

    CHECK(settings.enabled);
    CHECK(settings.interval_seconds == 1800);
    CHECK(settings.command == std::vector<std::string>{"python3", "x.py"});
    CHECK(settings.photo_delay_seconds == 0);
    CHECK(settings.login_delay_seconds == 0);
}

// (앱으로서 설명) 켜져 있을 때 주기·명령이 없거나 대기가 범위를 넘으면 거절하고, 꺼져 있으면 주기는 보지 않는다.
TEST_CASE("reconnect settings validate interval, command and delays") {
    CHECK_THROWS_AS(ReconnectSettings::from_json(Json::parse(R"({"interval_seconds": 0})")), std::invalid_argument);
    CHECK_THROWS_AS(ReconnectSettings::from_json(Json::parse(R"({"command": []})")), std::invalid_argument);
    CHECK_THROWS_AS(ReconnectSettings::from_json(Json::parse(R"({"photo_delay_seconds": -1})")), std::invalid_argument);
    CHECK_THROWS_AS(ReconnectSettings::from_json(Json::parse(R"({"interval": 10})")), std::invalid_argument);
    CHECK_NOTHROW(ReconnectSettings::from_json(Json::parse(R"({"enabled": false, "interval_seconds": 0})")));
}

// (앱으로서 설명) 저장 모양을 다시 읽으면 같은 설정이 된다.
TEST_CASE("reconnect settings round trip through json") {
    ReconnectSettings settings;
    settings.enabled = true;
    settings.photo_delay_seconds = 2.5;
    settings.login_delay_seconds = 4;

    const auto again = ReconnectSettings::from_json(settings.to_json());

    CHECK(again.to_json() == settings.to_json());
}

// (앱으로서 설명) 상대 경로는 pi 디렉터리 기준으로 풀고, 절대 경로는 그대로 둔다.
TEST_CASE("relative reconnect paths resolve against the pi directory") {
    CHECK(pi::common::resolve_reconnect_path("/home/pi/baegg/pi", "../seq.json") == "/home/pi/baegg/seq.json");
    CHECK(pi::common::resolve_reconnect_path("/home/pi/baegg/pi", "/etc/seq.json") == "/etc/seq.json");
}
