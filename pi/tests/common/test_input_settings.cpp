// 입력 설정(우선순위·편집 가능한 시퀀스)의 읽기·검사·저장 모양 테스트입니다.
#include <catch2/catch_test_macros.hpp>

#include <stdexcept>

#include "common/input_settings.hpp"

using pi::common::InputKind;
using pi::common::InputSettings;
using Json = nlohmann::json;

// (앱으로서 설명) 설정 파일이 없을 때의 기본값은 예전 코드에 박혀 있던 값과 같다.
TEST_CASE("default input settings keep the former hardcoded sequences and priorities") {
    const auto settings = InputSettings::defaults();

    CHECK(settings.priority(InputKind::HunterClick) == 1);
    CHECK(settings.priority(InputKind::Manual) == 3);
    CHECK(settings.priority(InputKind::Battle) == 5);
    CHECK(settings.priority(InputKind::Retreat) == 9);
    CHECK(settings.steps(InputKind::CombatSetup) == Json::parse(R"([{"keyboard": "f"}])"));
    const auto old = InputSettings::from_json(Json::parse(R"({"sequences":{"leader_revive":[{"wait":500},{"keyboard":"enter"}]}})"));
    CHECK(old.steps(InputKind::LeaderRevive) == settings.steps(InputKind::LeaderRevive));
    CHECK(settings.steps(InputKind::LeaderRevive).size() == 9);
    CHECK(settings.steps(InputKind::HunterClick) ==
          Json::parse(R"([{"goto": "target"}, {"wait": 80}, {"click": 1}])"));
}

// (앱으로서 설명) 파일에 없는 키는 기본값을 쓰고, 퇴각 우선순위는 파일에 있어도 9 로 고정이다.
TEST_CASE("input settings fill missing keys with defaults and keep retreat fixed") {
    const auto settings = InputSettings::from_json(Json::parse(R"({"priorities": {"satiety": 6, "retreat": 1}})"));

    CHECK(settings.priority(InputKind::Satiety) == 6);
    CHECK(settings.priority(InputKind::Retreat) == 9);
    CHECK(settings.priority(InputKind::Battle) == 5);
    const auto migrated = InputSettings::from_json(Json::parse(
        R"({"priorities":{"login_tab":5,"satiety":6},"sequences":{"login_tab":[{"keyboard":"tab"}]}})"));
    CHECK(migrated.to_json() == settings.to_json());
}

// (앱으로서 설명) 범위 밖 우선순위·모르는 키·잘못된 시퀀스는 설정 전체를 거절한다.
TEST_CASE("input settings reject out of range priorities, unknown keys and broken sequences") {
    CHECK_THROWS_AS(InputSettings::from_json(Json::parse(R"({"priorities": {"satiety": 9}})")), std::invalid_argument);
    CHECK_THROWS_AS(InputSettings::from_json(Json::parse(R"({"priorities": {"satiety": 0}})")), std::invalid_argument);
    CHECK_THROWS_AS(InputSettings::from_json(Json::parse(R"({"priorities": {"satiey": 2}})")), std::invalid_argument);
    CHECK_THROWS_AS(InputSettings::from_json(Json::parse(R"({"sequences": {"combat_setup": []}})")),
                    std::invalid_argument);
    CHECK_THROWS_AS(InputSettings::from_json(Json::parse(R"({"sequences": {"battle": [{"keyboard": "e"}]}})")),
                    std::invalid_argument);
}

// (앱으로서 설명) 사냥 우클릭 시퀀스는 goto "target" 이 있어야 하고, 실행 때 그 자리가 몬스터 좌표로 바뀐다.
TEST_CASE("hunter click sequence needs a target goto that resolves to the chosen point") {
    CHECK_THROWS_AS(InputSettings::from_json(Json::parse(R"({"sequences": {"hunter_click": [{"click": 1}]}})")),
                    std::invalid_argument);
    const auto settings = InputSettings::from_json(
        Json::parse(R"({"sequences": {"hunter_click": [{"goto": "target"}, {"wait": 120}, {"click": 1}]}})"));

    const auto resolved = pi::common::resolve_target(settings.steps(InputKind::HunterClick), 700, 450);

    CHECK(resolved == Json::parse(R"([{"goto": {"x": 700, "y": 450}}, {"wait": 120}, {"click": 1}])"));
}

// (앱으로서 설명) 저장 모양을 다시 읽으면 같은 설정이 된다.
TEST_CASE("input settings round trip through json") {
    auto settings = InputSettings::defaults();
    settings.priorities[InputKind::Satiety] = 7;
    settings.sequences[InputKind::CombatSetup] = Json::parse(R"([{"keyboard": "g"}])");

    const auto again = InputSettings::from_json(settings.to_json());

    CHECK(again.priority(InputKind::Satiety) == 7);
    CHECK(again.steps(InputKind::CombatSetup) == Json::parse(R"([{"keyboard": "g"}])"));
    CHECK(again.to_json() == settings.to_json());
}
