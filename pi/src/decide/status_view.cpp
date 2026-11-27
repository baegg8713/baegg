/*
 * [파일 개요: decide/status_view.cpp]
 * (앱으로서 설명) 상단 상태 줄·표시 단계·객체 목록 문구의 구현입니다. 문구는 옛 Python 판과 글자까지 같게 유지합니다
 *   (테스트가 한국어 리터럴로 비교하므로, 문구를 바꾸면 테스트도 고쳐야 합니다).
 */
// 화면 표시용 문구 구현입니다(status_view.hpp 설명 참고).
#include "decide/status_view.hpp"

#include <algorithm>
#include <cstdio>  // (언어/문법 설명) <cstdio>: snprintf 로 16진수 서식("%02X")을 만들려고 include.

#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"
#include "decide/targeting.hpp"

namespace pi::decide {

const char* display_stage_text(DisplayStage stage) {
    switch (stage) {  // (언어/문법 설명) switch 문: enum 값마다 case 로 분기. 모든 case 에서 return 하므로 break 가 필요 없다.
        case DisplayStage::Connecting: return "게임 접속 시도 중";
        case DisplayStage::PatternReading: return "전투 패턴 읽기";
        case DisplayStage::Battle: return "전투";
        case DisplayStage::Waiting: return "전투 대기";
        case DisplayStage::Blocked: return "전투 불가";
        case DisplayStage::Ended: return "전투종료";
        case DisplayStage::WhisperWait: return "전투 가능 상태 대기중";
        case DisplayStage::Ready: return "전투 가능";
    }
    return "";  // (언어/문법 설명) switch 가 모든 enum 값을 다뤄도 함수 끝 return 이 없으면 "값 없이 끝날 수 있음" 경고가 나서 둔다.
}

Display display(const msg::StateSnapshot& state, const std::optional<std::string>& pattern, double now_mono,
                const std::string& video_detail) {
    const msg::Phase phase = state.phase;
    if (phase == msg::Phase::Unknown || phase == msg::Phase::Offline) {
        std::string detail = state.login_step;
        if (video_detail == "거상 창 없음")
            detail = video_detail;
        else if (!state.capturing || state.connection_closed)
            detail = msg::phase_text(phase);
        return {DisplayStage::Connecting, detail};  // (언어/문법 설명) return {값1, 값2}: 반환 타입 Display 를 중괄호로 바로 만든다(집합체 초기화).
    }
    if (phase == msg::Phase::Battle) {
        if (pattern && !pattern->empty()) return {DisplayStage::Battle, *pattern};  // (언어/문법 설명) pattern->empty(): optional<string> 안 문자열의 멤버 함수를 -> 로 호출.
        return {DisplayStage::PatternReading, video_detail.empty() ? "미니맵 수신 대기" : video_detail};
    }
    if (phase == msg::Phase::Waiting) return {DisplayStage::Waiting, "전투 필드 진입 대기"};
    if (phase == msg::Phase::FieldBlocked)
        return {DisplayStage::Blocked, state.blocked_reason.empty() ? "전투모드 꺼짐" : state.blocked_reason};
    if (now_mono < state.ended_until_mono) return {DisplayStage::Ended, "필드 복귀"};  // (앱으로서 설명) 전투종료 직후 잠깐(ended_until_mono 까지, steady 시계) "전투종료 · 필드 복귀"를 보여 준다.
    if (state.checking_whisper) return {DisplayStage::WhisperWait, "귓속말 확인 중"};
    return {DisplayStage::Ready, ""};
}

std::string rejection_notice_tag(const msg::StateSnapshot& state, double now_mono) {
    if (state.capturing && !state.connection_closed && state.rejection_notice_first && state.rejection_notice_second &&
        now_mono < state.rejection_notice_until_mono)  // (앱으로서 설명) 0x30DE(전투 거부 알림) 값은 받은 뒤 5초 동안만 상단에 표시한다.
        return "[전투 거부(" + std::to_string(*state.rejection_notice_first) + "," +
               std::to_string(*state.rejection_notice_second) + ")]";
    return "";
}

/*
 * (앱으로서 설명) 객체 목록 행 만들기. 엔티티마다: 내 기준 차이 → 화면 좌표(보정 계수로 투영, 범위 밖이면 "밖")
 *   → 분류(내 캐릭터/유형 미분류 몬스터/유형 코드 16진수) → 판정(제외 사유 또는 "클릭 후보").
 * (언어/문법 설명) try/catch: 투영 중 DecisionError 예외가 나면 catch 블록으로 와서 "화면 밖 / 미보정"으로 표시합니다.
 *   예외를 잡아 화면 문구로 바꿀 뿐 판단 흐름을 멈추지 않습니다.
 */
std::vector<msg::EntityRow> entity_rows(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                        const Hunter& hunter, double now) {
    std::vector<msg::EntityRow> rows;
    const auto* own = state.own();
    for (const auto& entity : state.entities) {
        if (!entity.x || !entity.y) continue;
        std::string delta;
        std::string screen = "보정 필요";
        if (own && own->x) {
            // Python 은 own.y 를 확인하지 않는다(내 y 가 없으면 TypeError). 여기서는 같은 표시를 위해 y 가 있을 때만 계산한다.
            if (own->y) {
                delta = std::to_string(*entity.x - *own->x) + ", " + std::to_string(*entity.y - *own->y);
                try {  // (언어/문법 설명) try 블록: 안에서 던진 예외를 아래 catch 가 받는다.
                    // 목록 표시는 범위 밖이어도 좌표를 보여 주려고 범위 검사를 끄고 '밖' 표시만 붙인다.
                    const auto xy = mapping.project(*own->x, *own->y, *entity.x, *entity.y, false);
                    screen = "(" + std::to_string(xy.x) + ", " + std::to_string(xy.y) + ")";
                    const auto& v = mapping.viewport;
                    if (!(v[0] <= xy.x && xy.x < v[2] && v[1] <= xy.y && xy.y < v[3])) screen += " 밖";
                } catch (const DecisionError&) {  // (언어/문법 설명) catch (const DecisionError&): 그 타입(또는 파생 타입) 예외만 잡는다. 변수 이름 없이 타입만 써도 된다.
                    screen = "화면 밖 / 미보정";
                }
            }
        }
        std::string category;
        if (state.player && entity.id == *state.player)
            category = "내 캐릭터";
        else if (is_monster(entity) && !is_typed_monster(entity))
            category = "몬스터 · 유형 미분류";
        else {
            char buffer[16];
            std::snprintf(buffer, sizeof buffer, "%02X", entity.type_code.value_or(0));  // (언어/문법 설명) value_or(0): optional 이 비어 있으면 0 을 쓴다.
            category = buffer;
        }
        // 제외 사유 문자열(비어 있으면 후보).
        auto eligible = exclusion_reason(state, entity, now);
        if (!eligible) eligible = hunter.excluded_type(monster_type(entity));  // (앱으로서 설명) 유형 기준(처음 누른 몬스터와 다른 종류)에 걸리면 그것도 제외 사유로 표시.
        if (!eligible && own && own->x && own->y) {
            try {
                mapping.click_target(*own->x, *own->y, *entity.x, *entity.y);  // (앱으로서 설명) 마지막 검사: 실제 우클릭 좌표가 몬스터 클릭 범위 안인지. 반환값은 버리고 예외 여부만 본다.
            } catch (const DecisionError& error) {
                eligible = error.what();  // (언어/문법 설명) error.what(): 예외 객체의 메시지(const char*). optional<string> 에 대입하면 값이 생긴다.
            }
        }
        msg::EntityRow row;
        row.id = entity.id;
        row.category = category;
        row.game_position = std::to_string(*entity.x) + ", " + std::to_string(*entity.y);
        row.delta = delta;
        row.screen = screen;
        row.age = py_fixed(std::max(0.0, now - entity.seen), 1) + "초";  // (앱으로서 설명) 마지막 수신 후 경과 시간을 소수 1자리 "초"로 표시.
        row.judgement = eligible ? *eligible : "클릭 후보";
        rows.push_back(row);
    }
    return rows;
}

std::string status_header(const msg::StateSnapshot& state, const Display& shown, const std::string& rejection_tag) {
    std::string header = "[" + shown.text() + "]";
    if (!rejection_tag.empty()) header += " " + rejection_tag;
    if (!shown.reason.empty()) header += " " + shown.reason;
    const auto* own = state.own();
    std::string position = "None";
    if (own)
        position = "(" + (own->x ? std::to_string(*own->x) : std::string("None")) + ", " +
                   (own->y ? std::to_string(*own->y) : std::string("None")) + ")";
    return header + " | 캐릭터 " + py_str_int(state.player ? std::optional<long long>(*state.player) : std::nullopt) +
           " | 위치 " + position + " | 포만감 " +
           py_str_int(state.satiety ? std::optional<long long>(*state.satiety) : std::nullopt) + " | 맵 " +
           state.map_name;
}

}  // namespace pi::decide
