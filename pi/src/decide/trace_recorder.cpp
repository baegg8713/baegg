/*
 * [파일 개요: decide/trace_recorder.cpp]
 * (앱으로서 설명) 전투 진단 이벤트(JSON) 만들기 구현. 필드 이름·모양은 Python 판 trace.jsonl 과 같아서
 *   기존 분석 스크립트를 그대로 쓸 수 있습니다.
 * (언어/문법 설명) nlohmann::json 사용법이 잘 드러난 파일입니다:
 *   json() = null, json::array({...}) = 배열, json::object() = 빈 객체, json{{"키", 값}, ...} = 객체 리터럴, out["키"] = 값.
 */
// 전투 진단 기록 구현입니다(trace_recorder.hpp 설명 참고).
#include "decide/trace_recorder.hpp"

#include <algorithm>

#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;  // (언어/문법 설명) using 선언: 이 파일에서 nlohmann::json 을 json 으로 짧게 부른다.

bool frame_key_matches(const msg::FrameKey& key, const BattleKey& battle) {
    return key.capture_epoch == battle.capture_epoch && key.session == battle.session.value_or(0) &&  // (앱으로서 설명) 판독 결과의 키(캡처 세대, 세션, 전투 번호)가 지금 전투와 같아야 이 전투의 프레임이다.
           key.battle_number == battle.battle_number;
}

json pattern_json(const std::optional<msg::PatternReading>& pattern) {
    if (!pattern) return json();  // (언어/문법 설명) json() 은 JSON null. Python 의 None 에 해당한다.
    json others = json::array();
    for (int other : pattern->others) others.push_back(other);
    return json::array({pattern->text, pattern->me ? json(*pattern->me) : json(), others,  // (언어/문법 설명) 삼항 연산자 양쪽을 json(...) 으로 감싸 같은 타입으로 맞춘다(int 와 null 을 섞기 위해).
                        pattern->exception ? json() : points_json(pattern->allies)});
}

json camera_points_json(const msg::CameraReading& camera) {
    json out = json::object();
    for (const auto& [direction, points] : camera.groups) out[direction == 0 ? "null" : std::to_string(direction)] = points_json(points);  // (언어/문법 설명) 구조적 바인딩 for: map 의 (키, 값) 쌍을 [direction, points] 로 풀어 순회. 방향 0 은 "방향 없음"이라 키 "null".
    return out;
}

json candidate_groups_json(const BattleCamera& plan) {
    json out = json::object();
    for (const auto& [slot, group] : plan.candidate_groups)
        out[std::to_string(slot)] = json{{"candidates", points_json(group.candidates)},  // (언어/문법 설명) json{{"k1", v1}, {"k2", v2}}: 중첩 중괄호로 JSON 객체를 리터럴처럼 만든다.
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
    if (trace_id_ && sink_.event) sink_.event(*trace_id_, event, std::move(fields));  // (언어/문법 설명) sink_.event 가 비어 있지 않을 때만 호출(빈 std::function 을 부르면 예외). std::move 로 fields 를 넘긴다.
}

void BattleTraceRecorder::record_to(std::uint64_t trace_id, const std::string& event, json fields) {
    if (sink_.event) sink_.event(trace_id, event, std::move(fields));
}

void BattleTraceRecorder::end(const std::string& stage) {
    if (!trace_id_) return;
    record("end", json{{"stage", stage}, {"dropped", dropped}});  // (앱으로서 설명) 진단 마지막 줄 'end': 종료 단계와 저장 adapter 가 큐가 차서 버린 기록 수.
    if (sink_.close) sink_.close(*trace_id_);
    trace_id_.reset();
}

/*
 * (앱으로서 설명) 전투 중 매 주기 불려 프레임 기록을 남깁니다. 흐름:
 *   (1) 전투 단계가 아니면 진단을 닫음 → (2) 새 전투(키가 다름)면 상태를 초기화하고 새 진단을 열어 'start' 기록
 *   → (3) 이 전투의 새 프레임(요청 시각이 다름)만 통과 → (4) 1초 창으로 수신률 집계('frame_rate')
 *   → (5) 시각 정보(네트워크 지연·판독 시간·UI 지연 ms)와 판독 결과를 담은 'frame' 기록.
 * (개발지식을 위한 설명) network_ms(요청→수신), analyze_ms(수신→판독 완료), ui_delay_ms(판독 완료→판단 사용)로
 *   지연을 구간별로 나눠 재면 어디가 병목인지 바로 보입니다(지연 분해, latency breakdown).
 */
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
        trace_id_ = ++next_id_;  // (언어/문법 설명) ++next_id_: 먼저 1 증가시킨 뒤 그 값을 대입(전위 증가). 진단 id 는 1부터.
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
    auto [first, first_id, count, valid] = *rate_;  // (언어/문법 설명) 구조적 바인딩으로 tuple 을 지역 변수 4개로 복사해 풀어 받는다. 고친 뒤 아래에서 다시 make_tuple 로 묶어 저장.
    count += 1;
    valid += latest->camera ? 1 : 0;
    // 1초 이상 모이면 요청률·UI 반영률·건너뛴 프레임 수를 남기고 창을 다시 시작한다.
    if (stamp - first >= 1) {
        const double interval = stamp - first;
        const std::int64_t missing = timing.frame_id - first_id + 1 - count;  // (앱으로서 설명) 건너뛴 프레임 수 = 그동안 요청된 frame_id 개수 - 실제 받은 개수.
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
    const bool after_input = post_at && stamp > post_at->first;  // (앱으로서 설명) 입력이 끝난 뒤 요청한 첫 프레임인지: 입력 결과가 화면에 반영됐는지 확인하는 근거가 된다.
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

/*
 * (앱으로서 설명) 전투 판단 하나(입력·대기·busy·감시 퇴각 등 code)를 기록합니다. 입력이 없는 판단은 (code, 프레임 시각, detail)
 *   묶음이 직전과 같으면 건너뛰어 같은 '대기' 판단이 10ms 마다 쌓이지 않게 합니다. 기록 내용은 부대 추적 상태(candidate_groups),
 *   목표·접근 점, 감시 타이머 남은 시간, 조준점 등 "왜 이렇게 판단했나"를 재구성할 재료입니다.
 */
void BattleTraceRecorder::decision(const BattleCamera& plan, const std::string& code, const msg::FrameReading* latest,
                                   const std::optional<json>& sequence, const std::string& feed_status,
                                   double now_mono, std::int64_t now_wall_ns) {
    if (!trace_id_) return;
    const std::optional<double> stamp = latest ? std::optional<double>(latest->requested_at) : std::nullopt;
    const auto current = std::make_tuple(code, stamp, plan.detail);  // (언어/문법 설명) std::make_tuple: 인자 타입을 추론해 tuple 을 만든다. optional<tuple> 과 == 로 비교한다(아래 줄).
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
    fields["idle_seconds"] = py_round(now_mono - plan.last_progress, 3);  // (앱으로서 설명) idle_seconds: 마지막 진척 이후 경과(6초 넘으면 감시 퇴각), battle_seconds_left: 16초 감시 마감까지 남은 시간.
    fields["battle_seconds_left"] = py_round(std::max(0.0, plan.battle_deadline - now_mono), 3);
    fields["center"] = optional_point(center);
    fields["delta"] = delta;
    fields["aim"] = plan.last_aim;
    fields["sequence"] = has_sequence ? *sequence : json();
    fields["input_id"] = has_sequence ? json(trace_input) : json();
    record(code, fields);
}

}  // namespace pi::decide
