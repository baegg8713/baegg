/*
 * [파일 개요: decide/hunter.cpp]
 * (앱으로서 설명) 필드 자동 사냥의 구현. 가장 중요한 함수는 맨 아래 Hunter::tick 이고, 한 번 호출의 흐름은:
 *   [A] 캐릭터가 바뀌었으면 상태 초기화 → [B] 지난 제출 결과 거두기 → [C] 최근 전투 상대로 유형 기준 갱신
 *   → [D] 꺼져 있으면 끝 → [E] 진행 중 입력이 무효해졌으면 취소 → [F] 필드 조건(캡처·접속·본캐·비전투) 확인
 *   → [G] 실행 중이면 대기 → [H] 20초 정체 복구 → [I] 포만감 회복 → [J] 전투모드 준비 → [K] 클릭 간격·좌표·포만감 하한 확인
 *   → [L] 후보 수집과 제외 사유 집계 → [M] 가장 가까운 후보 우클릭 제출.
 *   반환 문자열은 로그 창에 남길 문구이고, 대기 사유는 항상 reason 멤버에 남아 UI 상단에 보입니다.
 * (개발지식을 위한 설명) 한 함수 안에서 "early return" 을 연속으로 쓰는 우선순위 체인입니다. 위에서 return 한 조건이
 *   아래 조건보다 우선하므로 순서 자체가 정책입니다.
 */
// 일반 필드 자동 사냥 구현입니다(hunter.hpp 설명 참고).
#include "decide/hunter.hpp"

#include <algorithm>
#include <cmath>
#include <vector>
#include <iostream>
#include <fstream>
#include <string>


#include "common/py_json.hpp"  // (개발지식을 위한 설명) common/: 여러 계층이 공유하는 순수 함수(py_dumps, 시퀀스 검증). 계층 규칙상 decide 가 include 할 수 있다.
#include "common/sequence.hpp"
#include "decide/battle_inputs.hpp"
#include "decide/errors.hpp"
#include "decide/geometry.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;

namespace {

// report_json 은 보고서 한 건을 Python 이 받던 dict 모양(키 이름순)으로 바꿉니다.
// 우클릭 결과 로그의 json.dumps(reports) 를 Python 판과 같은 글자로 만들려고 둡니다.
json report_json(const msg::HidReport& report) {  // (앱으로서 설명) HID 보고서(키·마우스 패킷 하나)의 결과를 로그용 JSON 으로. accepted 는 로컬 D-Bus 가 받았다는 뜻.
    json out = json::object();
    out["accepted"] = report.accepted;
    out["channel"] = report.channel;
    out["cpu"] = report.cpu;
    out["end_ms"] = report.end_ms;
    out["pressed"] = report.pressed;
    out["start_ms"] = report.start_ms;
    out["step"] = report.step ? json(*report.step) : json();
    return out;
}

// error_text 는 결과 오류 문구를 Python str 처럼 씁니다(없으면 "None").
// Python 결과의 error 가 None 일 때 f-string 이 "None" 을 찍던 것을 따른다.
std::string error_text(const msg::SequenceResult& result) { return result.error.empty() ? "None" : result.error; }  // (언어/문법 설명) 한 줄 함수: 삼항 연산자로 빈 문자열이면 "None".

// percent0 은 Python f"{x:.0%}" 입니다(포만감 확률 표시).
// 포만감 추첨 로그(75%·90%·100%)를 Python 판과 같은 글자로 남기려고 둡니다.
std::string percent0(double chance) { return py_fixed(chance * 100, 0) + "%"; }

}  // namespace


json notification_sequence() {
    // stprocess.py가 replace()로 교체하는 파일을 매번 새로 연다.
    std::ifstream file("/home/pi/stprocess/결과.txt");
    if (!file.is_open()) throw DecisionError("공지 결과 파일을 열 수 없습니다: /home/pi/stprocess/결과.txt");

    std::string text;
    std::getline(file, text);
    if (!text.empty() && text.back() == '\r') text.pop_back();
    if (text.empty()) throw DecisionError("공지 결과 파일이 비어 있습니다.");

    // click 2는 왼쪽 버튼이다. keyboard_string의 us 레이아웃은 ASCII 공지문을 입력한다.
    return json::array({
        json{{"wait", 300}},
        json{{"goto", {{"x", 860}, {"y", 600}}}},
        json{{"wait", 300}},
        json{{"click", 2}},
        json{{"wait", 300}},
        json{{"keyboard_string", {{"text", text}, {"interval_ms", 80}, {"layout", "us"}}}},
        json{{"wait", 300}},
        json{{"goto", {{"x", 875}, {"y", 675}}}},
        json{{"wait", 300}},
        json{{"click", 2}},
    });
}







Hunter::Hunter(InputPort& port, Random& random, const common::InputSettings& inputs)
    : port_(port), random_(random), inputs_(inputs) {}  // (언어/문법 설명) 참조 멤버는 생성자 초기화 리스트(: port_(port), random_(random))에서만 묶을 수 있다.

std::vector<int> dead_portraits(const msg::PortraitReading& reading, const msg::PortraitReading& baseline) {
    std::vector<int> slots;
    if (!reading.visible() || !baseline.visible()) return slots;
    constexpr double kDeadBrightnessRatio = 0.70;
    for (int slot = 0; slot < msg::kPortraitSlots; ++slot)
        if (baseline.brightness[slot] > 0 &&
            reading.brightness[slot] <= baseline.brightness[slot] * kDeadBrightnessRatio) slots.push_back(slot);
    return slots;
}

void Hunter::request_portraits(double now) {
    checking_portraits = true;
    previous_low_portraits.reset();
    portraits_after = now;
    portraits.reset();
}

void Hunter::reset_portrait_setup() {
    portrait_baseline.reset();
    previous_low_portraits.reset();
    portraits.reset();
    field_coordinates_after.reset();
    initial_feed_done = false;
}

bool Hunter::idle_recovery_due(const msg::StateSnapshot& state, double now) const {
    return enabled && field_idle_since && now - *field_idle_since >= kFieldIdleSeconds &&
           observed_battle == state.battle_number && state.capturing && !state.connection_closed &&
           state.field_confirmed && state.player && !state.dead && !state.battle && !state.waiting_since &&
           !state.checking_whisper && now >= state.ended_until_mono;
}

bool Hunter::awaiting_portraits(double now) const {
    // 활성화 확인과 밝기 측정 모두 최근 요청한 프레임을 사용한다.
    return enabled && checking_portraits && !has_future() && !portraits && now >= portraits_after && !field_coordinates_after;
}

void Hunter::activate(double now) {
    reset_portrait_setup();
    request_portraits(now);
    enabled = true;
}

void Hunter::stop() {
    checking_portraits = false;
    portraits.reset();
    enabled = false;
    field_idle_since.reset();
    port_.cancel();  // (앱으로서 설명) 실행 중 시퀀스 취소 요청. 결과(cancelled)는 나중에 deliver 로 온다.
}

/*
 * (앱으로서 설명) HID 가 시퀀스를 끝내면 엔진이 결과를 여기로 전달합니다. 지금 기다리는 제출 id 와 다르면(늦게 온 옛 결과)
 *   무시합니다. 결과는 저장만 하고 처리(거두기)는 다음 tick 에서 합니다.
 * (개발지식을 위한 설명) id 짝짓기로 비동기 응답의 순서 꼬임을 막는 방법입니다. 결과 처리를 tick 한 곳에 모아
 *   상태 변경 지점을 하나로 유지합니다.
 */
bool Hunter::deliver(std::int64_t id, const msg::SequenceResult& result) {
    if (!future_id_ || *future_id_ != id || future_result_) return false;
    future_result_ = result;
    return true;
}

std::string Hunter::submit_field(common::InputKind kind, const json& sequence, FieldAction action,
                                 const std::string& text) {
    future_id_ = port_.submit(kind, sequence, false);  // (언어/문법 설명) port_.submit 은 검증 실패 시 DecisionError 를 던진다. 성공하면 제출 id 를 돌려준다. 마지막 false 는 지터 없음.
    future_result_.reset();
    future_character = field_character;
    field_action = action;
    reason = text;
    return text;
}

/*
 * (앱으로서 설명) 전투모드 준비. 거상에서 몬스터를 우클릭해 전투에 들어가려면 전투모드가 켜져 있어야 합니다.
 *   전투모드 패킷(combat==true)이 아직 없으면 A 를 3초 간격으로 눌러 보고, 확인되면 그 전투모드 세대(combat_epoch)에서
 *   F 를 한 번 보냅니다. A 를 연타하지 않는 이유는 A 가 토글(켜기/끄기)이라 패킷 확인 전에 또 누르면 꺼질 수 있어서입니다.
 */
std::optional<std::string> Hunter::prepare_field(const msg::StateSnapshot& state, const HidReadiness& status,
                                                 double monotonic) {
    if (state.combat != true) {  // (언어/문법 설명) state.combat 은 optional<bool>. != true 는 "없음 또는 false" 를 한 번에 검사한다.
        if (!status.keyboard) {
            reason = "전투모드 확인 대기 · BLE 키보드 연결 필요";
        } else {
            reason = "전투모드 확인 대기 · 본캐릭터 패킷";
            if (monotonic >= mode_next) {
                mode_next = monotonic + kModeRetrySeconds;
                return submit_field(common::InputKind::CombatMode, inputs_.steps(common::InputKind::CombatMode),
                                    FieldAction{FieldAction::Kind::Mode, 0},  // (언어/문법 설명) FieldAction{Kind, epoch}: 집합체 초기화로 종류와 epoch 를 채운다.
                                    "A 입력 · 전투모드 패킷 대기");
            }
        }
        return std::nullopt;
    }
    return std::nullopt;
}

/*
 * (앱으로서 설명) 포만감 회복 확률 추첨. 포만감 구간별 회복 확률: 2000 이하 75%, 1500 이하 90%, 1000 이하 100%.
 *   "더 높은 확률 구간에 처음 들어설 때" 한 번만 추첨합니다(같은 구간에서 매 틱 추첨하면 결국 거의 확실히 실행되므로).
 *   satiety_chance 는 이미 추첨한 구간의 확률이고, 회복되어 구간이 내려가면 기준도 따라 내립니다.
 * (개발지식을 위한 설명) 무작위성을 주입된 Random 으로 얻어 테스트가 추첨 결과를 고정할 수 있습니다.
 *   사람처럼 보이도록 확률적으로 행동하되 결정 지점은 명확하게(구간 진입 시 1회) 둔 설계입니다.
 */
std::optional<std::string> Hunter::recover_satiety(const std::optional<int>& satiety, const HidReadiness& status) {
    if (!satiety) return std::nullopt;
    const double chance = *satiety <= 1000 ? 1.0 : *satiety <= 1500 ? .90 : *satiety <= 2000 ? .75 : 0.0;
    if (chance <= satiety_chance) {
        // 같은 구간이거나 회복되어 낮아진 경우: 기준만 따라 내리고 추첨하지 않는다.
        satiety_chance = chance;
        return std::nullopt;
    }
    if (!status.keyboard || !status.absolute_mouse) {
        // 기준을 올리지 않아 연결되면 다음 틱에 다시 시도한다.
        reason = "포만감 시퀀스 대기 · BLE 키보드와 마우스 연결 필요";
        return std::nullopt;
    }
    satiety_chance = chance;
    if (chance < 1 && random_.random() >= chance) {  // (언어/문법 설명) random_.random(): 주입된 난수 원천에서 [0,1) 값. chance 이상이면 이번엔 회복하지 않음.
        reason = "포만감 " + std::to_string(*satiety) + " · " + percent0(chance) + " 회복 추첨 미선택";
        return reason;
    }
    const json sequence = satiety_sequence();
    return submit_field(common::InputKind::Satiety, sequence, FieldAction{FieldAction::Kind::Feed, 0},
                        "포만감 " + std::to_string(*satiety) + " · " + percent0(chance) + " 회복 시퀀스 실행");
}

json Hunter::satiety_sequence() const {  // (앱으로서 설명) 포만감.json 을 매번 검증해서 사용. 사용자가 편집기로 바꾼 파일이 다음 사용부터 반영된다.
    if (!satiety_file) throw DecisionError(satiety_error);
    try {
        common::validate_sequence(*satiety_file, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {  // (언어/문법 설명) 다른 예외 타입(std::invalid_argument)을 잡아 이 계층의 예외 타입(DecisionError)으로 바꿔 다시 던진다(예외 번역).
        throw DecisionError(error.what());
    }
    return *satiety_file;
}

std::optional<std::string> Hunter::excluded_type(const std::optional<MonsterType>& signature) const {
    if (!signature) return std::string("몬스터 유형 미확인");
    if (last_clicked_type && !signature->matches(*last_clicked_type))  // (앱으로서 설명) 유형 기준이 있고 그것과 다른 종류면 제외. 사냥 대상이 다른 몬스터로 번지는 것을 막는다.
        return "이전 우클릭 유형 " + last_clicked_type->text() + "과 다름";
    return std::nullopt;
}

/*
 * (앱으로서 설명) 필드 자동 사냥의 한 틱(파일 머리의 [A]~[M] 흐름). 한 번에 최대 한 건만 제출합니다.
 * (언어/문법 설명) 반환 타입 optional<string>: 로그에 남길 문구가 있으면 값, 없으면 nullopt.
 */
std::optional<std::string> Hunter::tick(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                        const HidReadiness& status, double now, double monotonic) {
    const CharacterKey character{state.capture_epoch, state.session, state.player};  // (앱으로서 설명) [A] 지금 캐릭터 키. 이전과 다르면 아래에서 모든 캐릭터별 상태를 초기화한다.
    if (!field_character || !(*field_character == character)) {
        // 다른 캐릭터·세션·캡처의 유형 기준과 타이머는 이어 쓰지 않는다.
        field_character = character;
        last_clicked_type.reset();
        last_confirmed_battle.reset();
        field_idle_since.reset();
        observed_battle.reset();
        next_click = 0;
        next_candidate_log = 0;
        prepared_epoch.reset();
        satiety_chance = mode_next = mode_setup_after = 0;  // (언어/문법 설명) 연쇄 대입으로 세 멤버를 0 으로.
        // 다른 캐릭터의 생존 기준을 재사용하지 않는다.
        reset_portrait_setup();
        if (enabled && !checking_portraits) request_portraits(monotonic);
    }
    // 전투 중이거나 새 전투가 있었으면 필드 정체 타이머를 다시 시작한다.
    if (state.battle || observed_battle != state.battle_number) {
        observed_battle = state.battle_number;
        field_idle_since.reset();
    }
    if (future_id_ && future_result_) {  // (앱으로서 설명) [B] 끝난 제출 결과 거두기 시작.
        // 끝난 제출 결과를 거둔다. 꺼낸 뒤 바로 비워 같은 결과를 두 번 처리하지 않는다.
        const msg::SequenceResult result = *future_result_;
        future_id_.reset();
        future_result_.reset();
        const bool same_character = future_character && *future_character == character;
        future_character.reset();
        const auto action = field_action;  // (언어/문법 설명) 복사해 둔 뒤 멤버를 비운다: 아래 처리 중 return 해도 같은 결과를 다시 처리하지 않는다.
        field_action.reset();
        const auto clicked_id = target_id;
        target_id.reset();
        const auto clicked_type = target_type;
        target_type.reset();
        json reports = json::array();
        for (const auto& report : result.reports) reports.push_back(report_json(report));
        const std::string click_report =
            clicked_id ? "우클릭 대상 " + hex4(*clicked_id) + " · 유형 " +
                             (clicked_type ? clicked_type->text() : std::string("None")) + " · 보고서 " +
                             common::py_dumps(reports)  // (언어/문법 설명) common::py_dumps: Python json.dumps 와 같은 글자로 JSON 을 문자열화(로그 호환).
                       : std::string();
        // 시퀀스가 실패로 끝나도 마우스 누름 보고서가 수락됐으면 게임에는 클릭이 갔을 수 있다.
        bool pressed = false;
        for (const auto& report : result.reports)
            if (report.channel == "absolute mouse" && report.pressed && report.accepted) pressed = true;
        if (clicked_type && same_character && (result.ok() || pressed)) last_clicked_type = clicked_type;  // (앱으로서 설명) 결과가 성공이거나 마우스 누름이 실제로 나갔으면 그 몬스터 유형을 새 유형 기준으로 삼는다.
        if (!result.ok() && result.status == msg::SequenceStatus::CursorUnconfirmed && clicked_id && !pressed) {
            // 커서 도착을 확인하지 못해 클릭을 보내지 않았다: 이번 한 건만 건너뛰고 1초 뒤 다시 고른다.
            next_click = std::max(next_click, monotonic + 1);
            reason = "커서 확인 대기 · 이번 우클릭 건너뜀 · " + error_text(result);
            return reason;
        }
        if (!result.ok() && result.status != msg::SequenceStatus::Cancelled) {  // (앱으로서 설명) 커서 미확인 외의 실패(busy·failed)는 입력 경로 문제일 수 있어 안전하게 자동 사냥을 끈다.
            // failed·busy 등은 입력 경로 문제일 수 있어 자동 사냥을 끈다(취소는 의도한 중단이라 유지).
            stop();
            reason = std::string("HID ") + msg::status_text(result.status) + ": " + error_text(result);
            if (!click_report.empty()) reason += " · " + click_report;
            return reason;
        }
        if (action && enabled && result.status == msg::SequenceStatus::Cancelled &&
            (action->kind == FieldAction::Kind::Prepare || action->kind == FieldAction::Kind::PortraitRecovery ||
             action->kind == FieldAction::Kind::LeaderRecovery ||
             action->kind == FieldAction::Kind::BaselineFeed)) {
            request_portraits(monotonic);
            reason = "초상화 입력 중단 · 일반 필드 재확인";
            return reason;
        }
        if (same_character && enabled && result.ok() && !state.battle) field_idle_since = monotonic;
        if (!action) {
            reason = std::string("HID ") + (result.ok() ? "completed" : msg::status_text(result.status)) + " · " +
                     click_report;
            return reason;
        }
        if (action->kind == FieldAction::Kind::Mode && same_character) {
            // A 뒤 전투모드 패킷이 올 시간을 1초 주고 나서 F 를 보낸다.
            mode_setup_after = monotonic + 1.0;
        } else if (action->kind == FieldAction::Kind::Prepare && result.ok() && same_character) {
            portraits_after = monotonic + 1.0;
            portraits.reset();
        } else if (action->kind == FieldAction::Kind::BaselineFeed && result.ok() && same_character) {
            // 모든 슬롯의 회복이 화면에 반영된 뒤 기준 밝기를 저장한다.
            initial_feed_done = true;
            portraits_after = monotonic + kPortraitSettleSeconds;
            portraits.reset();
            satiety_chance = 1;
            return "초상화 기준 측정 전 포만감 입력 완료 · " + common::py_dumps(result.step_timings);
        } else if ((action->kind == FieldAction::Kind::Recovery || action->kind == FieldAction::Kind::LeaderRecovery) &&
                   result.ok()) {
            return action->kind == FieldAction::Kind::Recovery ? "정체 복구 완료" : "본캐 사망 회복 완료";
        } else if ((action->kind == FieldAction::Kind::Feed ||
                    action->kind == FieldAction::Kind::PortraitRecovery) &&
                   result.ok()) {
            // 방금 회복했으므로 현재 구간에서 포만감 추첨을 한 번 건너뛰게 한다.
            if (action->kind != FieldAction::Kind::Feed && same_character) satiety_chance = 1;
            return "포만감 입력 완료 · " + common::py_dumps(result.step_timings);
        }
    }
    // 수동으로 시작한 전투라도 서버 신호로 상대 유형을 확인했으면 그 유형을 새 기준으로 삼는다(전투마다 한 번).
    if (state.battle_target && last_confirmed_battle != state.battle_number) {  // (앱으로서 설명) [C] 사용자가 직접 시작한 전투라도 서버가 알려 준 상대 유형을 새 기준으로 삼는다.
        last_confirmed_battle = state.battle_number;
        const auto* known = state.find(state.battle_target->id);
        const MonsterType signature{state.battle_target->type_code, state.battle_target->subtype,
                                    known ? known->name : std::string()};
        if (!last_clicked_type || !(signature == *last_clicked_type)) {
            last_clicked_type = signature;
            if (future_id_ && target_id) port_.cancel();
            reason = "최근 전투 대상 " + hex4(state.battle_target->id) + " · 자동 우클릭 기준 " + signature.text();
            return reason;
        }
    }
    if (!enabled) return std::nullopt;  // (앱으로서 설명) [D] 자동 사냥이 꺼져 있으면 여기서 끝(위의 결과 거두기·기준 갱신은 꺼져 있어도 한다).
    if (future_id_ && !(future_character && *future_character == character)) {
        port_.cancel();
        reason = "진행 입력 취소 · 캐릭터 변경";
        return std::nullopt;
    }
    if (future_id_ && target_id) {  // (앱으로서 설명) [E] 진행 중 우클릭 대상이 사라지거나 유형이 바뀌거나 다른 전투에 묶이면 취소.
        const auto* target = state.find(*target_id);  // (언어/문법 설명) state.find(id): 엔티티 포인터(없으면 nullptr)를 돌려준다.
        // "최근 0.5초 이동"은 고를 때만 보는 규칙이다. 진행 중에는 사라짐·유형 변경·전투/대기 신호만 취소한다.
        std::optional<std::string> excluded;
        if (!target || monster_type(*target) != target_type)
            excluded = "객체 제거 또는 유형 변경";
        else
            excluded = battle_exclusion_reason(state, *target, now);
        if (excluded) {
            port_.cancel();
            const std::string text = "진행 입력 취소 · " + *excluded;
            // 취소 결과가 올 때까지 매 틱 같은 로그가 쌓이지 않게 처음 한 번만 돌려준다.
            if (text != reason) {
                reason = text;
                return text;
            }
            return std::nullopt;
        }
    }
    const msg::Phase phase = state.phase;
    if (state.checking_whisper) {
        if (future_id_) port_.cancel();
        reason = "대기 · 귓속말 확인 중";
        return std::nullopt;
    }
    const bool field = state.capturing && !state.connection_closed && state.field_confirmed && state.player &&  // (앱으로서 설명) [F] 필드 조건: 캡처 중·연결 유지·필드 확인·본캐 확인·살아 있음·전투/대기 아님·전투종료 표시 끝.
                       !state.dead && !state.battle && !state.waiting_since && monotonic >= state.ended_until_mono;
    if (checking_portraits && field_coordinates_after && state.field_confirmed && !state.battle &&
        std::any_of(state.entities.begin(), state.entities.end(), [&](const auto& entity) {
            return entity.x && entity.y && entity.seen >= *field_coordinates_after;
        })) {
        field_coordinates_after.reset();
        portraits_after = monotonic + 1.0;
        portraits.reset();
    }
    if (!field) {
        if (future_id_) port_.cancel();
        reason = std::string("대기: ") + msg::phase_text(phase);
        return std::nullopt;
    }
    if (!field_idle_since) field_idle_since = monotonic;
    if (future_id_) {  // (앱으로서 설명) [G] 이미 제출한 입력이 실행 중이면 새로 내지 않는다(HID 는 한 번에 하나).
        // 우클릭은 FIELD_READY 에서만 유효하다. 준비·회복 시퀀스는 단계와 무관하게 끝까지 둔다.
        if (target_id && phase != msg::Phase::FieldReady) port_.cancel();
        reason = "HID 입력 실행 중";
        return std::nullopt;
    }
    if (checking_portraits) {
        reason = "일반 필드 초상화 확인 대기";
        if (!portraits || field_coordinates_after || monotonic < portraits_after) return std::nullopt;
        if (!portraits->visible()) {
            previous_low_portraits.reset();
            if (!status.keyboard) return std::nullopt;
            portraits.reset();
            return submit_field(common::InputKind::CombatSetup, inputs_.steps(common::InputKind::CombatSetup),
                                {FieldAction::Kind::Prepare, 0}, "초상화 미표시 · F 입력 후 1초 뒤 재확인");
        }
        if (!initial_feed_done) {
            if (!status.keyboard || !status.absolute_mouse) return std::nullopt;
            portraits.reset();
            return submit_field(common::InputKind::PortraitBaseline, satiety_sequence(),
                                {FieldAction::Kind::BaselineFeed, 0}, "초상화 활성 확인 · 최초 포만감 회복");
        }
        if (!portrait_baseline) {
            if (std::any_of(portraits->brightness.begin(), portraits->brightness.end(),
                            [](double value) { return value <= 0; })) {
                portraits.reset();
                portraits_after = monotonic + 1.0;
                return std::nullopt;
            }
            portrait_baseline = portraits;
            checking_portraits = false;
            std::string values;
            for (double value : portraits->brightness)
                values += (values.empty() ? "" : ", ") + py_fixed(value, 1);
            return "초상화 생존 기준 밝기 저장 · 1~12칸 [" + values + "]";
        }
        auto dead = dead_portraits(*portraits, *portrait_baseline);
        if (!dead.empty() && !previous_low_portraits) {
            previous_low_portraits = portraits;
            portraits.reset();
            // 다음 판정은 지금 이후에 요청한 새 프레임만 사용한다.
            portraits_after = monotonic + 0.25;
            reason = "초상화 밝기 재확인 대기";
            return std::nullopt;
        }
        if (previous_low_portraits) {
            const auto previous = dead_portraits(*previous_low_portraits, *portrait_baseline);
            std::erase_if(dead, [&](int slot) { return std::find(previous.begin(), previous.end(), slot) == previous.end(); });
        }
        checking_portraits = false;
        if (!dead.empty()) {
            if (!status.keyboard || !status.absolute_mouse) {
                checking_portraits = true;
                reason = "사망 초상화 회복 대기 · BLE 키보드와 마우스 연결 필요";
                return std::nullopt;
            }
            std::string slots;
            for (int slot : dead) {
                slots += (slots.empty() ? "" : ", ") + std::to_string(slot + 1);
                const double base = portrait_baseline->brightness[slot];
                slots += ": 기준 " + py_fixed(base, 1) + ", 현재 " + py_fixed(portraits->brightness[slot], 1) +
                         " (" + percent0(portraits->brightness[slot] / base) + ")";
            }
            if (dead.front() == 0) {
                return submit_field(common::InputKind::LeaderRevive, inputs_.steps(common::InputKind::LeaderRevive),
                                    {FieldAction::Kind::LeaderRecovery, 0},
                                    "본캐 초상화 밝기 저하(칸 " + slots + ") · 본캐 사망 회복");
            }
            return submit_field(common::InputKind::MemberRevive, satiety_sequence(), {FieldAction::Kind::PortraitRecovery, 0},
                                "일반 캐릭터 초상화 밝기 저하(칸 " + slots + ") · 포만감");
        }
    }
    if (idle_recovery_due(state, monotonic) && status.absolute_mouse && status.keyboard) {
        const auto steps = common::default_input_steps(common::InputKind::IdleRecovery);
        auto message = submit_field(common::InputKind::IdleRecovery, steps, FieldAction{FieldAction::Kind::Recovery, 0},
                                    "일반 필드 20초간 활동 없음 · 정체 복구");
        field_idle_since = monotonic;
        return message;
    }
    if (auto message = recover_satiety(state.satiety, status)) return message;  // (앱으로서 설명) [I] 포만감 회복. if 안 초기화: 문구가 있으면(제출·추첨 미선택) 그대로 반환.
    auto message = prepare_field(state, status, monotonic);  // (앱으로서 설명) [J] 전투모드 준비(A/F).
    // 준비 시퀀스를 냈거나 아직 이번 epoch 의 F 를 못 보냈거나 전투모드가 아니면 우클릭하지 않는다.
    if (message || state.combat != true) return message;
    if (phase != msg::Phase::FieldReady || !status.absolute_mouse || !status.keyboard) {
        reason = phase != msg::Phase::FieldReady ? std::string("대기: ") + msg::phase_text(phase)
                                                 : std::string("대기 · BLE 키보드와 마우스 연결 필요");
        return std::nullopt;
    }
    if (monotonic < next_click) {  // (앱으로서 설명) [K] 클릭 간격(0.9~1.1초)이 아직 안 지났으면 대기.
        reason = "다음 클릭까지 " + py_fixed(next_click - monotonic, 1) + "초";
        return std::nullopt;
    }
    const auto* own = state.own();
    const std::string player_text =
        py_str_int(state.player ? std::optional<long long>(*state.player) : std::nullopt);
    if (!own || !own->x || !own->y) {
        reason = "대기: 내 객체 ID " + player_text + "의 좌표가 없습니다.";
        return std::nullopt;
    }
    if (min_satiety && (!state.satiety || *state.satiety < min_satiety)) {  // (앱으로서 설명) 사용자가 설정한 최소 포만감보다 낮으면 사냥하지 않는다(0 이면 검사 끔).
        reason = "대기: 포만감 " + py_str_int(state.satiety ? std::optional<long long>(*state.satiety) : std::nullopt) +
                 ", 설정한 최소값 " + std::to_string(min_satiety) + " (0으로 설정하면 검사 끔)";
        return std::nullopt;
    }
    // 후보를 모으면서 제외 사유별 개수를 센다(후보가 없을 때 왜 없는지 로그로 보이기 위해).
    // (언어/문법 설명) 함수 안 지역 struct: 이 함수에서만 쓰는 타입을 가까이 정의한다.
    struct Candidate {  // (앱으로서 설명) [L] 후보 수집. 제외된 몬스터는 사유별로 세어 "왜 후보가 없는지" 로그에 보인다.
        int x, y;
        std::uint16_t id;
        msg::PointI screen;
        MonsterType type;
    };
    std::vector<Candidate> candidates;
    int monsters = 0, outside = 0, busy = 0, unmoving = 0, users = 0, unknown_types = 0;  // (언어/문법 설명) 한 줄에 int 여섯 개를 선언하고 0 으로 초기화.
    std::vector<std::pair<MonsterType, int>> other_types;   // Counter(삽입 순서 유지)
    for (const auto& entity : state.entities) {
        if (state.player && entity.id == *state.player) continue;
        if (!is_monster(entity)) {
            ++users;
            continue;
        }
        ++monsters;
        const auto signature = monster_type(entity);
        if (!signature) {
            ++unknown_types;
            continue;
        }
        if (excluded_type(signature)) {
            auto it = std::find_if(other_types.begin(), other_types.end(),  // (언어/문법 설명) std::find_if + 람다: 조건을 만족하는 첫 원소 반복자. [&] 는 바깥 변수(signature)를 참조로 캡처.
                                   [&](const auto& item) { return item.first == *signature; });
            if (it == other_types.end())
                other_types.push_back({*signature, 1});
            else
                ++it->second;  // (언어/문법 설명) ++it->second: 반복자가 가리키는 pair 의 second(개수)를 1 증가. -> 가 ++ 보다 먼저 적용된다.
            continue;
        }
        if (exclusion_reason(state, entity, now)) {
            if (battle_exclusion_reason(state, entity, now))
                ++busy;
            else
                ++unmoving;
            continue;
        }
        msg::PointI screen;
        try {
            screen = mapping.click_target(*own->x, *own->y, *entity.x, *entity.y);  // (앱으로서 설명) 게임 좌표 → 우클릭 화면 좌표(y_offset 포함). 범위 밖이면 DecisionError 로 이 몬스터만 건너뜀.
        } catch (const DecisionError& error) {
            // 보정 자체가 없으면 모든 후보가 같은 이유로 실패하므로 바로 대기 사유로 돌려준다.
            if (!mapping.x_coeff) {
                reason = std::string("대기: ") + error.what();
                return std::nullopt;
            }
            ++outside;
            continue;
        }
        candidates.push_back({*entity.x, *entity.y, entity.id, screen, *signature});
    }
    if (candidates.empty()) {
        int other_total = 0;
        for (const auto& item : other_types) other_total += item.second;
        reason = "대기: 몬스터 후보 " + std::to_string(monsters) + " · 이전 유형 " +
                 (last_clicked_type ? last_clicked_type->text() : std::string("None")) + " · 다른 유형 " +
                 std::to_string(other_total) + " · 유형 미확인 " + std::to_string(unknown_types) +
                 " · 전투/대기 제외 " + std::to_string(busy) + " · 이동 조건/좌표 미달 " + std::to_string(unmoving) +
                 " · 화면 밖 " + std::to_string(outside) + " · 유저 제외 " + std::to_string(users);
        // 로그 폭주를 막으려고 2초에 한 번만 로그 문구를 돌려준다(상위 8개 다른 유형 포함).
        if (monotonic >= next_candidate_log) {
            next_candidate_log = monotonic + 2;
            auto sorted = other_types;
            std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });  // (언어/문법 설명) std::stable_sort: 같은 값끼리 원래 순서를 유지하는 정렬. 람다 (a, b) 는 "a 가 앞이어야 하면 true"(개수 내림차순).
            std::string types;
            for (std::size_t i = 0; i < sorted.size() && i < 8; ++i) {
                if (i) types += ", ";
                types += sorted[i].first.text() + " ×" + std::to_string(sorted[i].second);
            }
            return types.empty() ? reason : reason + " · 다른 유형 목록 " + types;
        }
        return std::nullopt;
    }
    // 거리는 게임 좌표 유클리드 거리, 동점이면 객체 ID 가 작은 쪽.
    std::vector<NearestCandidate> rows;  // (앱으로서 설명) [M] 가장 가까운 후보 선택: 게임 좌표 거리, 동점이면 객체 ID 가 작은 쪽(rank).
    for (const auto& candidate : candidates)
        rows.push_back({static_cast<double>(candidate.x), static_cast<double>(candidate.y),
                        static_cast<double>(candidate.id)});
    const auto& chosen = candidates[*nearest_index({static_cast<double>(*own->x), static_cast<double>(*own->y)}, rows)];  // (언어/문법 설명) *nearest_index(...): optional 을 바로 * 로 꺼낸다(후보가 비어 있지 않음이 위에서 보장됨). const auto& 로 복사 없이 참조.
    const double distance = py_hypot(chosen.x - *own->x, chosen.y - *own->y);
    // 입력 설정의 우클릭 형태(기본: goto target → 80ms → click 1)에서 target 을 고른 몬스터 좌표로 바꾼다.
    // goto 뒤 클릭 전에 HID 가 커서 도착을 확인한다.
    const json sequence = common::resolve_target(inputs_.steps(common::InputKind::HunterClick), chosen.screen.x,
                                                 chosen.screen.y);
    // Python 과 같이 대상을 먼저 기록한 뒤 제출한다(제출이 실패해도 대상 기록은 남는다).
    target_id = chosen.id;
    target_type = chosen.type;
    future_id_ = port_.submit(common::InputKind::HunterClick, sequence, false);
    future_result_.reset();
    future_character = character;
    next_click = monotonic + random_.uniform(kClickIntervalSeconds - kClickJitterSeconds,  // (앱으로서 설명) 다음 클릭 가능 시각 = 지금 + 0.9~1.1초 균등 난수.
                                             kClickIntervalSeconds + kClickJitterSeconds);
    reason = "대상 " + hex4(chosen.id) + " · 유형 " + chosen.type.text() + " · 거리 " + py_fixed(distance, 1) +
             " · 우클릭 (" + std::to_string(chosen.screen.x) + ", " + std::to_string(chosen.screen.y) + ")";
    return reason;
}

}  // namespace pi::decide
