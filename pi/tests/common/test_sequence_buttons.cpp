// 시퀀스 버튼 목록 읽기와 휴대폰 버튼 배정 해석 테스트입니다.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <stdexcept>

#include "common/sequence_buttons.hpp"

using pi::common::MobileSlots;
using pi::common::SequenceButton;
using Json = nlohmann::json;

namespace {

std::vector<SequenceButton> buttons(std::initializer_list<const char*> names) {
    std::vector<SequenceButton> out;
    for (const char* name : names) out.push_back(SequenceButton{name, Json::parse(R"([{"keyboard": "a"}])")});
    return out;
}

}  // namespace

// (앱으로서 설명) 버튼 하나라도 틀리면 목록 전체를 거절하고, 이름 없는 버튼은 Python KeyError 문구로 알린다.
TEST_CASE("sequence buttons are parsed all or nothing") {
    auto items = pi::common::parse_sequence_buttons(Json::parse(R"([{"name": "거상", "steps": [{"keyboard": "a"}]}])"));
    REQUIRE(items.size() == 1);
    CHECK(items[0].name == "거상");

    CHECK_THROWS_AS(pi::common::parse_sequence_buttons(Json::object()), std::invalid_argument);
    CHECK_THROWS_WITH(pi::common::parse_sequence_buttons(Json::parse(R"([{"steps": []}])")), "'name'");
    CHECK_THROWS_WITH(pi::common::parse_sequence_buttons(Json::parse(R"([{"name": "  ", "steps": [{"keyboard": "a"}]}])")),
                      "버튼 이름이 비어 있습니다.");
}

// (앱으로서 설명) 배정 파일이 없으면 예전처럼 앞 5개가 차례로 올라가고, 6번째부터는 휴대폰에 보이지 않는다.
TEST_CASE("without a slot file the first five buttons fill the phone slots") {
    auto list = buttons({"a", "b", "c", "d", "e", "f"});

    auto views = pi::common::resolve_mobile_slots(std::nullopt, list);

    CHECK(views[0].name == "a");
    CHECK(views[0].index == 0u);
    CHECK(views[4].name == "e");
    CHECK(views[4].index == 4u);
}

// (앱으로서 설명) 배정은 이름으로 찾는다. 빈 칸은 비어 있고, 목록에 없는 이름은 실행할 버튼이 없다.
TEST_CASE("slot names resolve to buttons by name and keep missing names") {
    auto list = buttons({"a", "b", "c"});
    MobileSlots slots;
    slots.names = {"c", "", "없는 버튼", "a", ""};

    auto views = pi::common::resolve_mobile_slots(slots, list);

    CHECK(views[0].index == 2u);
    CHECK(views[1].name.empty());
    CHECK_FALSE(views[1].index.has_value());
    CHECK(views[2].name == "없는 버튼");
    CHECK_FALSE(views[2].index.has_value());
    CHECK(views[3].index == 0u);
}

// (앱으로서 설명) 저장 모양을 다시 읽으면 같은 배정이고, null 칸은 빈 칸으로 읽는다. 칸 수가 다르면 거절한다.
TEST_CASE("mobile slots round trip and reject wrong shapes") {
    MobileSlots slots;
    slots.names = {"a", "", "b", "", ""};

    CHECK(MobileSlots::from_json(slots.to_json()).names == slots.names);
    CHECK(MobileSlots::from_json(Json::parse(R"({"slots": ["a", null, "", "", ""]})")).names[1].empty());
    CHECK_THROWS_AS(MobileSlots::from_json(Json::parse(R"({"slots": ["a"]})")), std::invalid_argument);
    CHECK_THROWS_AS(MobileSlots::from_json(Json::parse(R"({"slots": [1, "", "", "", ""]})")), std::invalid_argument);
    CHECK_THROWS_AS(MobileSlots::from_json(Json::array()), std::invalid_argument);
}

// (앱으로서 설명) 저장할 때는 목록에 없는 이름을 칸 번호와 함께 거절한다.
TEST_CASE("saving a slot that names a missing button is refused") {
    MobileSlots slots;
    slots.names = {"a", "", "없는 버튼", "", ""};

    CHECK_NOTHROW(MobileSlots{{"a", "", "", "", ""}}.validate(buttons({"a"})));
    CHECK_THROWS_WITH(slots.validate(buttons({"a"})), "3번 칸의 '없는 버튼' 버튼이 시퀀스 목록에 없습니다.");
}
