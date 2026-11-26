// 화면 표시용 문구 구현입니다(status_view.hpp 설명 참고).
#include "decide/status_view.hpp"

#include <algorithm>
#include <cstdio>

#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"
#include "decide/targeting.hpp"

namespace pi::decide {

const char* display_stage_text(DisplayStage stage) {
    switch (stage) {
        case DisplayStage::Connecting: return "게임 접속 시도 중";
        case DisplayStage::PatternReading: return "전투 패턴 읽기";
        case DisplayStage::Battle: return "전투";
        case DisplayStage::Waiting: return "전투 대기";
        case DisplayStage::Blocked: return "전투 불가";
        case DisplayStage::Ended: return "전투종료";
        case DisplayStage::WhisperWait: return "전투 가능 상태 대기중";
        case DisplayStage::Ready: return "전투 가능";
    }
    return "";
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
        return {DisplayStage::Connecting, detail};
    }
    if (phase == msg::Phase::Battle) {
        if (pattern && !pattern->empty()) return {DisplayStage::Battle, *pattern};
        return {DisplayStage::PatternReading, video_detail.empty() ? "미니맵 수신 대기" : video_detail};
    }
    if (phase == msg::Phase::Waiting) return {DisplayStage::Waiting, "전투 필드 진입 대기"};
    if (phase == msg::Phase::FieldBlocked)
        return {DisplayStage::Blocked, state.blocked_reason.empty() ? "전투모드 꺼짐" : state.blocked_reason};
    if (now_mono < state.ended_until_mono) return {DisplayStage::Ended, "필드 복귀"};
    if (state.checking_whisper) return {DisplayStage::WhisperWait, "귓속말 확인 중"};
    return {DisplayStage::Ready, ""};
}

std::string rejection_notice_tag(const msg::StateSnapshot& state, double now_mono) {
    if (state.capturing && !state.connection_closed && state.rejection_notice_first && state.rejection_notice_second &&
        now_mono < state.rejection_notice_until_mono)
        return "[전투 거부(" + std::to_string(*state.rejection_notice_first) + "," +
               std::to_string(*state.rejection_notice_second) + ")]";
    return "";
}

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
                try {
                    // 목록 표시는 범위 밖이어도 좌표를 보여 주려고 범위 검사를 끄고 '밖' 표시만 붙인다.
                    const auto xy = mapping.project(*own->x, *own->y, *entity.x, *entity.y, false);
                    screen = "(" + std::to_string(xy.x) + ", " + std::to_string(xy.y) + ")";
                    const auto& v = mapping.viewport;
                    if (!(v[0] <= xy.x && xy.x < v[2] && v[1] <= xy.y && xy.y < v[3])) screen += " 밖";
                } catch (const DecisionError&) {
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
            std::snprintf(buffer, sizeof buffer, "%02X", entity.type_code.value_or(0));
            category = buffer;
        }
        // 제외 사유 문자열(비어 있으면 후보).
        auto eligible = exclusion_reason(state, entity, now);
        if (!eligible) eligible = hunter.excluded_type(monster_type(entity));
        if (!eligible && own && own->x && own->y) {
            try {
                mapping.click_target(*own->x, *own->y, *entity.x, *entity.y);
            } catch (const DecisionError& error) {
                eligible = error.what();
            }
        }
        msg::EntityRow row;
        row.id = entity.id;
        row.category = category;
        row.game_position = std::to_string(*entity.x) + ", " + std::to_string(*entity.y);
        row.delta = delta;
        row.screen = screen;
        row.age = py_fixed(std::max(0.0, now - entity.seen), 1) + "초";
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
