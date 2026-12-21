/*
 * [파일 개요] src/decide/battle_camera.hpp
 * (앱으로서 설명) 거상 전투 한 판을 자동으로 진행하는 "전투 카메라" 상태 기계의 선언이다.
 *   전투가 시작되면(상태 계층이 전투 진입 패킷 0x03F0 을 보고 Phase=Battle) DecisionEngine 이 BattleCamera 를 하나 만들고,
 *   노트북 화면(10 FPS 로 요청한 JPEG)의 판독 결과(미니맵 점·흰 사각형·적 체력바·퇴각 창)를 매 Tick 넘겨 받는다.
 *   진행: (1) 배치 확정(내 방향 + 상대 부대 방향들) → (2) 시작 시퀀스 → (3) 대상 부대마다
 *   [화살표 키로 시점 이동 → 적 체력바 아래를 조준해 공격 → 필요하면 시점 복귀] → (4) 퇴각(Esc → 중앙 클릭 → Enter).
 *   16초 절대 제한·6초 무진척(stall)이면 남은 대상과 무관하게 퇴각한다.
 * (개발지식을 위한 설명) 핵심 개념 세 가지.
 *   - 상태 기계(state machine): started·index·retreat_stage·attack_* 같은 필드가 "지금 어느 단계인지"를 표현한다.
 *   - 폐루프 제어(closed-loop): 입력을 하나 보내고, 그 입력이 끝난 "뒤에 요청된" 프레임을 보고서야 다음 입력을 정한다(after 필드).
 *     화면을 보지 않고 연속 입력하면 게임 상태와 어긋나기 때문이다.
 *   - 온라인 학습: 화살표를 hold_ms 만큼 눌렀을 때 미니맵 흰 사각형(현재 시야)이 얼마나 움직였는지로 속도(px/ms)를 배운다.
 *   - 감시(watchdog): 절대 제한 시간·정체 시간으로 어떤 경우에도 전투에 갇히지 않게 한다.
 *   이 클래스는 버스를 모르는 순수 부품이라, 시간(now)과 판독을 인자로 넣어 실제로 기다리지 않고 테스트한다.
 */
// 전투 하나의 상태 기계입니다: 배치 확정 → 시작 시퀀스 → 대상마다 [시점 이동 → 조준 공격(+시점 복귀)] → 퇴각.
// 원본: legacy/pi_app/battle_camera.py(BattleCamera, arrow_pulse). 시점 이동은 흰 사각형 기준(plan_view_move)으로 바꿨다. 버스를 모른다.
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
#include "decide/camera_profile.hpp"
#include "decide/camera_tracker.hpp"
#include "decide/geometry.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"

namespace pi::decide {

/*
 * (언어/문법 설명) inline constexpr 변수(C++17): 컴파일 시간 상수이면서 헤더에 정의해도 여러 .cpp 에서 하나로 취급된다(ODR 위반 없음).
 *   예전에는 헤더에 상수를 두려면 static const 나 extern 선언 + .cpp 정의가 필요했다.
 * (개발지식을 위한 설명) 매직 넘버를 이름 있는 상수로 모아, 수치의 의미와 단위(초, 미니맵 px)를 주석으로 남기는 관례다.
 */
// kBattleFps 는 전투 중 노트북에 요청하는 프레임 속도(초당 장)입니다.
// "두 프레임 동안 안 보이면" 판단(중앙 재이동)과 영상 요청 정책이 같은 값을 써야 해서 한 곳에 둔다.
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
inline constexpr double kGroupAssignmentMargin = .75;  // (언어/문법 설명) .75 는 0.75 와 같은 double 리터럴(앞의 0 생략).
// kCameraSettle 은 화살표 입력 완료 뒤 이 시간(초) 안에 요청된 프레임은 이동 결과로 보지 않는 여유입니다.
// 게임이 시점을 다시 그리기 전 프레임으로 이동 0 을 잘못 학습하지 않게 한다.
inline constexpr double kCameraSettle = .035;
// kNoMovementTimeout 은 입력 완료 뒤 이 시간(초)까지 시점이 움직이지 않으면 그 화살표가 막혔다고 보는 기준입니다.
// 너무 짧으면 느린 렌더링을 막힘으로, 너무 길면 막힌 방향에서 시간을 낭비한다.
inline constexpr double kNoMovementTimeout = .24;
// kMinMovement 는 이동으로 인정할 최소 흰 사각형 이동량(미니맵 px)입니다.
// JPEG·검출 흔들림을 실제 이동으로 배우지 않으려는 값이다. 대상 쪽 접근(진척) 판정에도 쓴다.
inline constexpr double kMinMovement = .75;
// kMinLearnMovement 는 속도 표본으로 배울 최소 이동량(미니맵 px)입니다.
// 이동 시간을 거리/속도로 계산하면 짧은 축은 1~2px 만 움직이는데, 그만큼은 JPEG 흔들림(±0.5px)이 커서 속도를 망친다.
inline constexpr double kMinLearnMovement = 2.0;
// kMinPanMs·kMaxPanMs 는 계산한 화살표 누름 시간의 하한·상한(ms)입니다.
// 하한은 너무 짧은 누름을 게임이 놓치지 않게, 상한은 잘못 배운 속도 하나로 맵 끝까지 지나치지 않게 한다(남은 거리는 다음 프레임으로 다시 계산).
inline constexpr long long kMinPanMs = 10;
inline constexpr long long kMaxPanMs = 1500;
// kArrowChordGapMs 는 화살표 두 개를 함께 누를 때 첫 키와 둘째 키 사이 간격(ms)입니다.
// 시퀀스 규칙상 HID 동작 사이에 wait 가 있어야 하고, 대각선 이동을 위해 그 간격은 짧게 둔다.
inline constexpr long long kArrowChordGapMs = 10;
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
/*
 * (앱으로서 설명) BattleKey 는 "어느 캡처의, 어느 접속(session)의, 몇 번째 전투인가"를 묶은 식별자다.
 *   새 전투가 시작되거나 캡처를 다시 시작하면 키가 달라져, 이전 전투의 계획·늦게 온 프레임을 자동으로 버릴 수 있다.
 * (개발지식을 위한 설명) 세대 번호(generation) 패턴: 비동기 결과에 "만든 시점의 키"를 붙여 두고, 지금 키와 다르면 버린다.
 * (언어/문법 설명) bool operator==(...) const = default; 는 C++20 의 기본 비교 연산자: 모든 멤버를 차례로 == 비교한다.
 *   std::uint64_t 는 부호 없는 64비트 정수, std::optional<std::int64_t> 는 session 을 아직 모를 수도 있음을 표현한다.
 */
struct BattleKey {
    std::uint64_t capture_epoch = 0;
    std::optional<std::int64_t> session;
    int battle_number = 0;
    bool operator==(const BattleKey&) const = default;
};

// Observation 은 미니맵 관측 하나입니다(Python (요청 시각, 흰 사각형 중심, {방향: 점들})).
// groups 의 방향 0 은 방향을 정할 수 없는 점(Python None)이다. 순서는 판독 결과 순서를 그대로 둔다.
/*
 * (앱으로서 설명) Observation 은 프레임 한 장에서 읽은 미니맵 정보: 요청 시각, 흰 사각형(내 현재 시야) 중심, 방향별 부대 점 목록.
 * (언어/문법 설명) std::vector<std::pair<int, std::vector<msg::PointF>>>: (방향, 점들) 쌍의 배열.
 *   map 대신 vector<pair> 를 쓴 것은 Python dict 처럼 "넣은 순서"를 지키기 위해서다(std::map 은 키 순으로 정렬된다).
 */
struct Observation {
    double stamp = 0;
    std::optional<msg::PointF> center;
    std::vector<std::pair<int, std::vector<msg::PointF>>> groups;
    std::optional<msg::PointF> border_center;   // 색상 식별 모드: 테두리 매칭 시야 중심(center 가 없을 때만)
    std::optional<msg::CameraMotion> motion;    // 색상 식별 모드: 배경 이동량 누적
};

// RetreatView 는 퇴각 화면 판독 하나입니다(Python (프레임 시각, RETREAT_* 문구)).
// 퇴각 입력이 게임에 먹었는지는 화면으로만 알 수 있어, 판독 시각과 함께 넘겨 입력 뒤의 화면인지 가린다.
// (앱으로서 설명) 퇴각 창 판독(메뉴가 떴는지, 확인창이 떴는지 등)과 그 프레임의 시각. msg::RetreatOverlay 는 messages/frame.hpp 의 enum.
struct RetreatView {
    double stamp = 0;
    msg::RetreatOverlay view = msg::RetreatOverlay::Unknown;
};

// RetreatStage 는 퇴각 단계입니다(Python None·'open'·'click'·'confirm'·'failed').
// 단계마다 화면에서 메뉴·확인창을 확인한 뒤 다음 단계를 보내야 해서 단계를 상태로 둔다.
/*
 * (앱으로서 설명) 퇴각 절차의 단계. None(퇴각 전) → Open(Esc 로 메뉴 열기) → Click(중앙 좌클릭) → Confirm(Enter) / 실패하면 Failed.
 * (언어/문법 설명) enum class(범위 있는 열거형): 값 이름이 RetreatStage::Open 처럼 타입 이름으로 한정되고, int 로 암시적 변환되지 않는다.
 */
enum class RetreatStage { None, Open, Click, Confirm, Failed };

// retreat_stage_name 은 단계의 Python 문자열입니다(진단 기록·설정 키). None 이면 빈 문자열.
// 진단 기록과 설정 파일(retreat.open 등)이 Python 문자열을 그대로 쓰므로 enum 을 그 이름으로 바꾼다.
const char* retreat_stage_name(RetreatStage stage);

// CandidateGroup 은 상대 부대 하나의 추적 상태입니다(Python candidate_groups[방향]).
// candidates 는 시작 프레임 점(고정), guide 는 지금 평균점, points 는 이번 프레임 점, reference 는 마지막으로 본 점이다.
/*
 * (앱으로서 설명) 상대 부대 하나를 미니맵에서 프레임마다 따라가기 위한 기록이다.
 *   candidates(전투 시작 때 점, 고정) / guide(지금 평균 위치, 조준·시점 이동 목표) / points(이번 프레임 점) / reference(마지막으로 본 점).
 * (개발지식을 위한 설명) 간단한 다중 객체 추적(multi-object tracking): 새 관측 점을 직전 위치와의 거리로 기존 트랙에 배정한다.
 */
struct CandidateGroup {
    std::vector<msg::PointF> candidates;
    msg::PointF guide;
    std::vector<msg::PointF> points;
    std::vector<msg::PointF> reference;
};

// ApproachMove 는 시점 이동에 누를 화살표 하나와 누를 시간입니다(rate 는 시간을 정한 학습 속도, 모르면 비어 있음).
// Python 튜플 (arrow, hold_ms, rate) 를 이름 있는 필드로 바꿔 순서 실수를 막는다.
/*
 * (앱으로서 설명) "어느 화살표 키를 몇 ms 누를지" 결정 하나. 예: {"right", 50ms}. rate 는 그 판단에 쓴 학습 속도(진단 기록용).
 * (개발지식을 위한 설명) 튜플 대신 이름 있는 필드 struct 를 쓰면 순서 실수를 컴파일러·리뷰가 잡기 쉽다.
 */
struct ApproachMove {
    std::string arrow;
    long long hold_ms = 0;
    std::optional<double> rate;
    bool operator==(const ApproachMove&) const = default;
};

// RateTable 은 화살표별 이동 속도(미니맵 px/ms)입니다(넣은 순서 유지, Python dict).
using RateTable = std::vector<std::pair<std::string, double>>;  // (언어/문법 설명) 화살표 이름 → 속도 쌍의 배열. 삽입 순서를 지키려고 std::map 대신 vector<pair> 를 쓴다.

// arrow_pulse 는 화살표 키를 hold_ms 동안 누르고 떼는 시퀀스입니다(keydown·wait·keyup).
// 누르는 시간 = 시점 이동량이라 고정 펄스(keyboard) 대신 나눠 보낸다.
// (언어/문법 설명) 반환 nlohmann::json 은 [{"keydown":..},{"wait":hold_ms},{"keyup":..}] 형태의 HID 시퀀스 배열이다.
nlohmann::json arrow_pulse(const std::string& arrow, long long hold_ms);

// arrow_press 는 화살표 한두 개(가로·세로)를 각자의 시간만큼 함께 누르는 시퀀스입니다.
// 거상은 두 화살표를 함께 누르면 대각선으로 움직이므로, 두 축을 따로 누를 때보다 이동 시간이 긴 쪽 하나로 줄어든다.
// 긴 쪽을 먼저 누르고 kArrowChordGapMs 뒤 짧은 쪽을 눌러, 짧은 쪽을 먼저 뗀다.
nlohmann::json arrow_press(const std::vector<ApproachMove>& moves);

// arrow_holds 는 시퀀스에서 화살표 키를 누르고 있던 시간을 화살표별로 합칩니다(keyboard 한 번 누름은 세지 않는다).
// 전투 시작 시퀀스의 화살표(시작 위치에서 안쪽으로 시점 이동)로 이동 속도를 배우고, 시작 뒤 시점 위치를 예측하려고 둔다.
std::vector<ApproachMove> arrow_holds(const nlohmann::json& steps);

// ViewMoveInput 은 plan_view_move 의 조건입니다.
// 같은 타입(double) 값이 여럿이라 이름 있는 필드로 넘겨 순서 실수를 막는다.
struct ViewMoveInput {
    double margin = 0;           // 흰 사각형 안쪽 여유 비율(0~0.45, 설정 view_margin_pct)
    long long probe_ms = 0;      // 이 축의 속도를 전혀 모를 때 누를 시간(설정 pan_ms)
    double axis_ratio = 1;       // 가로 배율 / 세로 배율. 한 축 속도만 알 때 다른 축 속도를 추정한다
};

// plan_view_move 는 대상 점들이 미니맵 흰 사각형(여유 margin 을 뺀 안쪽) 안에 들어오도록 누를 화살표와 시간을 정합니다.
// 이미 안이면(또는 필요한 방향이 모두 막혔으면) 비어 있다. 시간은 남은 거리 / 학습 속도라 한 번 눌러 바로 들어오게 한다.
// 속도 오차로 다시 벗어나지 않도록 경계에서 안쪽 폭의 절반만큼 더 들어가게 잡는다. 점들이 안쪽보다 넓으면 그 중앙만 넣는다.
std::vector<ApproachMove> plan_view_move(const msg::PointF& camera, const std::vector<msg::PointF>& points,
                                         const RateTable& rates, const std::set<std::string>& blocked,
                                         const ViewMoveInput& input);

// BattleCamera 는 전투 하나(key)의 진행 상태를 들고 매 주기 다음 HID 입력을 정합니다.
// 입력 하나를 보낸 뒤에는 그 입력이 끝난 다음에 요청된 새 프레임을 보고서야 다음 입력을 정해, 화면과 어긋난 연속 입력을 막는다.
/*
 * (앱으로서 설명) BattleCamera 의 사용 순서(DecisionEngine::update_battle_camera 기준).
 *   1) 전투 진입 시 생성(key, now, 설정, 진입 시각) → 2) 배치가 확정되면 set_pattern
 *   3) 매 Tick: observe(새 미니맵) → next_sequence(...) 가 시퀀스를 돌려주면 엔진이 HID 에 제출 → input_submitted(id)
 *   4) SequenceFinished 가 오면 deliver(id, 결과) → 다음 next_sequence 가 결과를 거두고 다음 단계로
 *   5) retreat_trigger 가 사유를 돌려주면 퇴각 절차(finish → next_retreat → send_retreat_step).
 * (개발지식을 위한 설명) 순수 로직 클래스: 버스·시계·HID 를 모르고, "지금 시각과 관측을 넣으면 다음 행동을 돌려주는" 함수형 인터페이스.
 *   그래서 실제 게임 없이도 tests/decide/test_battle_camera.cpp 가 시간을 임의로 넣어 검증한다.
 *   public 데이터 멤버가 많은 것은 Python 클래스(battle_camera.py)를 그대로 옮기고 진단 기록·테스트가 내부 상태를 읽기 때문이다.
 */
class BattleCamera {
public:
    // BattleCamera 는 전투 하나를 시작합니다. entered_at(진입 패킷 steady 시각)이 있으면 그때부터 제한 시간을 센다.
    // settings 는 엔진이 가진 설정 객체이고 매 입력 때 다시 읽어 저장 즉시 반영한다(이 객체보다 오래 살아야 한다).
    /*
     * (언어/문법 설명) 생성자 인자 settings 는 const 참조로 받아 멤버 settings_ 참조에 묶는다. 복사하지 않으므로 원본 객체가 더 오래 살아야 한다.
     *   std::optional<double> entered_at = std::nullopt: "진입 시각을 모를 수도 있음"의 기본값.
     */
    // profiles 는 색상 식별 모드의 패턴별 이동 시간 표(엔진 소유, 이 객체보다 오래 산다)다. 없으면 표를 쓰지 않는다.
    // 전투 모드(HP바/색상)는 만들 때 설정에서 읽어 이 전투 동안 고정한다. 진행 중 모드를 바꾸면 기준점이 섞이기 때문이다.
    BattleCamera(BattleKey key, double now, const BattleInputs& settings, std::optional<double> entered_at = std::nullopt,
                 const CameraProfiles* profiles = nullptr);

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
    /*
     * (앱으로서 설명) next_sequence 는 이 클래스의 심장이다. 매 Tick 불려서 "지금 보낼 HID 시퀀스 하나" 또는 "아무것도 안 함"(detail 에 이유)을 정한다.
     *   판단 순서: 지난 입력 결과 거두기 → 퇴각 감시 → 시작 시퀀스 → 시점 이동 측정/화살표 → 조준 공격(+복귀) → 퇴각 단계.
     * (개발지식을 위한 설명) "한 번에 입력 하나" 규칙: 반환된 시퀀스가 끝날 때까지 input_running() 이 true 라 새 결정을 내리지 않는다.
     */
    std::optional<nlohmann::json> next_sequence(const std::optional<Observation>& observation, double now,
                                                bool mouse_ready = true, bool keys_ready = true,
                                                const std::optional<RetreatView>& retreat_view = std::nullopt,
                                                const std::optional<msg::BattleScene>& scene = std::nullopt,
                                                const std::optional<msg::ColorScene>& color = std::nullopt);

    // input_submitted 는 이 계획의 입력을 제출했음을 기록합니다(Python plan.future = Future).
    // 결과가 올 때까지 다음 입력을 정하지 않으려고 제출 id 를 기억한다.
    void input_submitted(std::int64_t id);

    // deliver 는 제출 결과를 받습니다(지금 제출한 것이 아니면 false).
    // 결과는 다음 next_sequence 가 거둔다.
    bool deliver(std::int64_t id, const msg::SequenceResult& result);

    // input_active 는 거두지 않은 입력이 있는지(Python future is not None), input_running 은 아직 끝나지 않았는지입니다.
    // 엔진이 입력 완료 시각·진단 연결을 정하고, 실행 중 입력을 취소할지 판단하는 데 쓴다.
    bool input_active() const { return input_id_.has_value(); }  // (언어/문법 설명) has_value(): optional 에 값이 있는지 확인. 헤더 안에서 바로 정의한 멤버 함수는 암시적으로 inline 이다.
    bool input_running() const { return input_id_.has_value() && !input_result_.has_value(); }
    std::optional<std::int64_t> input_id() const { return input_id_; }

    /*
     * (앱으로서 설명) 아래 public 데이터 멤버들은 전투 한 판의 진행 상태다. 주요 의미:
     *   battle_deadline(퇴각 시작 절대 시각), direction(내 방향), groups(공격 순서대로의 상대 방향), index(지금 몇 번째 대상),
     *   started(시작 시퀀스를 보냈나), finished(전투 진행 종료=퇴각 단계), after(이 시각 이후 요청된 프레임만 본다),
     *   rates(화살표별 최근 속도 표본), blocked_arrows(눌러도 안 움직인 화살표), retreat_*(퇴각 단계·시도 횟수),
     *   attack_*(공격 진행·재시도), detail(UI 에 보일 현재 상태 문구).
     */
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
    bool completed_targets = false;
    std::optional<double> input_finished_at;
    double after = 0;
    std::vector<std::pair<std::string, std::deque<double>>> rates;  // (언어/문법 설명) std::deque<double>: 앞뒤 삽입·삭제가 빠른 큐. 최근 3개 표본만 남기려고 앞에서 지운다.
    // (언어/문법 설명) 클래스 안에 정의한 중첩 struct. 이름은 BattleCamera::PendingMovement 가 된다. 화살표 입력 전 상태(측정 대기)를 담는다.
    struct PendingMovement {
        std::vector<ApproachMove> moves;  // 함께 누른 화살표들(축마다 하나)
        msg::PointF before;
        double before_stamp = 0;
        bool opening = false;             // 시작 시퀀스의 화살표: 속도만 배우고 안 움직여도 막힘으로 보지 않는다(대상 쪽 이동이 아니다)
    };
    std::optional<PendingMovement> pending_movement;
    nlohmann::json last_feedback;        // null 이면 없음
    std::uint64_t feedback_serial = 0;   // last_feedback 이 바뀔 때마다 오른다(Python is 비교 대신)
    std::set<std::string> blocked_arrows;
    std::optional<double> hidden_since;
    // (앱으로서 설명) ReturnCheck: 시점 복귀 입력 뒤, 화면이 원래 위치로 돌아왔는지 확인하기 위한 기록.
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

    // 색상 식별 모드 상태. color_mode 는 만들 때 정해 이 전투 동안 바뀌지 않는다.
    bool color_mode = false;
    CameraTracker tracker;               // 흰 사각형·테두리·이동량으로 정한 시야 중심
    std::optional<msg::PointF> ally_anchor;  // 배치 확정 때 이상치를 뺀 아군 중심(미니맵 px). 조준 기준점으로 전투 내내 고정한다
    // ColorApproach 는 지금 대상 하나로 시점을 옮기는 동안의 기록입니다.
    // 이동 시간 표 학습에 출발 위치·이동 횟수·표 사용 여부가 필요하고, 추가 이동 상한을 대상마다 세려고 둔다.
    struct ColorApproach {
        std::optional<msg::PointF> origin;  // 이 대상으로 옮기기 시작한 시야 중심(첫 대상은 배치 확정 프레임)
        int moves = 0;                      // 이 대상에 보낸 시점 이동 수(첫 이동 포함)
        bool profile_used = false;          // 첫 이동에 이동 시간 표를 썼는지
        bool failed_input = false;          // 이 대상 진행 중 입력이 실패했는지(그러면 학습하지 않는다)
    };
    ColorApproach color_approach;
    std::vector<ProfileSample> profile_samples;  // 엔진이 거둬 표에 반영하고 비운다
    nlohmann::json last_overlay;                 // 공격 직전 조준 진단(오버레이 그리기용, null 이면 없음)
    std::uint64_t overlay_serial = 0;            // last_overlay 가 바뀔 때마다 오른다

    // group 은 방향의 후보군(없으면 nullptr)입니다.
    // Python dict.get 처럼 없는 방향을 안전하게 찾으려고 둔다.
    CandidateGroup* group(int slot);  // (언어/문법 설명) 포인터 반환(CandidateGroup*): 없으면 nullptr. optional<T&> 는 표준에 없어서 포인터로 "없을 수 있는 참조"를 표현한다.

private:
    // 시작 입력 뒤 첫 유효 시야를 얻을 때까지만 한 번의 중앙 복구 이동을 허용한다.
    // move_camera 는 고른 화살표 입력을 측정 대기로 기록하고 그 펄스 시퀀스를 돌려줍니다.
    // 입력 전 흰 사각형 중심과 프레임 시각을 남겨야 다음 프레임에서 실제 이동량을 재고 속도를 배울 수 있다.
    nlohmann::json move_camera(const std::vector<ApproachMove>& moves, const msg::PointF& center, double stamp,
                               int target_direction, const char* steering);
    // view_input 은 지금 설정으로 plan_view_move 조건을 만듭니다.
    // 설정은 저장 즉시 반영돼야 해서 매번 settings_ 에서 다시 읽는다.
    ViewMoveInput view_input(long long probe_ms, double margin) const;
    // opening_sequence 는 시작 시퀀스에 첫 대상 쪽 시점 이동을 이어 붙이고 시작 화살표를 측정 대기로 기록합니다.
    // 첫 대상이 정해지는 즉시 프레임 왕복 없이 이동을 시작하려는 것이다. 속도를 모르면 시작 화살표로 속도만 배운다.
    nlohmann::json opening_sequence(const nlohmann::json& start);
    // fuse 는 색상 식별 모드에서 관측 하나의 단서로 시야 중심을 정합니다(tracker 갱신).
    // 흰 사각형이 없는 프레임도 테두리·이동량으로 판단을 이어 가려고 둔다.
    std::optional<CameraFix> fuse(const Observation& observation);
    // color_attack 은 색상 식별 모드에서 지금 대상의 시점 이동·조준 공격을 정합니다(next_sequence 6) 이후).
    // 대상 연관·조준 계산·이동 시간 표 사용과 학습이 HP바 모드와 달라 따로 둔다. HP바 모드 경로는 바꾸지 않는다.
    std::optional<nlohmann::json> color_attack(const std::optional<msg::ColorScene>& color, const CameraFix& fix,
                                               double captured_after, double now, bool mouse_ready, bool keys_ready,
                                               int target_direction, const nlohmann::json& inputs);
    // color_move 는 색상 식별 모드의 시점 이동 하나를 보냅니다(추가 이동 상한을 넘으면 퇴각).
    // 대상이 끝내 보이지 않을 때 6초 정체를 기다리지 않고, 사용자가 정한 횟수에서 멈추게 한다.
    std::optional<nlohmann::json> color_move(const std::vector<ApproachMove>& moves, const msg::PointF& center,
                                             double stamp, int target_direction, const char* steering, double now,
                                             bool mouse_ready, bool keys_ready);
    // profile_for 는 지금 배치·대상·순번의 이동 시간 표 칸입니다(표가 없거나 배우지 않았으면 nullptr).
    // 첫 이동을 표로 보낼지 미니맵 계산으로 보낼지 정하는 데 쓴다.
    const CameraProfile* profile_for(int target_direction, std::size_t order) const;
    // track_command 는 보낼 방향키 이동의 추정 이동량(누른 시간 × 학습 속도)을 시야 추적기에 알립니다(속도를 모르면 '모름').
    // 배경 이동량을 못 재는 동안에도 마지막 확인 위치에서 얼마나 옮겼는지 추정하려고 둔다.
    void track_command(const std::vector<ApproachMove>& moves);
    const CameraProfiles* profiles_ = nullptr;
    const BattleInputs& settings_;  // (언어/문법 설명) 참조 멤버: 생성자에서 한 번 묶이면 다른 객체로 바꿀 수 없다. 이 때문에 BattleCamera 는 복사 대입이 불가능하다.
    std::optional<std::int64_t> input_id_;
    std::optional<msg::SequenceResult> input_result_;
};

}  // namespace pi::decide
