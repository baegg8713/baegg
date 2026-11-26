// 전투 상태 기계 구현입니다(battle_camera.hpp 설명 참고).
#include "decide/battle_camera.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>

#include "common/screen_geometry.hpp"
#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;

namespace {

// Arrow 는 화살표 키 → (미니맵 축 0=x·1=y, 흰 사각형 중심이 움직이는 부호)입니다(Python ARROW_AXES, 같은 순서).
// 이동량 측정과 방향 선택에 같은 표를 쓴다.
struct Arrow {
    const char* name;
    int axis;
    int sign;
};
constexpr Arrow kArrows[] = {{"right", 0, 1}, {"left", 0, -1}, {"down", 1, 1}, {"up", 1, -1}};

// kSearchArrows 는 흰 사각형을 아직 못 찾았을 때 돌아가며 누를 화살표 순서입니다.
// 좌우·상하를 번갈아 눌러 가장자리에 잘린 흰 사각형이 온전히 보이게 하려는 것으로 보인다.
constexpr const char* kSearchArrows[] = {"left", "right", "up", "down", "right", "left", "down", "up"};

// kSearchView 는 대상 투영점이 들어와야 하는 프레임 영역 ((x 최소, x 최대), (y 최소, y 최대))입니다.
// 키 큰 스프라이트와 투영 오차를 감당하려고 가운데를 넓게 잡았다.
constexpr double kSearchView[2][2] = {{320, 960}, {210, 500}};

// arrow_info 는 화살표 이름의 축·부호를 찾습니다(모르는 이름은 Python KeyError 문구의 DecisionError).
// 설정·측정이 같은 표(kArrows)를 쓰게 이름으로 찾는 곳을 하나로 둔다.
const Arrow& arrow_info(const std::string& name) {
    for (const auto& arrow : kArrows)
        if (name == arrow.name) return arrow;
    throw DecisionError("'" + name + "'");
}

// axis_of 는 점의 축 값(0=x, 1=y)입니다.
// Python 이 튜플 인덱스로 축을 고르던 계산을 그대로 옮기려고 둡니다.
double axis_of(const msg::PointF& point, int axis) { return axis == 0 ? point.x : point.y; }

// movement_rate 는 화살표의 학습 속도를 돌려주고, 없으면(또는 0 이면) 같은 축 반대 화살표 값을 씁니다.
// 반대 방향도 속도가 같다고 보고 아직 눌러 보지 않은 방향도 진척을 추정하게 한다.
std::optional<double> movement_rate(const RateTable& rates, const std::string& arrow) {
    for (const auto& [key, value] : rates)
        if (key == arrow && value != 0) return value;
    const Arrow& info = arrow_info(arrow);
    for (const auto& candidate : kArrows) {
        if (candidate.axis != info.axis || candidate.sign != -info.sign) continue;
        for (const auto& [key, value] : rates)
            if (key == candidate.name) return value;
    }
    return std::nullopt;
}

// has_command 는 단계가 names 중 하나의 명령을 갖는지입니다(Python set.intersection(step)).
// 단계가 dict 가 아니어도 예외 없이 false 로 다뤄, 사용자 설정이 깨져도 판단이 멈추지 않게 한다.
bool has_command(const json& step, std::initializer_list<const char*> names) {
    if (!step.is_object()) return false;
    for (const char* name : names)
        if (step.contains(name)) return true;
    return false;
}

}  // namespace

const char* retreat_stage_name(RetreatStage stage) {
    switch (stage) {
        case RetreatStage::Open: return "open";
        case RetreatStage::Click: return "click";
        case RetreatStage::Confirm: return "confirm";
        case RetreatStage::Failed: return "failed";
        case RetreatStage::None: break;
    }
    return "";
}

json arrow_pulse(const std::string& arrow, long long hold_ms) {
    return json::array({json{{"keydown", arrow}}, json{{"wait", hold_ms}}, json{{"keyup", arrow}}});
}

std::optional<ApproachMove> plan_approach(const msg::PointF& projected, const RateTable& rates,
                                          const std::set<std::string>& blocked, long long hold_ms, bool search_closer) {
    // (막힘, -벗어남, -진척, 이름, 속도) 를 사전식으로 비교해 가장 작은 것을 고른다(Python min).
    std::optional<std::tuple<bool, double, double, std::string, std::optional<double>>> best;
    const double centers[2] = {common::kFrameCenterX, common::kFrameCenterY};
    for (const auto& arrow : kArrows) {
        const double origin = centers[arrow.axis];
        const double low = search_closer ? origin - 80 : kSearchView[arrow.axis][0];
        const double high = search_closer ? origin + 80 : kSearchView[arrow.axis][1];
        const double edge = arrow.sign > 0 ? high : low;
        const double scale = arrow.axis == 0 ? common::kViewportScaleX : common::kViewportScaleY;
        // 이 방향 가장자리를 넘은 거리를 미니맵 px 로 바꾼다(화살표 이동 속도와 같은 단위).
        const double overflow = (axis_of(projected, arrow.axis) - edge) * arrow.sign / scale;
        if (overflow <= 0) continue;
        const auto rate = movement_rate(rates, arrow.name);
        const double progress = rate && *rate != 0 ? std::min(overflow, *rate * static_cast<double>(hold_ms)) : overflow;
        auto candidate = std::make_tuple(blocked.count(arrow.name) > 0, -overflow, -progress, std::string(arrow.name), rate);
        if (!best || std::make_tuple(std::get<0>(candidate), std::get<1>(candidate), std::get<2>(candidate),
                                     std::get<3>(candidate)) <
                         std::make_tuple(std::get<0>(*best), std::get<1>(*best), std::get<2>(*best), std::get<3>(*best)))
            best = candidate;
    }
    if (!best) return std::nullopt;
    return ApproachMove{std::get<3>(*best), hold_ms, std::get<4>(*best)};
}

BattleCamera::BattleCamera(BattleKey key_, double now, const BattleInputs& settings, std::optional<double> entered_at)
    : key(key_), settings_(settings) {
    const double base = entered_at ? *entered_at : now;
    battle_deadline = base + kBattleLimitSeconds;
    last_progress = base;
}

CandidateGroup* BattleCamera::group(int slot) {
    for (auto& [key_slot, value] : candidate_groups)
        if (key_slot == slot) return &value;
    return nullptr;
}

void BattleCamera::set_pattern(int me, const std::vector<int>& slots, const std::vector<msg::PointF>& allies_in,
                               const std::optional<Observation>& observation) {
    direction = me;
    std::vector<int> remaining;
    for (int slot : {3, 6, 9, 12})
        if (std::find(slots.begin(), slots.end(), slot) != slots.end() && slot != me) remaining.push_back(slot);
    auto offset = [me](int slot) { return ((slot - me) % 12 + 12) % 12; };
    std::stable_sort(remaining.begin(), remaining.end(), [&](int a, int b) {
        return std::make_tuple(offset(a) == 6, offset(a)) < std::make_tuple(offset(b) == 6, offset(b));
    });
    groups = remaining;
    if (!observation) return;
    tracked_at = observation->stamp;
    home_center = observation->center;
    center_seen = observation->center.has_value();
    auto opening = [&](int slot) -> std::vector<msg::PointF> {
        for (const auto& [sector, points] : observation->groups)
            if (sector == slot) return points;
        return {};
    };
    allies = !allies_in.empty() ? allies_in : opening(me);
    // 내 부대 점이 없으면 조준 기준을 못 정하므로 후보군도 만들지 않는다.
    if (allies.empty()) return;
    own_center = mean_point(allies);
    for (int slot : *groups) {
        const auto points = opening(slot);
        if (!points.empty()) candidate_groups.push_back({slot, CandidateGroup{points, mean_point(points), points, points}});
    }
}

void BattleCamera::observe(const std::optional<Observation>& observation) {
    if (!observation) return;
    if (observation->stamp <= tracked_at) return;
    tracked_at = observation->stamp;
    center_seen = center_seen || observation->center.has_value();
    if (!home_center) home_center = observation->center;
    if (candidate_groups.empty()) return;
    // 내 부대도 기준에 넣어 내 점이 상대 부대로 잘못 배정되지 않게 한다.
    std::vector<std::pair<int, const std::vector<msg::PointF>*>> references;
    for (const auto& [slot, value] : candidate_groups) references.push_back({slot, &value.reference});
    const int me = direction.value_or(0);
    references.push_back({me, &allies});
    std::vector<std::pair<int, std::vector<msg::PointF>>> seen;
    for (const auto& [slot, cloud] : references) seen.push_back({slot, {}});
    auto seen_for = [&](int slot) -> std::vector<msg::PointF>& {
        for (auto& [key_slot, points] : seen)
            if (key_slot == slot) return points;
        throw DecisionError(std::to_string(slot));
    };
    for (const auto& [sector, points] : observation->groups) {
        for (const auto& point : points) {
            // 각 부대 기준 점들 중 가장 가까운 점까지의 거리로 부대를 줄 세운다(동점이면 방향 번호가 작은 쪽).
            std::vector<std::pair<double, int>> ranked;
            for (const auto& [slot, cloud] : references) {
                if (cloud->empty()) throw DecisionError("min() iterable argument is empty");
                double nearest = py_dist(point, (*cloud)[0]);
                for (std::size_t i = 1; i < cloud->size(); ++i) nearest = std::min(nearest, py_dist(point, (*cloud)[i]));
                ranked.push_back({nearest, slot});
            }
            std::sort(ranked.begin(), ranked.end());
            const auto [nearest, owner] = ranked[0];
            if (nearest > kGroupTrackRadius) continue;
            std::vector<int> nearby;
            for (const auto& [distance, slot] : ranked)
                if (distance - nearest < kGroupAssignmentMargin) nearby.push_back(slot);
            // 후보가 하나면 그 부대로, 여럿이면 점이 있는 방향 구역이 후보에 있을 때만 그 구역 부대로 준다.
            const bool sector_nearby = std::find(nearby.begin(), nearby.end(), sector) != nearby.end();
            if (nearby.size() == 1 || sector_nearby) seen_for(nearby.size() == 1 ? owner : sector).push_back(point);
        }
    }
    const auto& mine = seen_for(me);
    if (!mine.empty()) allies = mine;
    for (auto& [slot, value] : candidate_groups) {
        value.points = seen_for(slot);
        if (!value.points.empty()) {
            value.reference = value.points;
            value.guide = mean_point(value.points);
        }
    }
}

RateTable BattleCamera::movement_rates() const {
    RateTable out;
    for (const auto& [arrow, samples] : rates)
        out.push_back({arrow, py_median(std::vector<double>(samples.begin(), samples.end()))});
    return out;
}

bool BattleCamera::measure_movement(double stamp, const msg::PointF& center) {
    const PendingMovement pending = *pending_movement;
    const Arrow& info = arrow_info(pending.arrow);
    const msg::PointF delta{center.x - pending.before.x, center.y - pending.before.y};
    const double movement = axis_of(delta, info.axis) * info.sign;
    // 누른 축으로 kMinMovement 이상 움직이고 다른 축 흔들림이 max(3px, 이동량의 절반) 이하일 때만 유효한 표본이다.
    const bool usable =
        movement >= kMinMovement && std::fabs(axis_of(delta, 1 - info.axis)) <= std::max(3.0, movement * .5);
    if (!usable && stamp < after + kNoMovementTimeout) return false;
    std::optional<double> sample;
    if (usable) {
        sample = movement / static_cast<double>(pending.hold_ms);
        auto it = std::find_if(rates.begin(), rates.end(), [&](const auto& item) { return item.first == pending.arrow; });
        if (it == rates.end()) {
            rates.push_back({pending.arrow, {}});
            it = rates.end() - 1;
        }
        it->second.push_back(*sample);
        if (it->second.size() > 3) it->second.pop_front();
        // 어느 방향이든 움직였으면 이전 막힘 기록은 지형이 바뀐 것으로 보고 지운다.
        blocked_arrows.clear();
        CandidateGroup* target_group =
            groups && !groups->empty() && index < groups->size() ? group((*groups)[index]) : nullptr;
        // 대상 안내점에 kMinMovement 이상 가까워졌을 때만 진척으로 쳐서 정체 감시를 미룬다.
        if (target_group &&
            py_dist(pending.before, target_group->guide) - py_dist(center, target_group->guide) >= kMinMovement)
            last_progress = std::max(stamp, last_progress);
    } else {
        blocked_arrows.insert(pending.arrow);
    }
    json rates_json = json::object();
    for (const auto& [arrow, value] : movement_rates()) rates_json[arrow] = value;
    last_feedback = json{{"arrow", pending.arrow},
                         {"hold_ms", pending.hold_ms},
                         {"before", point_json(pending.before)},
                         {"after", point_json(center)},
                         {"delta", point_json(delta)},
                         {"before_requested_at", pending.before_stamp},
                         {"after_requested_at", stamp},
                         {"sample_px_per_ms", sample ? json(*sample) : json()},
                         {"rates_px_per_ms", rates_json},
                         {"sample_px_per_press", usable ? json(movement) : json()}};
    ++feedback_serial;
    pending_movement.reset();
    return true;
}

bool BattleCamera::retreat_input_ready(RetreatStage stage, bool mouse_ready, bool keys_ready) const {
    const json& steps = settings_.data.at("retreat").at(retreat_stage_name(stage));
    bool mouse = false, keys = false;
    for (const auto& step : steps) {
        if (!step.is_object() || step.empty()) continue;
        // 각 단계의 첫 명령 이름만 본다(Python next(iter(step))).
        const std::string command = step.begin().key();
        if (command == "goto" || command == "click" || command == "mousedown" || command == "mouseup") mouse = true;
        if (command == "keyboard" || command == "keyboard_string" || command == "keydown" || command == "keyup")
            keys = true;
    }
    return (mouse_ready || !mouse) && (keys_ready || !keys);
}

std::optional<json> BattleCamera::finish(const std::string& reason, double now, bool mouse_ready, bool keys_ready) {
    if (!retreat_input_ready(RetreatStage::Open, mouse_ready, keys_ready)) {
        detail = reason + " · 퇴각 입력 장치 연결 대기";
        return std::nullopt;
    }
    finished = true;
    retreat_at_limit = retreat_at_limit || now >= battle_deadline;
    attack_pending = false;
    pending_movement.reset();
    return send_retreat_step(RetreatStage::Open, now, reason);
}

bool BattleCamera::retry_retreat_at_limit(double now) {
    if (retreat_stage != RetreatStage::Failed || retreat_at_limit || now < battle_deadline) return false;
    finished = false;
    timeout_reason = "전투 진입 후 " + std::to_string(static_cast<int>(kBattleLimitSeconds)) + "초 경과 · 퇴각 재시도";
    retreat_request_logged = false;
    return true;
}

json BattleCamera::send_retreat_step(RetreatStage stage, double now, const std::string& detail_text) {
    retreat_attempts = retreat_stage == stage ? retreat_attempts + 1 : 1;
    retreat_stage = stage;
    retreat_sent_at = now;
    retreat_input_ok = false;
    detail = detail_text;
    return settings_.data.at("retreat").at(retreat_stage_name(stage));
}

std::optional<json> BattleCamera::next_retreat(const std::optional<RetreatView>& observation, double now,
                                               bool mouse_ready, bool keys_ready) {
    const RetreatStage stage = retreat_stage;
    if (stage == RetreatStage::Failed) return std::nullopt;
    const double since = std::max(after, retreat_sent_at);
    std::optional<msg::RetreatOverlay> status;
    // 마지막 입력 이후에 요청됐고 kFrameMaxAge 이내인 화면만 지금 상태로 믿는다.
    if (observation && observation->stamp > since && now - observation->stamp <= kFrameMaxAge) status = observation->view;
    const double elapsed = now - since;
    // 게임이 창을 그릴 시간을 주려고 단계 사이에 설정 간격(retreat_gap_ms)을 둔다.
    if (elapsed < settings_.data.at("retreat_gap_ms").get<double>() / 1000) return std::nullopt;
    using msg::RetreatOverlay;
    // 확인창이 보이면 메뉴 단계를 건너뛰어서라도 바로 확인으로 간다.
    if (stage != RetreatStage::Confirm && status == RetreatOverlay::Dialog) {
        if (retreat_input_ready(RetreatStage::Confirm, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Confirm, now, "퇴각 확인창 감지 · Enter");
        detail = "퇴각 확인창 감지 · 입력 장치 연결 대기";
        return std::nullopt;
    }
    if (stage == RetreatStage::Open && status == RetreatOverlay::Menu) {
        if (retreat_input_ready(RetreatStage::Click, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Click, now, "퇴각 메뉴 감지 · 중앙 좌클릭");
        detail = "퇴각 메뉴 감지 · 입력 장치 연결 대기";
        return std::nullopt;
    }
    // 기대한 창이 아직 안 보이면 시간 초과까지 기다린다. Enter 뒤에는 전투 종료 패킷을 2초까지 기다린다.
    if (elapsed < (stage == RetreatStage::Confirm ? 2 : kRetreatFrameTimeout)) return std::nullopt;
    // 감시 퇴각은 영상이 끊긴 상태에서 일어날 수 있어, 화면 확인 없이 직전 입력이 HID 에서 성공했을 때만 다음 단계로 간다.
    if (!status && (stage == RetreatStage::Open || stage == RetreatStage::Click) && retreat_input_ok && timeout_reason) {
        const RetreatStage next_stage = stage == RetreatStage::Open ? RetreatStage::Click : RetreatStage::Confirm;
        const std::string label = stage == RetreatStage::Open ? "중앙 좌클릭" : "Enter";
        if (retreat_input_ready(next_stage, mouse_ready, keys_ready))
            return send_retreat_step(next_stage, now, "퇴각 화면 수신 시간 초과 · " + label);
        detail = "퇴각 화면 수신 시간 초과 · " + label + " 입력 장치 연결 대기";
        return std::nullopt;
    }
    if (retreat_attempts < kRetreatAttempts) {
        // HID 전송 자체가 실패했고 화면도 없으면 같은 단계를 다시 보낸다.
        if (!retreat_input_ok && !status && retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(stage, now, "퇴각 입력 실패 · 같은 단계 재시도");
        // 아래 셋은 화면으로 '이전 단계가 아직 그대로' 임이 확인된 경우에만 같은 입력을 한 번 더 보낸다.
        if (stage == RetreatStage::Open && status == RetreatOverlay::NoOverlay &&
            retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Open, now, "퇴각 메뉴 미검출 · Esc 재시도");
        if (stage == RetreatStage::Click && status == RetreatOverlay::Menu &&
            retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Click, now, "퇴각 메뉴가 열려 있음 · 좌클릭 재시도");
        if (stage == RetreatStage::Confirm && status == RetreatOverlay::Dialog &&
            retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Confirm, now, "퇴각 확인창이 열려 있음 · Enter 재시도");
    }
    // 재시도할 근거가 없거나 횟수를 다 썼다. 원인별 문구를 남기고 멈춘다(제한 시각 재시도는 retry_retreat_at_limit).
    retreat_stage = RetreatStage::Failed;
    if (!keys_ready && status == RetreatOverlay::Dialog)
        detail = "퇴각 실패 · 확인창 감지 후 BLE 키보드 연결 대기 시간 초과";
    else if ((stage == RetreatStage::Open || stage == RetreatStage::Click) && status == RetreatOverlay::Menu && !mouse_ready)
        detail = "퇴각 실패 · 메뉴 확인 후 BLE 마우스 연결 대기 시간 초과";
    else if (!status && stage != RetreatStage::Confirm)
        detail = "퇴각 실패 · 입력 후 유효한 화면을 받지 못함";
    else if (stage == RetreatStage::Open)
        detail = "퇴각 실패 · Esc 입력 후 시스템 메뉴 미검출";
    else if (stage == RetreatStage::Click)
        detail = "퇴각 실패 · 좌클릭 후 확인창 미검출";
    else if (stage == RetreatStage::Confirm)
        detail = "퇴각 결과 미확인 · Enter 후 전투 종료 패킷 없음";
    else
        throw DecisionError("None");   // Python 은 retreat_stage=None 이면 KeyError 였다
    return std::nullopt;
}

bool BattleCamera::stalled(double now) const { return !finished && now >= last_progress + kBattleStallSeconds; }

std::optional<std::string> BattleCamera::retreat_trigger(double now) const {
    if (finished) return std::nullopt;
    if (timeout_reason && !timeout_reason->empty()) return timeout_reason;
    if (now >= battle_deadline) return "전투 진입 후 " + std::to_string(static_cast<int>(kBattleLimitSeconds)) + "초 경과";
    if (stalled(now)) return std::to_string(static_cast<int>(kBattleStallSeconds)) + "초간 진행 없음 · " + detail;
    return std::nullopt;
}

std::optional<json> BattleCamera::remaining_attack_steps(const msg::SequenceResult& result) {
    const json sequence = attack_sequence ? *attack_sequence : json::array();
    long long completed = result.steps_completed;
    for (const auto& report : result.reports)
        if (report.step == completed && report.accepted && report.pressed) {
            // 누름은 전송됐고 뗌에서 실패한 단계는 이미 게임에 효과가 났다고 보고 완료로 센다.
            completed += 1;
            break;
        }
    const std::size_t done = static_cast<std::size_t>(std::clamp<long long>(completed, 0, sequence.size()));
    for (std::size_t i = 0; i < done; ++i)
        if (has_command(sequence[i], {"keyboard", "keydown", "click", "mousedown", "keyboard_string"}))
            attack_started = true;
    if (!attack_started) return std::nullopt;
    json remaining = json::array();
    for (std::size_t i = done; i < sequence.size(); ++i) remaining.push_back(sequence[i]);
    for (const auto& step : remaining) {
        if (has_command(step, {"goto"})) break;
        if (has_command(step, {"click", "mousedown", "mouseup"})) {
            // 재시도 사이에 커서가 움직였을 수 있으므로 클릭 전에 마지막 조준 좌표로 다시 옮긴다.
            std::optional<json> position;
            for (std::size_t i = done; i-- > 0;)
                if (has_command(sequence[i], {"goto"})) {
                    position = sequence[i];
                    break;
                }
            if (!position) throw DecisionError("");   // Python StopIteration(문구 없음)
            remaining = join_steps(json::array({*position}), remaining);
            break;
        }
    }
    return remaining;
}

void BattleCamera::input_submitted(std::int64_t id) {
    input_id_ = id;
    input_result_.reset();
}

bool BattleCamera::deliver(std::int64_t id, const msg::SequenceResult& result) {
    if (!input_id_ || *input_id_ != id || input_result_) return false;
    input_result_ = result;
    return true;
}

std::optional<json> BattleCamera::next_sequence(const std::optional<Observation>& observation, double now,
                                                bool mouse_ready, bool keys_ready,
                                                const std::optional<RetreatView>& retreat_view,
                                                const std::optional<msg::BattleScene>& scene) {
    const auto trigger = retreat_trigger(now);
    if (trigger) timeout_reason = trigger;
    // 1) 앞서 제출한 입력이 있으면 끝날 때까지 기다리고, 끝났으면 결과를 반영한다.
    if (input_id_) {
        if (!input_result_) return std::nullopt;
        const msg::SequenceResult result = *input_result_;
        input_id_.reset();
        input_result_.reset();
        const double completed_at = input_finished_at ? *input_finished_at : now;
        input_finished_at.reset();
        // 입력이 끝난 뒤 요청된 프레임만 그 입력의 결과로 본다.
        after = std::max(after, completed_at);
        if (trigger) return finish(*trigger + " · Esc", now, mouse_ready, keys_ready);
        if (finished) {
            retreat_input_ok = result.ok();
            const char* name = retreat_stage == RetreatStage::Open    ? "시스템 메뉴"
                               : retreat_stage == RetreatStage::Click ? "확인창"
                                                                      : "전투 종료 패킷";
            if (retreat_stage != RetreatStage::Open && retreat_stage != RetreatStage::Click &&
                retreat_stage != RetreatStage::Confirm)
                throw DecisionError(std::string("'") + retreat_stage_name(retreat_stage) + "'");
            detail = std::string(result.ok() ? "퇴각" : "퇴각 입력 실패") + " · " + name + " 확인 대기";
            return next_retreat(retreat_view, now, mouse_ready, keys_ready);
        }
        bool fall_through = true;
        if (!result.ok()) {
            pending_movement.reset();
            detail = "BLE 입력 실패 · 새 미니맵 대기";
            const auto repeat = attack_pending ? remaining_attack_steps(result) : std::nullopt;
            if (!repeat) {
                // 공격이 아니었거나 공격 효과가 안 나갔다: 새 프레임으로 처음부터 다시 계획한다.
                attack_pending = false;
                attack_sequence.reset();
                return std::nullopt;
            }
            if (!repeat->empty()) {
                // 남은 단계 재시도는 2회까지. 그 이상이면 입력 경로가 불안정하다고 보고 퇴각한다.
                if (attack_retries >= 2) return finish("공격 후 남은 입력 실패 · 퇴각", now, mouse_ready, keys_ready);
                attack_retries += 1;
                attack_sequence = repeat;
                detail = "공격 이후 남은 입력 재시도";
                return repeat;
            }
            // 빈 목록이면 실패한 것은 마지막 뗌뿐이라 공격은 끝난 것으로 보고 아래로 내려간다.
        }
        if (fall_through) {
            if (attack_pending) {
                // 공격(+시점 복귀)이 끝났다. 다음 대상으로 넘어가며 대상별 상태를 비운다.
                index += 1;
                attack_pending = false;
                attack_sequence.reset();
                target.reset();
                approach.reset();
                last_aim = json();
                hidden_since.reset();
                blocked_arrows.clear();
                last_progress = now;
                detail = attack_returning ? "시점 복귀 입력 완료 · 새 프레임 대기" : "마지막 공격 대기 완료";
            } else {
                detail = "입력 완료 · 새 프레임 대기";
            }
        }
    }
    // 2) 퇴각 중이면 퇴각 단계만 진행한다.
    if (finished) return next_retreat(retreat_view, now, mouse_ready, keys_ready);
    if (trigger) return finish(*trigger + " · Esc", now, mouse_ready, keys_ready);
    observe(observation);
    if (attack_pending) return std::nullopt;
    // 3) 배치 확정 전 흰 사각형을 한 번도 못 찾았으면 화살표로 시야를 흔들어 찾는다(새 프레임마다 한 번).
    if ((!groups || groups->empty()) && !center_seen && observation) {
        if (after < observation->stamp && now - observation->stamp <= kFrameMaxAge && !observation->center) {
            after = observation->stamp;
            const std::string arrow = kSearchArrows[search_index % std::size(kSearchArrows)];
            search_index += 1;
            detail = "흰 사각형 탐색 · " + arrow + " (" + std::to_string(search_index) + ")";
            const long long hold_ms = settings_.data.at("targets").at(0).at("pan_ms").get<long long>();
            return arrow_pulse(arrow, hold_ms);
        }
    }
    if (!groups || groups->empty()) {
        detail = !groups ? "전투 패턴 읽기" : "미니맵에서 상대 부대 확인 대기";
        return std::nullopt;
    }
    // 4) 모든 대상을 처리했으면 퇴각한다.
    if (index == groups->size()) return finish("모든 대상 처리 완료 · Esc", now, mouse_ready, keys_ready);
    // 5) 시작 시퀀스(기본 Q·6·inward 우클릭)는 마우스가 필요하므로 연결을 기다려 한 번만 보낸다.
    if (!started) {
        if (!mouse_ready) {
            detail = "전투 시작 · BLE 마우스 연결 대기";
            return std::nullopt;
        }
        started = true;
        detail = std::to_string(*direction) + "시 · 전투 시작 시퀀스";
        return resolve_start(settings_.data.at("start"), *direction);
    }
    // 6) 지금 대상: 새롭고 신선한 프레임과 온전한 흰 사각형이 있어야 판단한다.
    const int target_direction = (*groups)[index];
    const std::string prefix = std::to_string(target_direction) + "시 · ";
    const json inputs = settings_.data.at("targets").at(index);
    if (!observation) return std::nullopt;
    const double captured_after = observation->stamp;
    if (captured_after <= after) return std::nullopt;
    if (now - captured_after > kFrameMaxAge) {
        detail = prefix + "프레임이 600ms 이상 지연됨";
        return std::nullopt;
    }
    if (!observation->center) {
        detail = prefix + "흰 테두리 전체 확인 대기";
        return std::nullopt;
    }
    const msg::PointF center = *observation->center;
    bool waiting_for_motion = false;
    if (pending_movement) {
        const double before_stamp = pending_movement->before_stamp;
        // 입력 완료가 아직 반영되지 않았거나 입력 직후 kCameraSettle 안의 프레임이면 측정하지 않는다.
        if (after <= before_stamp || captured_after <= after + kCameraSettle) {
            detail = prefix + "화살표 입력 후 시점 확인 대기";
            return std::nullopt;
        }
        waiting_for_motion = !measure_movement(captured_after, center);
    }
    if (waiting_for_motion) {
        detail = prefix + "화살표 입력 후 시점 확인 대기";
        return std::nullopt;
    }
    after = captured_after;
    CandidateGroup* target_group = group(target_direction);
    last_aim = json{{"direction", target_direction},
                    {"center", point_json(center)},
                    {"own_center", own_center ? point_json(*own_center) : json()},
                    {"health_bars", scene ? scene->bars.size() : 0}};
    if (!target_group) {
        detail = prefix + "진입 프레임에서 후보군 미검출";
        return std::nullopt;
    }
    const msg::PointF guide = target_group->guide;
    last_aim["candidate_points"] = points_json(target_group->candidates);
    last_aim["minimap_guide"] = point_json(guide);
    last_aim["live_group_points"] = points_json(target_group->points);
    if (scene && scene->center_overlay) {
        detail = prefix + "화면 중앙 가림 · 조준 대기";
        return std::nullopt;
    }
    // 내 부대와 다른 상대 부대의 점은 대상 체력바 연관에서 제외한다.
    std::vector<msg::PointF> excluded = allies;
    for (const auto& [slot, other] : candidate_groups)
        if (slot != target_direction) excluded.insert(excluded.end(), other.reference.begin(), other.reference.end());
    const auto visual = visible_enemy_group(scene, center, target_group->reference, excluded);
    if (!visual) {
        // 7) 대상 체력바가 안 보이면 미니맵 예측 위치 쪽으로 화살표를 한 번 누른다.
        if (!hidden_since) hidden_since = captured_after;
        const msg::PointF projected = project_target(center, guide);
        last_aim["projected_group_guide"] = point_json(projected);
        // 두 프레임(0.2초) 넘게 안 보이면 영역을 중앙 ±80px 로 좁혀 더 가깝게 끌어온다.
        const auto move = plan_approach(projected, movement_rates(), blocked_arrows,
                                        inputs.at("pan_ms").get<long long>(),
                                        captured_after - *hidden_since >= 2.0 / kBattleFps);
        if (!move) {
            detail = prefix + "후보군 화면 내 체력바 확인 대기";
            return std::nullopt;
        }
        return move_camera(*move, center, captured_after, target_direction);
    }
    // 8) 대상이 보인다: 내 부대 쪽으로 lead_px 당긴 지점에 마우스를 옮기고 공격 시퀀스를 보낸다.
    hidden_since.reset();
    const msg::PointF own_screen = project_target(center, *own_center);
    const json lead_json = inputs.at("lead_px");
    const double lead_px = lead_json.get<double>();
    const msg::PointI desktop_target = desktop_cursor(visual->center);
    const msg::PointI aim = attack_cursor(own_screen, visual->center, lead_px);
    json bars = json::array();
    for (const auto& bar : visual->bars) bars.push_back(json::array({bar.x, bar.y, bar.w, bar.h}));
    last_aim["target"] = point_json(visual->position);
    last_aim["matched_health_bars"] = bars;
    last_aim["screen_target"] = point_json(visual->center);
    last_aim["desktop_target"] = json::array({desktop_target.x, desktop_target.y});
    last_aim["desktop_aim"] = json::array({aim.x, aim.y});
    last_aim["lead_px"] = lead_json;
    last_aim["applied_lead_px"] =
        py_round(py_dist({static_cast<double>(desktop_target.x), static_cast<double>(desktop_target.y)},
                         {static_cast<double>(aim.x), static_cast<double>(aim.y)}),
                 1);
    last_aim["aim_segment"] = json::array({point_json(own_screen), point_json(visual->center)});
    last_aim["screen_roi_age_ms"] = py_round((now - captured_after) * 1000, 1);
    last_aim["association_error_minimap_px"] = py_round(visual->association_error, 2);
    if (now - captured_after > kAimFrameMaxAge) {
        detail = prefix + "최신 전투 화면 대기";
        return std::nullopt;
    }
    if (!mouse_ready) {
        detail = prefix + "마우스 조준을 위한 BLE 마우스 연결 대기";
        return std::nullopt;
    }
    target = visual->position;
    approach = msg::PointF{target->x - own_center->x, target->y - own_center->y};
    pending_movement.reset();
    attack_pending = true;
    last_progress = now;
    // 시점 복귀는 다음 대상이 남아 있을 때만 붙인다(마지막 대상 뒤에는 바로 퇴각).
    const json& return_steps = inputs.at("return");
    const bool has_return = !(return_steps.is_null() || (return_steps.is_array() && return_steps.empty()) ||
                              (return_steps.is_object() && return_steps.empty()));
    attack_returning = has_return && index + 1 < groups->size();
    json sequence = at_aim(inputs.at("attack"), aim);
    detail = std::to_string(index + 1) + "번째 · " + prefix + "앞 " + py_number(lead_json) + "px (" +
             std::to_string(aim.x) + "," + std::to_string(aim.y) + ") · 공격 시퀀스";
    if (attack_returning) {
        sequence = join_steps(sequence, return_steps);
        detail += " → 시점 복귀";
    }
    attack_sequence = sequence;
    attack_started = false;
    attack_retries = 0;
    return sequence;
}

json BattleCamera::move_camera(const ApproachMove& move, const msg::PointF& center, double stamp, int target_direction) {
    pending_movement = PendingMovement{move.arrow, move.hold_ms, center, stamp};
    json rates_json = json::object();
    for (const auto& [arrow, value] : movement_rates()) rates_json[arrow] = value;
    last_aim["arrow"] = move.arrow;
    last_aim["hold_ms"] = move.hold_ms;
    last_aim["rate_px_per_ms"] = move.rate ? json(*move.rate) : json();
    last_aim["rates_px_per_ms"] = rates_json;
    last_aim["steering"] = "미니맵으로 시야 확보";
    detail = std::to_string(target_direction) + "시 · 대상이 보이도록 " + move.arrow + " " + std::to_string(move.hold_ms) +
             "ms → 새 프레임 확인";
    return arrow_pulse(move.arrow, move.hold_ms);
}

}  // namespace pi::decide
