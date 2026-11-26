// 전투 진단 기록 구현입니다(trace_recorder.hpp 설명 참고).
#include "decide/trace_recorder.hpp"

#include <algorithm>

#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;

bool frame_key_matches(const msg::FrameKey& key, const BattleKey& battle) {
    return key.capture_epoch == battle.capture_epoch && key.session == battle.session.value_or(0) &&
           key.battle_number == battle.battle_number;
}

json pattern_json(const std::optional<msg::PatternReading>& pattern) {
    if (!pattern) return json();
    json others = json::array();
    for (int other : pattern->others) others.push_back(other);
    return json::array({pattern->text, pattern->me ? json(*pattern->me) : json(), others,
                        pattern->exception ? json() : points_json(pattern->allies)});
}

json camera_points_json(const msg::CameraReading& camera) {
    json out = json::object();
    for (const auto& [direction, points] : camera.groups) out[direction == 0 ? "null" : std::to_string(direction)] = points_json(points);
    return out;
}

json candidate_groups_json(const BattleCamera& plan) {
    json out = json::object();
    for (const auto& [slot, group] : plan.candidate_groups)
        out[std::to_string(slot)] = json{{"candidates", points_json(group.candidates)},
                                         {"guide", point_json(group.guide)},
                                         {"points", points_json(group.points)},
                                         {"reference", points_json(group.reference)}};
    return out;
}

namespace {

// timing_json 은 프레임 시각 기록을 Python timing dict 와 같은 키로 바꿉니다.
// 진단 기록의 frame 줄이 Python **timing 펼침과 같은 키를 갖게 해 기존 분석 스크립트가 그대로 읽게 한다.
json timing_json(const msg::FrameTiming& t) {
    return json{{"frame_id", t.frame_id},
                {"sequence", t.sequence},
                {"sender_ns", t.sender_ns},
                {"bytes", t.bytes},
                {"expected_fps", t.expected_fps},
                {"scheduled_at", t.scheduled_at},
                {"received_at", t.received_at},
                {"request_wall_ns", t.request_wall_ns},
                {"received_wall_ns", t.received_wall_ns},
                {"ready_at", t.ready_at},
                {"analyzed_wall_ns", t.analyzed_wall_ns},
                {"frame_request", t.frame_request}};
}

// optional_point 는 점이 없으면 null, 있으면 [x, y] 입니다.
// Python 이 None 을 그대로 json 에 넣던 것과 같은 모양을 만든다.
json optional_point(const std::optional<msg::PointF>& point) { return point ? point_json(*point) : json(); }

}  // namespace

void BattleTraceRecorder::record(const std::string& event, json fields) {
    if (trace_id_ && sink_.event) sink_.event(*trace_id_, event, std::move(fields));
}

void BattleTraceRecorder::record_to(std::uint64_t trace_id, const std::string& event, json fields) {
    if (sink_.event) sink_.event(trace_id, event, std::move(fields));
}

void BattleTraceRecorder::end(const std::string& stage) {
    if (!trace_id_) return;
    record("end", json{{"stage", stage}, {"dropped", dropped}});
    if (sink_.close) sink_.close(*trace_id_);
    trace_id_.reset();
}

bool BattleTraceRecorder::frame(const BattleKey& battle_key, const std::string& stage, bool battle_stage,
                                const msg::FrameReading* latest, const std::string& connection,
                                const json& input_settings, double now_mono) {
    // 전투 단계를 벗어나면 진단을 닫는다(end 기록).
    if (!battle_stage) {
        end(stage);
        return false;
    }
    bool opened = false;
    // 새 전투이면 이전 진단을 닫고 전투 번호로 새 진단을 연다.
    if (!trace_id_ || !key || !(*key == battle_key)) {
        if (trace_id_) end("새 전투");
        key = battle_key;
        trace_id_ = ++next_id_;
        if (sink_.open) sink_.open(*trace_id_, battle_key.battle_number);
        trace_frame_.reset();
        trace_decision_.reset();
        post_at.reset();
        trace_input = 0;
        rate_.reset();
        record("start", json{{"fps", kBattleFps},
                             {"connection", connection},
                             {"camera_control", "nearest_enemy_lead_aim"},
                             {"input_settings", input_settings}});
        opened = true;
    }
    // 다른 전투의 프레임이거나 이미 기록한 프레임(같은 요청 시각)은 건너뛴다.
    if (!latest || !frame_key_matches(latest->key, battle_key) || trace_frame_ == latest->requested_at) return opened;
    const double stamp = latest->requested_at;
    const auto& timing = latest->timing;
    trace_frame_ = stamp;
    if (!rate_) rate_ = std::make_tuple(stamp, timing.frame_id, 0, 0);
    auto [first, first_id, count, valid] = *rate_;
    count += 1;
    valid += latest->camera ? 1 : 0;
    // 1초 이상 모이면 요청률·UI 반영률·건너뛴 프레임 수를 남기고 창을 다시 시작한다.
    if (stamp - first >= 1) {
        const double interval = stamp - first;
        const std::int64_t missing = timing.frame_id - first_id + 1 - count;
        record("frame_rate", json{{"expected_fps", kBattleFps},
                                  {"request_hz", py_round(static_cast<double>(timing.frame_id - first_id) / interval, 2)},
                                  {"ui_fps", py_round((count - 1) / interval, 2)},
                                  {"camera_frames", valid},
                                  {"skipped", missing},
                                  {"from_frame", first_id},
                                  {"to_frame", timing.frame_id},
                                  {"sample_seconds", py_round(interval, 3)}});
        first = stamp;
        first_id = timing.frame_id;
        count = 1;
        valid = latest->camera ? 1 : 0;
    }
    rate_ = std::make_tuple(first, first_id, count, valid);
    // 입력 완료 뒤에 요청한 첫 프레임에만 그 입력 번호를 붙여 입력 결과가 화면에 반영됐는지 보게 한다.
    const bool after_input = post_at && stamp > post_at->first;
    const json preceding_input = after_input ? json(post_at->second) : json();
    if (after_input) post_at.reset();
    json fields = timing_json(timing);
    fields["stage"] = stage;
    fields["detail"] = latest->detail;
    fields["pattern"] = pattern_json(latest->pattern);
    fields["center"] = latest->camera ? optional_point(latest->camera->center) : json();
    fields["points"] = latest->camera ? camera_points_json(*latest->camera) : json();
    fields["requested_at"] = stamp;
    fields["health_bars"] = latest->scene ? json(latest->scene->bars.size()) : json();
    fields["center_overlay"] = latest->scene ? json(latest->scene->center_overlay) : json();
    fields["network_ms"] = py_round((timing.received_at - stamp) * 1000, 1);
    fields["analyze_ms"] = py_round((timing.ready_at - timing.received_at) * 1000, 1);
    fields["ui_delay_ms"] = py_round((now_mono - timing.ready_at) * 1000, 1);
    fields["after_input"] = preceding_input;
    record("frame", fields);
    return opened;
}

void BattleTraceRecorder::decision(const BattleCamera& plan, const std::string& code, const msg::FrameReading* latest,
                                   const std::optional<json>& sequence, const std::string& feed_status,
                                   double now_mono, std::int64_t now_wall_ns) {
    if (!trace_id_) return;
    const std::optional<double> stamp = latest ? std::optional<double>(latest->requested_at) : std::nullopt;
    const auto current = std::make_tuple(code, stamp, plan.detail);
    const bool has_sequence = sequence && !sequence->empty();
    if (!has_sequence && trace_decision_ == current) return;
    trace_decision_ = current;
    const std::optional<msg::PointF> center =
        latest && latest->camera ? latest->camera->center : std::optional<msg::PointF>();
    json delta;
    if (plan.target && center) delta = json::array({plan.target->x - center->x, plan.target->y - center->y});
    json fields = json::object();
    fields["detail"] = plan.detail;
    fields["frame_requested_at"] = stamp ? json(*stamp) : json();
    fields["frame_id"] = latest ? json(latest->timing.frame_id) : json();
    fields["sequence_number"] = latest ? json(latest->timing.sequence) : json();
    fields["sender_ns"] = latest ? json(latest->timing.sender_ns) : json();
    fields["decision_wall_ns"] = now_wall_ns;
    fields["frame_status"] = latest ? json(latest->detail) : json();
    fields["feed_status"] = feed_status;
    fields["watchdog_reason"] = plan.timeout_reason ? json(*plan.timeout_reason) : json();
    fields["retreat_stage"] =
        plan.retreat_stage == RetreatStage::None ? json() : json(retreat_stage_name(plan.retreat_stage));
    fields["retreat_attempt"] = plan.retreat_attempts;
    fields["frame_age_ms"] = stamp ? json(py_round((now_mono - *stamp) * 1000, 1)) : json();
    fields["group_index"] = plan.index;
    fields["target"] = optional_point(plan.target);
    fields["approach"] = optional_point(plan.approach);
    fields["candidate_groups"] = candidate_groups_json(plan);
    fields["idle_seconds"] = py_round(now_mono - plan.last_progress, 3);
    fields["battle_seconds_left"] = py_round(std::max(0.0, plan.battle_deadline - now_mono), 3);
    fields["center"] = optional_point(center);
    fields["delta"] = delta;
    fields["aim"] = plan.last_aim;
    fields["sequence"] = has_sequence ? *sequence : json();
    fields["input_id"] = has_sequence ? json(trace_input) : json();
    record(code, fields);
}

}  // namespace pi::decide
