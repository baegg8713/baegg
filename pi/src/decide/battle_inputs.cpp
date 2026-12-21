/*
 * [파일 개요] src/decide/battle_inputs.cpp
 * (앱으로서 설명) 전투 입력 설정의 기본값·조립·검증 구현. 검증 오류 문구는 UI 의 전투 입력 탭에 그대로 보인다.
 * (개발지식을 위한 설명) nlohmann::json 은 JSON 을 C++ 객체처럼 다루게 해 주는 헤더 전용 라이브러리다.
 *   Json{{"key", value}} 는 객체, Json::array({...}) 는 배열을 만든다.
 */
// 전투 입력 설정 구현입니다(battle_inputs.hpp 설명 참고).
#include "decide/battle_inputs.hpp"

#include <set>  // (언어/문법 설명) std::set: 정렬된 중복 없는 집합. count(key) 로 포함 여부를 확인한다.
#include <string>
#include <tuple>

#include "common/battle_color.hpp"
#include "common/screen_geometry.hpp"
#include "common/sequence.hpp"
#include "decide/errors.hpp"

namespace pi::decide {

// (언어/문법 설명) 이름 없는 네임스페이스(anonymous namespace): 안의 함수는 이 .cpp 파일에서만 보인다(내부 링크, C 의 static 과 같음).
namespace {

// field 는 JSON 객체의 key 값을 꺼내고, 없으면 Python KeyError 문구("'key'")의 DecisionError 를 냅니다.
// 설정 파일이 깨졌을 때 로그 문구를 Python 판과 같게 하려고 둡니다.
const Json& field(const Json& object, const char* key) {  // (언어/문법 설명) const Json& 반환: 복사 없이 원본 객체 안의 값을 참조로 돌려준다(object 가 살아 있는 동안만 유효).
    if (!object.is_object()) throw DecisionError("'" + std::string(object.type_name()) + "' object is not subscriptable");
    auto it = object.find(key);  // (언어/문법 설명) auto: 타입 추론. 여기서는 json 의 const_iterator 가 된다. find 가 못 찾으면 end() 와 같다.
    if (it == object.end()) throw DecisionError("'" + std::string(key) + "'");
    return *it;  // (언어/문법 설명) *it: 반복자가 가리키는 값을 꺼낸다(역참조).
}

// check_sequence 는 시퀀스를 1920×1080 기준으로 검증하고, 오류를 DecisionError 로 바꿉니다.
// common 의 검증 예외를 판단 계층 오류 하나로 다루려고 둡니다.
void check_sequence(const Json& sequence) {
    try {
        common::validate_sequence(sequence, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
}

// has_key 는 단계가 객체이고 key 명령을 갖는지입니다(Python 'key' in step).
// 단계가 dict 가 아닐 때도 예외 없이 false 로 다루려고 둡니다.
bool has_key(const Json& step, const char* key) { return step.is_object() && step.contains(key); }

// gap_step 은 35ms 간격(kReleaseGapMs) 대기 단계입니다.
// 앞 입력의 뗌과 다음 입력 사이 간격을 한 곳에서 만들어 at_aim·join_steps 가 같은 값을 쓰게 한다.
Json gap_step() { return Json{{"wait", common::kReleaseGapMs}}; }

}  // namespace

msg::PointI inward_point(int direction) {
    // (언어/문법 설명) switch 의 case 에서 바로 return 하므로 break 가 필요 없다. {760, 540} 은 반환 타입 PointI 로 중괄호 초기화된다.
    switch (direction) {
        case 3: return {760, 540};
        case 6: return {960, 340};
        case 9: return {1160, 540};
        case 12: return {960, 740};
        // (언어/문법 설명) std::to_string: 정수를 문자열로 바꾼다. 모르는 방향 값을 문구로 담아 예외를 던진다.
        default: throw DecisionError(std::to_string(direction));
    }
}

Json default_retreat() {
    return Json{{"open", Json::array({Json{{"keyboard", "esc"}}})},
                {"click", Json::array({Json{{"goto", {{"x", 960}, {"y", 540}}}}, gap_step(), Json{{"click", 2}}})},
                {"confirm", Json::array({Json{{"keyboard", "enter"}}})}};
}

/*
 * (앱으로서 설명) 기본 전투 입력: 시작은 q → 6 → 안쪽 좌표로 이동 → 오른쪽 클릭(시퀀스 버튼 1=오른쪽).
 *   대상마다 공격은 e 키 뒤 2초 대기, 복귀는 3 키 두 번(게임 안의 시점/선택 단축키를 쓰는 사용자 설정값).
 */
Json opening_steps(int direction) {
    const auto point = inward_point(direction);
    const char* key = direction == 3 ? "left" : direction == 6 ? "up" : direction == 9 ? "right" : "down";
    return Json::array({Json{{"keydown", key}}, Json{{"wait", 100}}, Json{{"keyup", key}},
                        gap_step(), goto_step(point)});
}

Json upgrade_battle_inputs(Json data) {
    if (!data.contains("opening")) {
        for (int side : {3, 6, 9, 12}) data["opening"][std::to_string(side)] = opening_steps(side);
    }
    if (!data.contains("hp_offset_px")) data["hp_offset_px"] = common::kDefaultHpCenterOffsetPx;
    if (!data.contains("viewport_scale_x")) data["viewport_scale_x"] = common::kDefaultViewportScaleX;
    if (!data.contains("viewport_scale_y")) data["viewport_scale_y"] = common::kDefaultViewportScaleY;
    if (!data.contains("view_margin_pct")) data["view_margin_pct"] = 15;
    if (!data.contains("ally_center_px")) data["ally_center_px"] = 0;
    // 색상 식별 모드 이전 파일은 HP바 모드로 두고, 빠진 색상 칸은 기본값으로 채운다(있는 칸은 그대로).
    if (!data.contains("battle_mode")) data["battle_mode"] = common::kBattleModeHp;
    nlohmann::json color = common::default_color_json();
    if (data.contains("color") && data["color"].is_object())
        for (const auto& [key, value] : data["color"].items()) color[key] = value;
    data["color"] = color;
    return data;
}

Json default_battle_inputs() {
    Json start = Json::array({Json{{"keyboard", "q"}}, Json{{"wait", 10}}, Json{{"keyboard", "6"}}, Json{{"wait", 10}},
                              Json{{"goto", "inward"}}, Json{{"wait", 10}}, Json{{"click", 1}}});
    Json targets = Json::array();
    for (int i = 0; i < 3; ++i) {  // (언어/문법 설명) 고전적인 for 루프. ++i 는 전위 증가(정수에서는 i++ 와 결과가 같지만 관례상 전위를 쓴다).
        targets.push_back(Json{  // (언어/문법 설명) push_back: 배열(JSON array) 끝에 요소를 추가한다.
            {"lead_px", 200},
            {"pan_ms", 50},
            {"attack", Json::array({gap_step(), Json{{"keyboard", "e"}}, Json{{"wait", 2000}}})},
            {"return", Json::array({Json{{"keyboard", "3"}}, Json{{"wait", 50}}, Json{{"keyboard", "3"}}})},
        });
    }
    return upgrade_battle_inputs(Json{{"start", start}, {"targets", targets}, {"retreat_gap_ms", 250}, {"retreat", default_retreat()}});
}

BattleView battle_view(const Json& data) {
    auto number = [&](const char* key, double fallback) {
        return data.contains(key) && data.at(key).is_number() ? data.at(key).get<double>() : fallback;
    };
    BattleView view;
    view.scale_x = number("viewport_scale_x", common::kDefaultViewportScaleX);
    view.scale_y = number("viewport_scale_y", common::kDefaultViewportScaleY);
    view.margin = number("view_margin_pct", 15) / 100;
    view.ally_center_px = number("ally_center_px", 0);
    view.hp_center_offset = common::desktop_to_frame_y(number("hp_offset_px", common::kDefaultHpCenterOffsetPx));
    return view;
}

msg::ColorDetectParams color_detect_params(const common::ColorSettings& settings) {
    msg::ColorDetectParams params;
    params.h_min = settings.h_min;
    params.h_max = settings.h_max;
    params.s_min = settings.s_min;
    params.s_max = settings.s_max;
    params.v_min = settings.v_min;
    params.v_max = settings.v_max;
    params.open_px = settings.open_px;
    params.close_px = settings.close_px;
    params.min_area = settings.min_area;
    params.group_gap_px = settings.group_gap_px;
    params.density_px = settings.density_px;
    params.phase_correlation = settings.phase_correlation;
    params.min_response = settings.min_response;
    params.motion_gap_ms = settings.motion_gap_ms;
    params.border_match = settings.border_match;
    params.border_min_score = settings.border_min_score;
    return params;
}

Json goto_step(const msg::PointI& point) { return Json{{"goto", {{"x", point.x}, {"y", point.y}}}}; }

/*
 * (앱으로서 설명) 시작 시퀀스에서 {"goto":"inward"} 자리표시자 단계를 이번 전투의 실제 좌표 단계로 바꾼 새 배열을 만든다.
 * (언어/문법 설명) 범위 기반 for(for (const auto& step : steps)): 컨테이너의 모든 요소를 복사 없이 차례로 본다.
 *   삼항 연산자 cond ? a : b 로 바꿀지 그대로 둘지 고른다. JSON 끼리 == 비교는 값 전체 비교다.
 */
Json resolve_start(const Json& steps, int direction) {
    const Json inward = Json{{"goto", "inward"}};
    Json out = Json::array();
    for (const auto& step : steps) out.push_back(step == inward ? goto_step(inward_point(direction)) : step);
    return out;
}

Json at_aim(const Json& steps, const msg::PointI& point) {
    Json out = Json::array({goto_step(point)});
    // (언어/문법 설명) && 는 단락 평가: steps 가 비어 있으면 steps[0] 을 읽지 않아 범위 밖 접근을 막는다.
    const bool starts_with_wait = !steps.empty() && has_key(steps[0], "wait");
    if (!starts_with_wait) out.push_back(gap_step());
    for (const auto& step : steps) out.push_back(step);
    return out;
}

/*
 * (앱으로서 설명) 공격 시퀀스 뒤에 복귀 시퀀스를 붙일 때 등, 두 시퀀스를 하나로 잇는다. 경계에 대기가 없으면 35ms 를 끼운다.
 * (언어/문법 설명) Json out = first; 는 깊은 복사다. first.back() 은 마지막 요소(비어 있으면 미정의 동작이라 비어 있지 않다고 가정).
 */
Json join_steps(const Json& first, const Json& second) {
    Json out = first;
    if (!first.empty() && !second.empty() && !has_key(first.back(), "wait") && !has_key(second[0], "wait")) out.push_back(gap_step());
    for (const auto& step : second) out.push_back(step);
    return out;
}

/*
 * (앱으로서 설명) UI 에서 전투 입력을 저장할 때와 파일을 불러올 때 쓰는 전체 검증.
 *   대상이 정확히 3개인지, lead_px(0~2200)·pan_ms(1~3600000) 범위, 공격 시퀀스에 실제 입력(키/클릭)이 있는지,
 *   그리고 at_aim·join_steps 로 합친 "실제로 실행될 모양"이 시퀀스 검증을 통과하는지 확인한다.
 * (개발지식을 위한 설명) "저장 전에 실행 형태로 검증" — 저장은 됐는데 전투 중 처음 실패하는 일을 막는 fail-fast 원칙.
 */
void validate_battle_inputs(const Json& data) {
    // 'inward' 를 좌표로 풀어야 goto 검증이 되므로 임의 방향(3시)으로 해석해 본다.
    check_sequence(resolve_start(field(data, "start"), 3));
    if (data.contains("opening")) {
        for (const char* side : {"3", "6", "9", "12"}) {
            const auto& steps = data.at("opening").at(side);
            if (!(steps.is_array() && steps.empty())) check_sequence(steps);
        }
    }
    if (data.contains("hp_offset_px")) {
        const auto& offset = data.at("hp_offset_px");
        if (!offset.is_number_integer() || offset < 0 || offset > 1080)
            throw DecisionError("HP바 아래 거리는 0~1080 사이 정수여야 합니다.");
    }
    // 상한: 배율 100 은 미니맵 1px 이 화면 100px 이라는 뜻으로 실측값(약 15)보다 충분히 크다.
    // 여유 45% 를 넘기면 사각형 안쪽 영역이 사라지고, 아군 보정 120px 은 미니맵 마름모 폭(약 156px)보다 작다.
    for (const auto& [key, label, low, high] : {std::tuple{"viewport_scale_x", "미니맵 가로 배율", 1.0, 100.0},
                                                std::tuple{"viewport_scale_y", "미니맵 세로 배율", 1.0, 100.0}}) {
        if (!data.contains(key)) continue;
        const auto& value = data.at(key);
        if (!value.is_number() || value.get<double>() < low || value.get<double>() > high)
            throw DecisionError(std::string(label) + "은 1~100 사이 숫자여야 합니다.");
    }
    for (const auto& [key, label, high] : {std::tuple{"view_margin_pct", "흰 사각형 여유", 45}, std::tuple{"ally_center_px", "아군 중앙 보정", 120}}) {
        if (!data.contains(key)) continue;
        const auto& value = data.at(key);
        if (!value.is_number_integer() || value.get<long long>() < 0 || value.get<long long>() > high)
            throw DecisionError(std::string(label) + "은 0~" + std::to_string(high) + " 사이 정수여야 합니다.");
    }
    try {
        common::validate_color_settings(data);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
    const Json& targets = field(data, "targets");
    if (!targets.is_array() || targets.size() != 3)
        throw DecisionError("첫 번째부터 세 번째까지 대상 설정이 필요합니다.");
    int index = 0;
    for (const auto& target : targets) {
        ++index;
        // (언어/문법 설명) 함수 안에 지역 struct 를 정의할 수 있다. 이 루프에서만 쓰는 (키, 라벨, 최소, 최대) 묶음이다.
        struct Range {
            const char* key;
            const char* label;
            long long minimum;
            long long maximum;
        };
        // (언어/문법 설명) {Range{...}, Range{...}} 는 std::initializer_list<Range> 로 만들어져 범위 for 로 돌 수 있다.
        for (const Range& range : {Range{"lead_px", "조준 거리", 0, 2200}, Range{"pan_ms", "화살표 시간", 1, 3600000}}) {
            const Json& value = field(target, range.key);
            if (!value.is_number_integer() || value.get<long long>() < range.minimum ||  // (언어/문법 설명) get<long long>(): JSON 값을 지정한 C++ 타입으로 꺼낸다. is_number_integer 로 먼저 타입을 확인한다.
                value.get<long long>() > range.maximum)
                throw DecisionError(std::to_string(index) + "번째 대상 " + range.label + "은 " +
                                    std::to_string(range.minimum) + "~" + std::to_string(range.maximum) +
                                    " 사이 정수여야 합니다.");
        }
        const Json& attack_steps = field(target, "attack");
        const Json attack = at_aim(attack_steps, {960, 540});
        // (언어/문법 설명) 함수 안의 static 지역 변수는 처음 실행될 때 한 번만 만들어지고 이후 호출에서 재사용된다(C++11 부터 스레드 안전 초기화).
        static const std::set<std::string> effects{"keyboard", "keydown", "click", "mousedown", "keyboard_string"};
        bool has_effect = false;
        if (attack_steps.is_array())
            for (const auto& step : attack_steps)
                if (step.is_object())
                    for (auto it = step.begin(); it != step.end(); ++it)  // (언어/문법 설명) JSON 객체 반복자에서 it.key() 는 키 이름, it.value() 는 값이다.
                        if (effects.count(it.key())) has_effect = true;
        if (!has_effect) throw DecisionError(std::to_string(index) + "번째 대상의 공격 입력을 추가하세요.");
        check_sequence(attack);
        check_sequence(join_steps(attack, field(target, "return")));
    }
    const Json& gap = field(data, "retreat_gap_ms");
    if (!gap.is_number_integer() || gap.get<long long>() < 0 || gap.get<long long>() > 3600000)
        throw DecisionError("퇴각 확인 간격은 0~3600000ms 사이 정수여야 합니다.");
    const Json& retreat = field(data, "retreat");
    for (const char* stage : {"open", "click", "confirm"}) check_sequence(field(retreat, stage));  // (언어/문법 설명) const char* 의 초기화 목록을 돌면서 세 퇴각 단계를 차례로 검증한다.
}

}  // namespace pi::decide
