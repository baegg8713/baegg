// 일반 필드 자동 사냥 구현입니다(hunter.hpp 설명 참고).
#include "decide/hunter.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include "common/py_json.hpp"
#include "common/sequence.hpp"
#include "decide/errors.hpp"
#include "decide/geometry.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;

namespace {

// report_json 은 보고서 한 건을 Python 이 받던 dict 모양(키 이름순)으로 바꿉니다.
// 우클릭 결과 로그의 json.dumps(reports) 를 Python 판과 같은 글자로 만들려고 둡니다.
json report_json(const msg::HidReport& report) {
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
std::string error_text(const msg::SequenceResult& result) { return result.error.empty() ? "None" : result.error; }

// percent0 은 Python f"{x:.0%}" 입니다(포만감 확률 표시).
// 포만감 추첨 로그(50%·80%·100%)를 Python 판과 같은 글자로 남기려고 둡니다.
std::string percent0(double chance) { return py_fixed(chance * 100, 0) + "%"; }

}  // namespace

json combat_setup_sequence() { return json::array({json{{"keyboard", "f"}}}); }

json field_recovery_prefix() {
    return json::array({json{{"keyboard", "esc"}}, json{{"wait", 2000}}, json{{"keyboard", "esc"}}, json{{"wait", 250}}});
}

Hunter::Hunter(InputPort& port, Random& random) : port_(port), random_(random) {}

void Hunter::stop() {
    enabled = false;
    field_idle_since.reset();
    port_.cancel();
}

bool Hunter::deliver(std::int64_t id, const msg::SequenceResult& result) {
    if (!future_id_ || *future_id_ != id || future_result_) return false;
    future_result_ = result;
    return true;
}

std::string Hunter::submit_field(const json& sequence, FieldAction action, const std::string& text) {
    future_id_ = port_.submit(msg::InputOwner::Hunter, sequence, false);
    future_result_.reset();
    future_character = field_character;
    field_action = action;
    reason = text;
    return text;
}

std::optional<std::string> Hunter::prepare_field(const msg::StateSnapshot& state, const HidReadiness& status,
                                                 double monotonic) {
    if (state.combat != true) {
        if (!status.keyboard) {
            reason = "전투모드 확인 대기 · BLE 키보드 연결 필요";
        } else {
            reason = "전투모드 확인 대기 · 본캐릭터 패킷";
            if (monotonic >= mode_next) {
                mode_next = monotonic + kModeRetrySeconds;
                return submit_field(json::array({json{{"keyboard", "a"}}}), FieldAction{FieldAction::Kind::Mode, 0},
                                    "A 입력 · 전투모드 패킷 대기");
            }
        }
        return std::nullopt;
    }
    // 전투모드가 다시 켜질 때마다 combat_epoch 가 오르므로 새 epoch 에서 F 를 한 번 더 보낸다.
    if (prepared_epoch != state.combat_epoch) {
        if (!status.keyboard)
            reason = "전투모드 준비 대기 · BLE 키보드 연결 필요";
        else if (monotonic >= mode_setup_after)
            return submit_field(combat_setup_sequence(), FieldAction{FieldAction::Kind::Prepare, state.combat_epoch},
                                "본캐릭터 전투모드 확인 · F");
    }
    return std::nullopt;
}

std::optional<std::string> Hunter::recover_satiety(const std::optional<int>& satiety, const HidReadiness& status) {
    if (!satiety) return std::nullopt;
    const double chance = *satiety < 500 ? 1.0 : *satiety < 1000 ? .8 : *satiety <= 2000 ? .5 : 0.0;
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
    if (chance < 1 && random_.random() >= chance) {
        reason = "포만감 " + std::to_string(*satiety) + " · " + percent0(chance) + " 회복 추첨 미선택";
        return reason;
    }
    const json sequence = satiety_sequence();
    return submit_field(sequence, FieldAction{FieldAction::Kind::Feed, 0},
                        "포만감 " + std::to_string(*satiety) + " · " + percent0(chance) + " 회복 시퀀스 실행");
}

json Hunter::satiety_sequence() const {
    if (!satiety_file) throw DecisionError(satiety_error);
    try {
        common::validate_sequence(*satiety_file, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
    return *satiety_file;
}

std::optional<std::string> Hunter::excluded_type(const std::optional<MonsterType>& signature) const {
    if (!signature) return std::string("몬스터 유형 미확인");
    if (last_clicked_type && !(*signature == *last_clicked_type))
        return "이전 우클릭 유형 " + last_clicked_type->text() + "과 다름";
    return std::nullopt;
}

std::optional<std::string> Hunter::tick(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                        const HidReadiness& status, double now, double monotonic) {
    const CharacterKey character{state.capture_epoch, state.session, state.player};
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
        satiety_chance = mode_next = mode_setup_after = 0;
    }
    // 전투 중이거나 새 전투가 있었으면 필드 정체 타이머를 다시 시작한다.
    if (state.battle || observed_battle != state.battle_number) {
        observed_battle = state.battle_number;
        field_idle_since.reset();
    }
    if (future_id_ && future_result_) {
        // 끝난 제출 결과를 거둔다. 꺼낸 뒤 바로 비워 같은 결과를 두 번 처리하지 않는다.
        const msg::SequenceResult result = *future_result_;
        future_id_.reset();
        future_result_.reset();
        const bool same_character = future_character && *future_character == character;
        future_character.reset();
        const auto action = field_action;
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
                             common::py_dumps(reports)
                       : std::string();
        // 시퀀스가 실패로 끝나도 마우스 누름 보고서가 수락됐으면 게임에는 클릭이 갔을 수 있다.
        bool pressed = false;
        for (const auto& report : result.reports)
            if (report.channel == "absolute mouse" && report.pressed && report.accepted) pressed = true;
        if (clicked_type && same_character && (result.ok() || pressed)) last_clicked_type = clicked_type;
        if (!result.ok() && result.status == msg::SequenceStatus::CursorUnconfirmed && clicked_id && !pressed) {
            // 커서 도착을 확인하지 못해 클릭을 보내지 않았다: 이번 한 건만 건너뛰고 1초 뒤 다시 고른다.
            next_click = std::max(next_click, monotonic + 1);
            reason = "커서 확인 대기 · 이번 우클릭 건너뜀 · " + error_text(result);
            return reason;
        }
        if (!result.ok() && result.status != msg::SequenceStatus::Cancelled) {
            // failed·busy 등은 입력 경로 문제일 수 있어 자동 사냥을 끈다(취소는 의도한 중단이라 유지).
            stop();
            reason = std::string("HID ") + msg::status_text(result.status) + ": " + error_text(result);
            if (!click_report.empty()) reason += " · " + click_report;
            return reason;
        }
        if (!action) {
            reason = std::string("HID ") + (result.ok() ? "completed" : msg::status_text(result.status)) + " · " +
                     click_report;
            return reason;
        }
        if (action->kind == FieldAction::Kind::Mode && same_character) {
            // A 뒤 전투모드 패킷이 올 시간을 1초 주고 나서 F 를 보낸다.
            mode_setup_after = monotonic + 1.0;
        } else if (action->kind == FieldAction::Kind::Prepare && result.ok() && same_character) {
            prepared_epoch = action->epoch;
        } else if ((action->kind == FieldAction::Kind::Feed || action->kind == FieldAction::Kind::Recovery) &&
                   result.ok()) {
            // 방금 회복했으므로 현재 구간에서 포만감 추첨을 한 번 건너뛰게 한다.
            if (action->kind == FieldAction::Kind::Recovery && same_character) satiety_chance = 1;
            return "포만감 입력 완료 · " + common::py_dumps(result.step_timings);
        }
    }
    // 수동으로 시작한 전투라도 서버 신호로 상대 유형을 확인했으면 그 유형을 새 기준으로 삼는다(전투마다 한 번).
    if (state.battle_target && last_confirmed_battle != state.battle_number) {
        last_confirmed_battle = state.battle_number;
        const MonsterType signature{state.battle_target->type_code, state.battle_target->subtype};
        if (!last_clicked_type || !(signature == *last_clicked_type)) {
            last_clicked_type = signature;
            if (future_id_ && target_id) port_.cancel();
            reason = "최근 전투 대상 " + hex4(state.battle_target->id) + " · 자동 우클릭 기준 " + signature.text();
            return reason;
        }
    }
    if (!enabled) return std::nullopt;
    if (future_id_ && !(future_character && *future_character == character)) {
        port_.cancel();
        reason = "진행 입력 취소 · 캐릭터 변경";
        return std::nullopt;
    }
    if (future_id_ && target_id) {
        const auto* target = state.find(*target_id);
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
    const bool field = state.capturing && !state.connection_closed && state.field_confirmed && state.player &&
                       !state.dead && !state.battle && !state.waiting_since && monotonic >= state.ended_until_mono;
    if (!field) {
        if (future_id_) port_.cancel();
        reason = std::string("대기: ") + msg::phase_text(phase);
        return std::nullopt;
    }
    if (!field_idle_since) field_idle_since = monotonic;
    if (future_id_) {
        // 우클릭은 FIELD_READY 에서만 유효하다. 준비·회복 시퀀스는 단계와 무관하게 끝까지 둔다.
        if (target_id && phase != msg::Phase::FieldReady) port_.cancel();
        reason = "HID 입력 실행 중";
        return std::nullopt;
    }
    if (monotonic - *field_idle_since >= kFieldIdleSeconds && status.absolute_mouse && status.keyboard) {
        field_idle_since = monotonic;
        json sequence = field_recovery_prefix();
        for (const auto& step : satiety_sequence()) sequence.push_back(step);
        return submit_field(sequence, FieldAction{FieldAction::Kind::Recovery, 0},
                            "일반 필드 5분간 전투 없음 · Esc → 2초 → Esc → 포만감 회복");
    }
    if (auto message = recover_satiety(state.satiety, status)) return message;
    auto message = prepare_field(state, status, monotonic);
    // 준비 시퀀스를 냈거나 아직 이번 epoch 의 F 를 못 보냈거나 전투모드가 아니면 우클릭하지 않는다.
    if (message || prepared_epoch != state.combat_epoch || state.combat != true) return message;
    if (phase != msg::Phase::FieldReady || !status.absolute_mouse || !status.keyboard) {
        reason = phase != msg::Phase::FieldReady ? std::string("대기: ") + msg::phase_text(phase)
                                                 : std::string("대기 · BLE 키보드와 마우스 연결 필요");
        return std::nullopt;
    }
    if (monotonic < next_click) {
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
    if (min_satiety && (!state.satiety || *state.satiety < min_satiety)) {
        reason = "대기: 포만감 " + py_str_int(state.satiety ? std::optional<long long>(*state.satiety) : std::nullopt) +
                 ", 설정한 최소값 " + std::to_string(min_satiety) + " (0으로 설정하면 검사 끔)";
        return std::nullopt;
    }
    // 후보를 모으면서 제외 사유별 개수를 센다(후보가 없을 때 왜 없는지 로그로 보이기 위해).
    struct Candidate {
        int x, y;
        std::uint16_t id;
        msg::PointI screen;
        MonsterType type;
    };
    std::vector<Candidate> candidates;
    int monsters = 0, outside = 0, busy = 0, unmoving = 0, users = 0, unknown_types = 0;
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
            auto it = std::find_if(other_types.begin(), other_types.end(),
                                   [&](const auto& item) { return item.first == *signature; });
            if (it == other_types.end())
                other_types.push_back({*signature, 1});
            else
                ++it->second;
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
            screen = mapping.click_target(*own->x, *own->y, *entity.x, *entity.y);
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
            std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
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
    std::vector<NearestCandidate> rows;
    for (const auto& candidate : candidates)
        rows.push_back({static_cast<double>(candidate.x), static_cast<double>(candidate.y),
                        static_cast<double>(candidate.id)});
    const auto& chosen = candidates[*nearest_index({static_cast<double>(*own->x), static_cast<double>(*own->y)}, rows)];
    const double distance = py_hypot(chosen.x - *own->x, chosen.y - *own->y);
    // 커서 이동 → 80ms 대기 → 우클릭(click 1 = 오른쪽). goto 뒤 클릭 전에 HID 가 커서 도착을 확인한다.
    const json sequence = json::array({json{{"goto", {{"x", chosen.screen.x}, {"y", chosen.screen.y}}}},
                                       json{{"wait", 80}}, json{{"click", 1}}});
    // Python 과 같이 대상을 먼저 기록한 뒤 제출한다(제출이 실패해도 대상 기록은 남는다).
    target_id = chosen.id;
    target_type = chosen.type;
    future_id_ = port_.submit(msg::InputOwner::Hunter, sequence, false);
    future_result_.reset();
    future_character = character;
    next_click = monotonic + random_.uniform(kClickIntervalSeconds - kClickJitterSeconds,
                                             kClickIntervalSeconds + kClickJitterSeconds);
    reason = "대상 " + hex4(chosen.id) + " · 유형 " + chosen.type.text() + " · 거리 " + py_fixed(distance, 1) +
             " · 우클릭 (" + std::to_string(chosen.screen.x) + ", " + std::to_string(chosen.screen.y) + ")";
    return reason;
}

}  // namespace pi::decide
