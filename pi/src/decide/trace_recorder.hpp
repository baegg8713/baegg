/*
 * [파일 개요: decide/trace_recorder.hpp]
 * (앱으로서 설명) 전투 한 번마다 logs/battle_diagnostics/<전투>/trace.jsonl 에 "무엇을 보고 무엇을 판단했는지"를 남기는
 *   진단 기록기입니다. 자동 전투가 엉뚱한 부대를 치거나 퇴각을 못 했을 때, 이 기록(프레임 도착 시각·판독 결과·
 *   판단 코드·보낸 입력)을 보고 원인을 찾습니다. 실제 파일 쓰기는 저장 adapter(TraceWriter)가 하고,
 *   이 클래스는 기록할 내용(JSON)만 만들어 TraceSink 로 넘깁니다.
 * (개발지식을 위한 설명) (1) 관측성(observability): 실시간 자동화는 재현이 어려워 "판단의 근거"를 구조화 로그(JSON Lines)로
 *   남기는 것이 디버깅의 핵심입니다. (2) 중복 억제: 같은 판단이 10ms 마다 반복되면 로그가 넘치므로 바뀔 때만 기록합니다.
 *   (3) 콜백 주입: 버스 대신 함수 묶음(TraceSink)을 받아, 테스트는 함수로 결과를 바로 받고 운영에서는 엔진이
 *   버스 메시지(TraceOpen/TraceEvent/TraceClose)로 이어 줍니다.
 * (언어/문법 설명) std::function(호출 가능한 무엇이든 담는 타입), std::tuple(여러 타입 묶음), std::optional 을 씁니다.
 */
// 전투 진단 기록(trace.jsonl) 메시지를 만드는 부품입니다(버스를 모르고 TraceSink 로만 내보낸다).
// 원본: legacy/pi_app/decision.py 의 trace_battle_frame·trace_battle_decision 과 trace_* 상태.
// 이벤트 이름·필드 이름은 Python 판과 같다. 파일 쓰기(시각·monotonic 필드 추가 포함)는 저장 adapter 가 한다.
#pragma once

#include <cstdint>
#include <functional>  // (언어/문법 설명) <functional>: std::function. 함수 포인터·람다·함수 객체를 같은 타입으로 담는다.
#include <optional>
#include <string>
#include <tuple>  // (언어/문법 설명) <tuple>: std::tuple / std::make_tuple. pair 의 N개 버전.
#include <utility>

#include <nlohmann/json.hpp>

#include "decide/battle_camera.hpp"
#include "messages/frame.hpp"

namespace pi::decide {

/*
 * (앱으로서 설명) 진단을 "열고(open) · 이벤트를 쓰고(event) · 닫는(close)" 세 동작의 출구입니다.
 * (개발지식을 위한 설명) 인터페이스 클래스 대신 std::function 멤버 셋을 둔 가벼운 콜백 묶음입니다.
 *   비어 있는 함수(설정 안 함)는 호출 전에 if (sink_.event) 로 확인합니다.
 * (언어/문법 설명) std::function<void(인자들)>: 반환 void, 그 인자를 받는 호출 가능 객체. 인자 이름(trace_id 등)은 설명용입니다.
 */
// TraceSink 는 진단 기록을 내보내는 통로입니다(엔진이 TraceOpen·TraceEvent·TraceClose 로 바꾼다).
// 기록 부품을 버스 없이 테스트하려고 함수 셋으로 둔다.
struct TraceSink {
    std::function<void(std::uint64_t trace_id, int battle_number)> open;
    std::function<void(std::uint64_t trace_id, const std::string& event, nlohmann::json fields)> event;
    std::function<void(std::uint64_t trace_id)> close;
};

// frame_key_matches 는 판독 결과가 battle 전투의 요청으로 나온 것인지 봅니다(Python latest[0][:3] == battle_key).
// 다른 전투·캡처의 늦은 프레임을 판단과 진단에 섞지 않으려고 둔다.
bool frame_key_matches(const msg::FrameKey& key, const BattleKey& battle);

// pattern_json 은 배치 판독을 Python 튜플 (문구, 내 방향, 상대 방향들, 내 부대 점) 의 JSON 모양으로 바꿉니다.
// 진단 frame 줄의 pattern 필드를 Python 판 trace.jsonl 과 같은 모양으로 남긴다.
nlohmann::json pattern_json(const std::optional<msg::PatternReading>& pattern);

// camera_points_json 은 방향별 점을 {"3": [[x,y]..], "null": [..]} 로 바꿉니다(Python dict 의 json.dumps, None 키는 "null").
// 진단 frame 줄의 points 필드를 Python 판과 같은 모양으로 남긴다.
nlohmann::json camera_points_json(const msg::CameraReading& camera);

// candidate_groups_json 은 계획의 후보군을 {"방향": {candidates, guide, points, reference}} 로 바꿉니다.
// 후보 고정·판단 기록에 부대 추적 상태를 함께 남겨 엉뚱한 부대를 친 경우를 나중에 확인하게 한다.
nlohmann::json candidate_groups_json(const BattleCamera& plan);

/*
 * (앱으로서 설명) 전투 진단 기록의 상태 관리자. 판단 엔진이 매 주기 frame()(프레임 기록)·decision()(판단 기록)을 부르고,
 *   이 클래스가 (1) 새 전투면 진단을 새로 열고 'start' 기록 (2) 같은 프레임·같은 판단 반복은 건너뜀
 *   (3) 1초마다 프레임 수신률('frame_rate') 집계 (4) 입력 직후 첫 프레임에 after_input 표시를 담당합니다.
 * (개발지식을 위한 설명) trace_id 는 진단 세션의 세대 번호입니다. 입력 결과는 비동기라 다음 전투가 시작된 뒤 늦게 올 수 있어,
 *   그 경우 record_to 로 "제출 당시의 진단"에 써서 기록이 다른 전투 폴더에 섞이지 않게 합니다.
 */
// BattleTraceRecorder 는 지금 열린 전투 진단(trace_id)과 중복 기록을 거르는 상태를 들고 있습니다.
// 같은 판단이 매 주기 되풀이 기록되면 로그가 넘치므로, 프레임은 요청 시각으로, 판단은 (code, 프레임, detail) 로 거른다.
class BattleTraceRecorder {
public:
    // BattleTraceRecorder 는 내보낼 통로를 받아 닫힌 상태로 시작합니다.
    // 엔진이 통로를 버스 메시지로 이어 주고, 테스트는 함수로 바로 받게 하려고 통로를 주입받는다.
    explicit BattleTraceRecorder(TraceSink sink) : sink_(std::move(sink)) {}  // (언어/문법 설명) std::move(sink): 인자로 받은 값을 복사하지 않고 멤버로 "옮긴다"(이동 의미론). 값으로 받고 move 하는 관용구.

    // active 는 전투 진단이 열려 있는지입니다(Python trace_dir is not None).
    // 진단이 닫혀 있으면 기록 요청을 버려야 다른 전투의 폴더에 섞이지 않는다.
    bool active() const { return trace_id_.has_value(); }
    std::optional<std::uint64_t> trace_id() const { return trace_id_; }

    // record 는 열린 진단에 이벤트 하나를 남깁니다(닫혀 있으면 버린다).
    // 엔진의 여러 지점(입력 중단·종료 패킷·후보 고정 등)이 같은 통로로 쓰게 한다.
    void record(const std::string& event, nlohmann::json fields);  // (언어/문법 설명) nlohmann::json fields 를 값으로 받는다: 호출자가 임시 객체를 넘기면 복사 없이 이동되고, 안에서 다시 move 로 넘긴다.

    // record_to 는 지정한 진단에 이벤트를 남깁니다(입력 결과처럼 제출 때 열려 있던 진단에 써야 하는 경우).
    // 입력 결과는 다음 전투가 시작된 뒤 늦게 올 수 있어 열린 진단이 아니라 제출 당시 진단을 지정한다.
    void record_to(std::uint64_t trace_id, const std::string& event, nlohmann::json fields);

    // end 는 열린 진단에 'end' 를 남기고 닫습니다(Python trace_dir = None).
    // 전투 단계를 벗어나거나 앱이 끝날 때 쓴다.
    void end(const std::string& stage);

    // frame 은 전투 단계 프레임 하나를 기록합니다(Python trace_battle_frame).
    // 새 전투면 진단을 새로 열고 'start' 를, 1초마다 'frame_rate' 를 남긴다. battle_stage 가 아니면 진단을 닫는다.
    // 반환: 이번에 새 진단을 열었으면 true(엔진이 경로 로그를 남긴다).
    bool frame(const BattleKey& key, const std::string& stage, bool battle_stage, const msg::FrameReading* latest,  // (언어/문법 설명) const msg::FrameReading* latest: "없을 수도 있는" 입력을 포인터(nullptr 허용)로 받는다. 소유권은 없다.
               const std::string& connection, const nlohmann::json& input_settings, double now_mono);

    // decision 은 전투 판단 하나를 기록합니다(Python trace_battle_decision).
    // 입력이 아닌 판단은 (code, 프레임 시각, detail) 이 바뀔 때만 남긴다.
    void decision(const BattleCamera& plan, const std::string& code, const msg::FrameReading* latest,
                  const std::optional<nlohmann::json>& sequence, const std::string& feed_status, double now_mono,
                  std::int64_t now_wall_ns);

    std::uint64_t dropped = 0;          // 저장 adapter 가 알려 준 버린 개수(TraceStats)  // (언어/문법 설명) public 데이터 멤버: 엔진이 직접 읽고 쓰는 값(dropped·trace_input·post_at·key).
    int trace_input = 0;                // 이 진단에서 낸 입력 번호
    // post_at 은 (입력이 끝난 시각, 입력 번호)이고, 그 뒤 요청한 첫 프레임에 after_input 으로 이어 붙인다.
    std::optional<std::pair<double, int>> post_at;
    std::optional<BattleKey> key;

private:
    TraceSink sink_;
    std::optional<std::uint64_t> trace_id_;
    std::uint64_t next_id_ = 0;
    std::optional<double> trace_frame_;
    std::optional<std::tuple<std::string, std::optional<double>, std::string>> trace_decision_;  // (언어/문법 설명) optional<tuple<...>>: 마지막으로 기록한 (판단 코드, 프레임 시각, 상세) 묶음. tuple 끼리 == 로 한 번에 비교할 수 있다.
    // rate_ 는 1초 단위 수신률 집계 (첫 요청 시각, 첫 frame_id, 받은 수, 판독 성공 수)다.
    std::optional<std::tuple<double, std::int64_t, int, int>> rate_;
};

}  // namespace pi::decide
