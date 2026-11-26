// 전투 하나의 상태 기계입니다: 배치 확정 → 시작 시퀀스 → 대상마다 [시점 이동 → 조준 공격(+시점 복귀)] → 퇴각.
// 원본: legacy/pi_app/battle_camera.py(BattleCamera, plan_approach, arrow_pulse). 버스를 모른다.
// 좌표: 미니맵 점·흰 사각형 중심은 미니맵 ROI px, 체력바·투영점은 1280×720 프레임 px, goto 는 1920×1080 데스크톱 px.
// 시각은 모두 steady 초(Python time.monotonic)다.
#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "decide/battle_inputs.hpp"
#include "decide/geometry.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"

namespace pi::decide {

// kBattleFps 는 전투 중 노트북에 요청하는 프레임 속도(초당 장)입니다.
// "두 프레임 동안 안 보이면" 판단(search_closer)과 영상 요청 정책이 같은 값을 써야 해서 한 곳에 둔다.
inline constexpr int kBattleFps = 10;
// kBattleLimitSeconds 는 전투 진입 패킷 시점부터 퇴각을 시작할 때까지의 절대 제한 시간(초)입니다.
// 판독·입력이 어디서 막히든 전투에 무한정 머물지 않게 하는 마지막 안전장치다.
inline constexpr double kBattleLimitSeconds = 16;
// kBattleStallSeconds 는 실제 진척이 없을 때 퇴각을 시작하는 시간(초)입니다.
// 같은 대기를 반복하며 16초를 다 쓰기 전에 일찍 빠져나오려는 것이다.
inline constexpr double kBattleStallSeconds = 6;
// kGroupTrackRadius 는 미니맵 점을 어떤 부대의 직전 점들과 같은 부대로 이어 볼 최대 거리(미니맵 px)입니다.
// 부대가 방향 구역을 넘어가도 따라가되 너무 먼 점은 잇지 않기 위해서다.
inline constexpr double kGroupTrackRadius = 18;
// kGroupAssignmentMargin 은 가장 가까운 부대와 다음 부대의 거리 차가 이보다 작으면 애매하다고 보는 기준(미니맵 px)입니다.
// 두 부대가 붙어 있을 때 한 점을 엉뚱한 부대로 옮기지 않게 한다.
inline constexpr double kGroupAssignmentMargin = .75;
// kCameraSettle 은 화살표 입력 완료 뒤 이 시간(초) 안에 요청된 프레임은 이동 결과로 보지 않는 여유입니다.
// 게임이 시점을 다시 그리기 전 프레임으로 이동 0 을 잘못 학습하지 않게 한다.
inline constexpr double kCameraSettle = .035;
// kNoMovementTimeout 은 입력 완료 뒤 이 시간(초)까지 시점이 움직이지 않으면 그 화살표가 막혔다고 보는 기준입니다.
// 너무 짧으면 느린 렌더링을 막힘으로, 너무 길면 막힌 방향에서 시간을 낭비한다.
inline constexpr double kNoMovementTimeout = .24;
// kMinMovement 는 이동으로 인정할 최소 흰 사각형 이동량(미니맵 px)입니다.
// JPEG·검출 흔들림을 실제 이동으로 배우지 않으려는 값이다. 대상 쪽 접근(진척) 판정에도 쓴다.
inline constexpr double kMinMovement = .75;
// kFrameMaxAge 는 판단에 쓸 프레임의 최대 나이(초)입니다.
// 0.6초 넘게 지난 화면으로 시점을 움직이면 이미 바뀐 상황에 입력하게 된다.
inline constexpr double kFrameMaxAge = .6;
// kAimFrameMaxAge 는 조준 공격에 쓸 프레임의 최대 나이(초)입니다(10 FPS 두 장).
// 몬스터는 움직이므로 조준은 시점 이동보다 더 신선한 화면을 요구한다.
inline constexpr double kAimFrameMaxAge = .20;
// kRetreatFrameTimeout 은 퇴각 단계 입력 뒤 다음 화면을 기다리는 시간(초)입니다(확인 단계는 2초).
// 그 안에 기대한 창이 안 보이면 같은 단계를 재시도하거나 실패로 판단한다.
inline constexpr double kRetreatFrameTimeout = 1.0;
// kRetreatAttempts 는 퇴각 한 단계를 보내는 최대 횟수(첫 시도 포함)입니다.
// 입력이 안 먹은 경우를 한 번은 다시 시도하되 무한 반복으로 엉뚱한 메뉴를 누르지 않게 한다.
inline constexpr int kRetreatAttempts = 2;

// BattleKey 는 전투 하나를 가리키는 값입니다(Python (CharacterState, session, battle_number)).
// 캡처 세대까지 넣어 이전 캡처·전투의 계획·프레임·진단을 버린다.
struct BattleKey {
    std::uint64_t capture_epoch = 0;
    std::optional<std::int64_t> session;
    int battle_number = 0;
    bool operator==(const BattleKey&) const = default;
};

// Observation 은 미니맵 관측 하나입니다(Python (요청 시각, 흰 사각형 중심, {방향: 점들})).
// groups 의 방향 0 은 방향을 정할 수 없는 점(Python None)이다. 순서는 판독 결과 순서를 그대로 둔다.
struct Observation {
    double stamp = 0;
    std::optional<msg::PointF> center;
    std::vector<std::pair<int, std::vector<msg::PointF>>> groups;
};

// RetreatView 는 퇴각 화면 판독 하나입니다(Python (프레임 시각, RETREAT_* 문구)).
// 퇴각 입력이 게임에 먹었는지는 화면으로만 알 수 있어, 판독 시각과 함께 넘겨 입력 뒤의 화면인지 가린다.
struct RetreatView {
    double stamp = 0;
    msg::RetreatOverlay view = msg::RetreatOverlay::Unknown;
};

// RetreatStage 는 퇴각 단계입니다(Python None·'open'·'click'·'confirm'·'failed').
// 단계마다 화면에서 메뉴·확인창을 확인한 뒤 다음 단계를 보내야 해서 단계를 상태로 둔다.
enum class RetreatStage { None, Open, Click, Confirm, Failed };

// retreat_stage_name 은 단계의 Python 문자열입니다(진단 기록·설정 키). None 이면 빈 문자열.
// 진단 기록과 설정 파일(retreat.open 등)이 Python 문자열을 그대로 쓰므로 enum 을 그 이름으로 바꾼다.
const char* retreat_stage_name(RetreatStage stage);

// CandidateGroup 은 상대 부대 하나의 추적 상태입니다(Python candidate_groups[방향]).
// candidates 는 시작 프레임 점(고정), guide 는 지금 평균점, points 는 이번 프레임 점, reference 는 마지막으로 본 점이다.
struct CandidateGroup {
    std::vector<msg::PointF> candidates;
    msg::PointF guide;
    std::vector<msg::PointF> points;
    std::vector<msg::PointF> reference;
};

// ApproachMove 는 plan_approach 가 고른 화살표 입력입니다(rate 는 기록용 학습 속도).
// Python 튜플 (arrow, hold_ms, rate) 를 이름 있는 필드로 바꿔 순서 실수를 막는다.
struct ApproachMove {
    std::string arrow;
    long long hold_ms = 0;
    std::optional<double> rate;
    bool operator==(const ApproachMove&) const = default;
};

// RateTable 은 화살표별 이동 속도(미니맵 px/ms)입니다(넣은 순서 유지, Python dict).
using RateTable = std::vector<std::pair<std::string, double>>;

// arrow_pulse 는 화살표 키를 hold_ms 동안 누르고 떼는 시퀀스입니다(keydown·wait·keyup).
// 누르는 시간 = 시점 이동량을 설정값으로 조절하려고 고정 펄스(keyboard) 대신 나눠 보낸다.
nlohmann::json arrow_pulse(const std::string& arrow, long long hold_ms);

// plan_approach 는 대상 투영점을 보이는 영역 안으로 끌어오기 위해 누를 화살표 하나를 고릅니다(이미 안이면 비어 있음).
// 한 번에 한 번만 눌러 새 프레임으로 결과를 확인하려는 설계다. 우선순위: 막히지 않은 화살표 → 더 많이 벗어난 축 → 예상 진척.
// search_closer 면 영역을 화면 중앙 ±80px 로 좁힌다(예측상 보여야 하는데 체력바가 안 보일 때).
std::optional<ApproachMove> plan_approach(const msg::PointF& projected, const RateTable& rates,
                                          const std::set<std::string>& blocked, long long hold_ms,
                                          bool search_closer = false);

// BattleCamera 는 전투 하나(key)의 진행 상태를 들고 매 주기 다음 HID 입력을 정합니다.
// 입력 하나를 보낸 뒤에는 그 입력이 끝난 다음에 요청된 새 프레임을 보고서야 다음 입력을 정해, 화면과 어긋난 연속 입력을 막는다.
class BattleCamera {
public:
    // BattleCamera 는 전투 하나를 시작합니다. entered_at(진입 패킷 steady 시각)이 있으면 그때부터 제한 시간을 센다.
    // settings 는 엔진이 가진 설정 객체이고 매 입력 때 다시 읽어 저장 즉시 반영한다(이 객체보다 오래 살아야 한다).
    BattleCamera(BattleKey key, double now, const BattleInputs& settings, std::optional<double> entered_at = std::nullopt);

    // set_pattern 은 확정된 배치로 공격 순서와 상대 부대 후보군을 정합니다.
    // 순서는 내 방향에서 시계 방향, 정반대 부대는 마지막이다. 시작 프레임 점을 이후 추적의 출발점으로 고정한다.
    void set_pattern(int direction, const std::vector<int>& groups, const std::vector<msg::PointF>& allies,
                     const std::optional<Observation>& observation = std::nullopt);

    // observe 는 새 프레임의 미니맵 점을 각 부대의 직전 점들에 가까운 쪽으로 다시 배정해 부대를 추적합니다.
    // 판독기가 방향 구역으로 나눈 점을 그대로 쓰면 부대가 구역을 넘는 순간 다른 부대로 바뀌어서 거리로 다시 묶는다.
    void observe(const std::optional<Observation>& observation);

    // measure_movement 는 직전 화살표 입력 전후의 흰 사각형 중심을 비교해 이동 속도를 배우거나 막힘을 기록합니다.
    // 반환: 측정이 끝났으면 true, 아직 움직임을 기다려야 하면 false.
    bool measure_movement(double stamp, const msg::PointF& center);

    // movement_rates 는 화살표별 최근 3개 표본의 중앙값 속도입니다.
    // 한 번 튄 표본에 휘둘리지 않도록 평균 대신 중앙값을 쓴다.
    RateTable movement_rates() const;

    // retreat_input_ready 는 퇴각 단계 시퀀스가 쓰는 장치(마우스·키보드)가 연결돼 있는지입니다.
    // 연결되지 않은 장치로 보낸 입력은 사라지고 재시도 횟수만 소모하므로 기다리게 한다.
    bool retreat_input_ready(RetreatStage stage, bool mouse_ready, bool keys_ready) const;

    // finish 는 전투 진행을 끝내고 퇴각 첫 단계(open) 시퀀스를 돌려줍니다(장치가 없으면 비어 있고 끝내지 않는다).
    // 퇴각 장치가 없을 때 끝내 버리면 재시도 없이 전투에 남으므로, 그때는 다음 주기에 같은 사유로 다시 시도하게 한다.
    std::optional<nlohmann::json> finish(const std::string& reason, double now, bool mouse_ready = true,
                                         bool keys_ready = true);

    // retry_retreat_at_limit 은 제한 시각 전에 실패한 퇴각을 절대 제한 시각에 한 번 더 시작하게 합니다.
    // 일찍 시작한 퇴각이 실패한 채 전투에 남지 않게 하는 마지막 재시도다. 반환: 재시도를 준비했으면 true.
    bool retry_retreat_at_limit(double now);

    // send_retreat_step 은 퇴각 단계를 기록하고 그 시퀀스 사본을 돌려줍니다.
    // 같은 단계를 다시 보내면 시도 횟수를 올리고 다른 단계면 1 로 되돌려 단계별로 센다.
    nlohmann::json send_retreat_step(RetreatStage stage, double now, const std::string& detail_text);

    // next_retreat 는 퇴각 중 화면 판독을 보고 다음 퇴각 단계·재시도·실패를 정합니다.
    // Esc·클릭·Enter 가 먹었는지는 화면으로만 알 수 있어 단계마다 기대한 창이 보일 때 다음 단계로 넘어간다.
    std::optional<nlohmann::json> next_retreat(const std::optional<RetreatView>& observation, double now,
                                               bool mouse_ready, bool keys_ready);

    // stalled 는 퇴각 전인데 kBattleStallSeconds 동안 진척이 없었는지입니다.
    // 같은 대기 문구를 반복하며 제한 시간을 다 쓰지 않도록 정체를 따로 감시한다.
    bool stalled(double now) const;

    // retreat_trigger 는 지금 퇴각을 시작해야 할 사유입니다(없으면 비어 있음).
    // 우선순위: 이미 정해진 timeout_reason → 절대 제한 시간 → 정체. 엔진(감시 로그·취소)과 next_sequence 가 같은 판단을 쓴다.
    std::optional<std::string> retreat_trigger(double now) const;

    // remaining_attack_steps 는 중간에 실패한 공격에서 아직 보내지 않은 단계만 돌려줍니다.
    // 공격 키가 이미 나갔으면 처음부터 다시 보내면 두 번 들어가므로 남은 단계만 잇는다. 효과 입력이 안 나갔으면 비어 있음.
    std::optional<nlohmann::json> remaining_attack_steps(const msg::SequenceResult& result);

    // next_sequence 는 이번 주기에 보낼 시퀀스를 정합니다(없으면 비어 있고 detail 에 이유).
    // 입력 완료 처리·퇴각 감시·시작 시퀀스·시점 이동·조준 공격을 순서대로 판단해 한 번에 입력 하나만 진행되게 한다.
    std::optional<nlohmann::json> next_sequence(const std::optional<Observation>& observation, double now,
                                                bool mouse_ready = true, bool keys_ready = true,
                                                const std::optional<RetreatView>& retreat_view = std::nullopt,
                                                const std::optional<msg::BattleScene>& scene = std::nullopt);

    // input_submitted 는 이 계획의 입력을 제출했음을 기록합니다(Python plan.future = Future).
    // 결과가 올 때까지 다음 입력을 정하지 않으려고 제출 id 를 기억한다.
    void input_submitted(std::int64_t id);

    // deliver 는 제출 결과를 받습니다(지금 제출한 것이 아니면 false).
    // 결과는 다음 next_sequence 가 거둔다.
    bool deliver(std::int64_t id, const msg::SequenceResult& result);

    // input_active 는 거두지 않은 입력이 있는지(Python future is not None), input_running 은 아직 끝나지 않았는지입니다.
    // 엔진이 입력 완료 시각·진단 연결을 정하고, 실행 중 입력을 취소할지 판단하는 데 쓴다.
    bool input_active() const { return input_id_.has_value(); }
    bool input_running() const { return input_id_.has_value() && !input_result_.has_value(); }
    std::optional<std::int64_t> input_id() const { return input_id_; }

    BattleKey key;
    double battle_deadline = 0;
    std::optional<int> direction;
    std::optional<std::vector<int>> groups;
    std::optional<msg::PointF> own_center;
    std::vector<msg::PointF> allies;
    std::size_t index = 0;
    std::optional<msg::PointF> target;
    std::optional<msg::PointF> approach;
    std::vector<std::pair<int, CandidateGroup>> candidate_groups;
    double tracked_at = 0;
    nlohmann::json last_aim;             // null 이면 없음(진단 기록용 dict)
    bool started = false;
    bool finished = false;
    std::optional<double> input_finished_at;
    double after = 0;
    std::vector<std::pair<std::string, std::deque<double>>> rates;
    struct PendingMovement {
        std::string arrow;
        long long hold_ms = 0;
        msg::PointF before;
        double before_stamp = 0;
    };
    std::optional<PendingMovement> pending_movement;
    nlohmann::json last_feedback;        // null 이면 없음
    std::uint64_t feedback_serial = 0;   // last_feedback 이 바뀔 때마다 오른다(Python is 비교 대신)
    std::set<std::string> blocked_arrows;
    std::optional<double> hidden_since;
    struct ReturnCheck {
        int input_id = 0;
        double after = 0;
        msg::PointF before;
    };
    std::optional<ReturnCheck> return_check;
    std::optional<msg::PointF> home_center;
    RetreatStage retreat_stage = RetreatStage::None;
    int retreat_attempts = 0;
    double retreat_sent_at = 0;
    bool retreat_input_ok = false;
    double last_progress = 0;
    bool attack_pending = false;
    std::optional<nlohmann::json> attack_sequence;
    bool attack_started = false;
    int attack_retries = 0;
    bool attack_returning = false;
    std::optional<std::string> timeout_reason;
    bool retreat_request_logged = false;
    bool retreat_at_limit = false;
    std::size_t search_index = 0;
    bool center_seen = false;
    std::string detail = "전투 패턴 읽기";

    // group 은 방향의 후보군(없으면 nullptr)입니다.
    // Python dict.get 처럼 없는 방향을 안전하게 찾으려고 둔다.
    CandidateGroup* group(int slot);

private:
    // move_camera 는 고른 화살표 입력을 측정 대기로 기록하고 그 펄스 시퀀스를 돌려줍니다.
    // 입력 전 흰 사각형 중심과 프레임 시각을 남겨야 다음 프레임에서 실제 이동량을 재고 속도를 배울 수 있다.
    nlohmann::json move_camera(const ApproachMove& move, const msg::PointF& center, double stamp, int target_direction);
    const BattleInputs& settings_;
    std::optional<std::int64_t> input_id_;
    std::optional<msg::SequenceResult> input_result_;
};

}  // namespace pi::decide
