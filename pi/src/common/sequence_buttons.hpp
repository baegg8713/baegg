/*
 * [파일 개요: common/sequence_buttons.hpp]
 * (앱으로서 설명) 시퀀스 탭의 저장 버튼 목록(~/.config/pi-packet/sequence_buttons.json)과,
 *   그중 휴대폰 패널 1~5번에 올릴 버튼 배정(~/.config/pi-packet/mobile_slots.json)을 읽고 검사한다.
 *   - 버튼 목록: [{"name": "거상 실행", "steps": [...]}, ...]. 시퀀스 탭에서 만들고 고친다.
 *   - 휴대폰 배정: {"slots": ["거상 실행", "", "포만감", "", ""]}. 빈 문자열은 빈 칸이다.
 *     Pi 앱 '휴대폰' 탭과 휴대폰 패널의 '버튼 설정' 화면이 같은 파일을 고친다.
 *     파일이 없으면 예전처럼 버튼 목록의 앞 5개를 차례로 올린다.
 * (개발지식을 위한 설명) UI 와 휴대폰 패널(app)이 같은 읽기·검사·배정 해석을 쓰게 common 에 둔다.
 *   UI 는 app 을, app 의 패널은 UI 를 include 할 수 없어(계층 규칙) 공용 코드는 여기에만 있을 수 있다.
 */
// 시퀀스 버튼 목록과 휴대폰 버튼 배정입니다(UI·휴대폰 패널 공용).
// 두 화면이 같은 규칙으로 배정을 해석해야, Pi 에서 본 1번과 휴대폰에서 누른 1번이 같은 시퀀스가 됩니다.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace pi::common {

// kMobileSlotCount 는 휴대폰 패널에 보이는 시퀀스 버튼 칸 수입니다.
// 휴대폰 세로 화면에서 스크롤 없이 엄지로 누를 수 있는 개수로 정했다. 바꾸면 휴대폰 화면(mobile/index.html)도 따라 바뀐다.
inline constexpr int kMobileSlotCount = 5;

// SequenceButton 은 시퀀스 탭 버튼 하나입니다(sequence_buttons.json 의 {"name", "steps"}).
// 이름이 휴대폰 배정의 열쇠라서, 시퀀스 탭은 새로 저장할 때 같은 이름을 막는다.
struct SequenceButton {
    std::string name;
    nlohmann::json steps;
};

// parse_sequence_buttons 는 sequence_buttons.json 내용을 검사해 버튼 목록으로 바꿉니다(틀리면 std::invalid_argument).
// 하나라도 틀리면 전체를 거절한다. 일부만 읽은 목록을 저장하면 나머지 버튼이 파일에서 사라지기 때문이다.
std::vector<SequenceButton> parse_sequence_buttons(const nlohmann::json& data);

// MobileSlots 는 휴대폰 1~5번 칸에 올릴 버튼 이름입니다(빈 문자열 = 빈 칸).
// 순번이 아니라 이름으로 가리켜, 시퀀스 탭에서 버튼을 더해도 휴대폰 배정이 밀리지 않게 한다.
struct MobileSlots {
    std::array<std::string, kMobileSlotCount> names{};

    // from_json 은 mobile_slots.json 을 읽습니다(틀리면 std::invalid_argument).
    // 칸 수가 다르거나 문자열이 아닌 값은 거절해, 손으로 고친 파일이 조용히 다른 배정으로 읽히지 않게 한다.
    static MobileSlots from_json(const nlohmann::json& data);
    // to_json 은 저장할 JSON 입니다(from_json 으로 다시 읽으면 같은 값).
    // UI 와 휴대폰 패널이 같은 모양으로 저장하게 한다.
    nlohmann::json to_json() const;
    // first_buttons 는 버튼 목록 앞에서부터 칸을 채운 배정입니다.
    // 배정 파일이 없던 예전 동작(앞 5개)을 그대로 이어 가려는 기본값이다.
    static MobileSlots first_buttons(const std::vector<SequenceButton>& buttons);
    // validate 는 빈 칸이 아닌 이름이 모두 버튼 목록에 있는지 검사합니다(틀리면 std::invalid_argument).
    // 저장할 때만 부른다. 이미 저장된 배정은 버튼 이름이 바뀌어도 읽혀야 하므로 읽기에서는 검사하지 않는다.
    void validate(const std::vector<SequenceButton>& buttons) const;
};

// MobileSlotView 는 휴대폰 칸 하나를 해석한 결과입니다.
// index 는 버튼 목록 안의 위치이고, 이름이 목록에 없으면(지워졌거나 이름이 바뀜) nullopt 이다.
struct MobileSlotView {
    std::string name;
    std::optional<std::size_t> index;
};

// resolve_mobile_slots 는 배정(없으면 앞 5개)을 버튼 목록에서 찾아 칸마다 실행할 버튼을 정합니다.
// 같은 이름이 둘 이상이면 앞의 것을 쓴다(예전 파일에는 같은 이름이 있을 수 있다).
std::array<MobileSlotView, kMobileSlotCount> resolve_mobile_slots(const std::optional<MobileSlots>& slots,
                                                                   const std::vector<SequenceButton>& buttons);

}  // namespace pi::common
