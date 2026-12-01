/*
 * [파일 개요: decide/hunter.hpp]
 * (앱으로서 설명) 이 앱의 대표 기능인 "일반 필드 자동 사냥"의 두뇌입니다. 판단 엔진(DecisionEngine)이 Tick(10ms)마다
 *   Hunter::tick 을 부르고, Hunter 는 상태 스냅숏을 보고 HID 입력을 최대 한 건 제출합니다. 우선순위:
 *   (1) 5분간 전투가 없으면 정체 복구(Esc → 2초 → Esc → 250ms → 포만감 시퀀스)
 *   (2) 포만감이 낮으면 확률 추첨 후 포만감 회복 시퀀스(포만감.json)
 *   (3) 전투모드 준비: 전투모드 패킷이 안 오면 A(3초 간격), 확인되면 F 한 번
 *   (4) 가장 가까운 같은 유형 몬스터를 우클릭(0.9~1.1초 간격) → 서버가 전투로 전환 → 전투는 BattleCamera 담당.
 * (개발지식을 위한 설명) (1) 의존성 주입: InputPort(입력 통로)와 Random(난수)을 생성자로 받아 버스·HID·실제 난수 없이
 *   테스트합니다. (2) 비동기 결과 처리: 제출 → id 를 받아 둠(future_id_) → HID 가 끝나면 deliver 로 결과 도착
 *   → 다음 tick 에서 결과를 "거두어" 후속 상태를 바꿉니다(Python Future 를 흉내 낸 단순 상태 머신).
 *   (3) 시계 두 개: now(epoch 초, 패킷 시각과 비교)와 monotonic(steady 초, 시스템 시계 변경에 영향받지 않는 간격 측정).
 * (언어/문법 설명) 참조 멤버(InputPort& port_), 중첩 enum class, optional 멤버를 많이 씁니다.
 */
// 일반 필드 자동 사냥 정책입니다: 전투모드 준비, 포만감 회복, 5분 정체 복구, 가장 가까운 몬스터 우클릭.
// 원본: legacy/pi_app/hunting.py(Hunter). 버스를 모르고 InputPort 로만 입력을 낸다.
// 시간: now 는 epoch 초(패킷 시각과 비교), monotonic 은 steady 초(간격·타이머).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/input_settings.hpp"
#include "decide/input_port.hpp"  // (개발지식을 위한 설명) input_port.hpp: Hunter 가 아는 유일한 "밖" - 제출/취소 함수만 있는 추상 통로.
#include "decide/random.hpp"
#include "messages/frame.hpp"
#include "decide/screen_mapping.hpp"
#include "decide/targeting.hpp"
#include "messages/hid.hpp"
#include "messages/state.hpp"

namespace pi::decide {

// kFieldIdleSeconds 는 일반 필드에서 전투 없이 이 시간(초, 5분)이 지나면 복구 시퀀스를 실행하는 기준입니다.
// 사냥이 어떤 이유로든 막혔을 때 사람 개입 없이 다시 움직이게 하려는 장치다.
inline constexpr double kFieldIdleSeconds = 300;
// kModeRetrySeconds 는 전투모드 패킷을 받기 전 A 키를 다시 누르는 최소 간격(초)입니다.
// A 는 전투모드를 켜고 끄는 키로 보여, 패킷 확인 전에 연타하면 켰다 껐다를 반복할 수 있다.
inline constexpr double kModeRetrySeconds = 3;
// kClickIntervalSeconds·kClickJitterSeconds 는 자동 우클릭 제출 간격의 평균과 ± 폭(초)입니다.
// 0.9~1.1초에서 매번 균등 추첨한다(사용자 요청). 고정 주기를 피하면서 전투 진입이 서버에 반영될 시간을 넉넉히 준다.
inline constexpr double kClickIntervalSeconds = 1.0;
inline constexpr double kClickJitterSeconds = .1;

// kPortraitDarkRatio 는 초상화 밝기가 기준값의 이 비율 아래로 떨어지면 사망으로 보는 값입니다.
// 죽은 캐릭터의 초상화는 기준의 0.52~0.66배로 어두워지고(F_image 12칸), 산 초상화는 1배 근처라 그 사이로 정했다.
inline constexpr double kPortraitDarkRatio = .8;
// kPortraitMinBaseline 은 기준으로 쓸 수 있는 최소 밝기(0~255)입니다. 기준이 이보다 낮은 칸은 판정하지 않습니다.
// 원래 아주 어두운 초상화는 잡음만으로 비율이 크게 흔들려 오진하기 쉽다(F_image 에서 가장 어두운 칸 118).
inline constexpr double kPortraitMinBaseline = 30;
// kPortraitSettleSeconds 는 포만감 시퀀스가 끝난 뒤 초상화를 읽기 전까지 기다리는 시간(초)입니다.
// 포만감 시퀀스가 죽은 캐릭터를 살려도 초상화가 밝아지기까지 짧은 시간이 걸려, 바로 읽으면 어두운 초상화를 기준으로 삼을 수 있다.
inline constexpr double kPortraitSettleSeconds = 1.0;
// A·F·5분 복구 앞부분·본캐 사망 회복 앞부분·우클릭 형태는 입력 설정(common::InputSettings)에서 읽는다.
// 기본값과 그 이유는 common/input_settings.cpp 의 default_input_steps 에 있다.

// notification_sequence 는 거절 14 공지 입력 시퀀스입니다(결과.txt 의 첫 줄을 채팅창에 입력).
// 공지 문구는 외부 후처리(stprocess.py)가 매번 새로 만들어, 실행할 때마다 파일을 다시 읽는다.
nlohmann::json notification_sequence();

// darkened_portraits 는 기준값(모두 살아 있을 때)보다 밝기가 크게 떨어진 칸 번호를 돌려줍니다(0 이 본캐).
// 초상화마다 원래 밝기가 달라 고정 문턱으로는 어두운 그림을 죽음으로 오진하므로, 칸마다 자기 기준과 비교한다.
// 기준이 없거나 낮은 칸, 지금 보이지 않는 칸은 판정하지 않는다.
std::vector<int> darkened_portraits(const msg::PortraitReading& baseline, const msg::PortraitReading& current);

/*
 * (앱으로서 설명) "같은 캐릭터인가"를 판단하는 키. 캡처를 다시 시작하거나(재연결), 다른 세션·다른 캐릭터로 바뀌면
 *   이전 캐릭터에서 쌓은 유형 기준·타이머를 버려야 합니다.
 * (개발지식을 위한 설명) 세대 번호(capture_epoch)를 키에 넣어 "이전 캡처의 늦은 결과"를 구별하는 것이 이 앱 전반의 패턴입니다.
 */
// CharacterKey 는 사냥 상태를 이어 쓸 수 있는 캐릭터 단위입니다(Python (state, session, player)).
// 다른 캐릭터·세션·캡처의 유형 기준과 타이머를 이어 쓰지 않으려고 비교한다.
struct CharacterKey {
    std::uint64_t capture_epoch = 0;
    std::optional<std::int64_t> session;
    std::optional<std::uint16_t> player;
    bool operator==(const CharacterKey&) const = default;
};

/*
 * (앱으로서 설명) 진행 중인 제출이 우클릭이 아닌 "준비·회복" 입력일 때 그 종류. Mode=A(전투모드 토글), Prepare=F,
 *   Feed=포만감 회복, Recovery=5분 정체 복구. 결과를 거둘 때 종류별 후속 처리(예: F 성공이면 prepared_epoch 기록)를 합니다.
 * (언어/문법 설명) struct 안에 enum class Kind 를 정의하면서 동시에 멤버 kind 를 선언하고 기본값 Kind::Mode 를 준 형태입니다.
 */
// FieldAction 은 진행 중 제출의 종류입니다(Python field_action, 우클릭이면 None).
// 결과를 거둘 때 종류에 따라 전투모드 준비 완료·포만감 처리 같은 후속 상태를 바꾼다.
struct FieldAction {
    enum class Kind { Mode, Prepare, Feed, Recovery, PortraitRecovery, BaselineFeed } kind = Kind::Mode;
    int epoch = 0;   // Prepare 일 때 F 를 보낸 전투모드 epoch
};

/*
 * (앱으로서 설명) 필드 자동 사냥의 상태 기계. 주요 상태:
 *   enabled(사용자가 자동 우클릭을 켰는지), future_id_/future_result_(진행 중 제출과 그 결과),
 *   target_id/target_type(지금 우클릭 중인 몬스터), last_clicked_type(유형 기준: 처음 누른 몬스터와 같은 종류만 노림),
 *   field_idle_since(5분 정체 타이머), prepared_epoch(F 를 보낸 전투모드 세대), satiety_chance(이미 추첨한 포만감 구간),
 *   reason(지금 무엇을 기다리는지 - UI 에 표시).
 * (개발지식을 위한 설명) "한 번에 하나만": HID 는 시퀀스를 하나씩만 실행하므로(busy) Hunter 도 제출 하나만 추적합니다.
 *   큐를 만들지 않아 오래된 입력이 늦게 실행되는 일이 없습니다(실시간 제어에서 중요한 설계).
 * (언어/문법 설명) 대부분 상태가 public 데이터 멤버라 엔진·테스트가 직접 읽고 설정합니다. 주입받은 의존성은 private 참조입니다.
 */
// Hunter 는 일반 필드 자동 입력의 상태(진행 중 제출, 대상, 유형 기준, 타이머)를 들고 틱마다 다음 행동을 정합니다.
// HID 는 한 번에 시퀀스 하나만 받으므로 제출 하나로 진행 중 입력을 추적하고, 끝난 결과를 보고 다음 판단을 한다.
class Hunter {
public:
    // Hunter 는 입력 통로와 난수 원천을 받아 꺼진 상태로 시작합니다.
    // 버스·HID 를 모르고 통로로만 입력을 내야 엔진 없이 테스트할 수 있어 둘 다 주입받는다.
    // inputs 는 입력 설정(엔진이 소유)이고, 시퀀스를 낼 때마다 읽어 UI 에서 바꾼 값이 다음 입력부터 반영된다.
    Hunter(InputPort& port, Random& random, const common::InputSettings& inputs);  // (언어/문법 설명) 참조 인자: 호출자가 가진 객체를 빌려 쓴다. Hunter 보다 그 객체들이 오래 살아야 한다(엔진이 보장).

    // tick 은 지난 제출 결과를 거두고 필드 조건을 확인한 뒤 필요한 입력 하나를 제출합니다.
    // 한 틱에 최대 한 건만 제출하고, 우선순위는 5분 복구 → 포만감 → 전투모드 준비 → 우클릭이다.
    // 반환은 로그로 남길 문구(없으면 비어 있음)이고, 지금 대기 사유는 항상 reason 에 남는다. 오류는 예외(호출자가 입력을 멈춘다).
    std::optional<std::string> tick(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                    const HidReadiness& status, double now, double monotonic);

    // stop 은 자동 사냥을 끄고 진행 중인 시퀀스를 취소합니다.
    // 결과는 비우지 않는다: 다음 tick 이 완료를 거둬야 수동 시퀀스가 "자동 입력 중단 완료"를 확인할 수 있다.
    void activate(double now);
    void stop();

    // deliver 는 제출 결과를 받습니다(제출 id 가 지금 것이 아니면 무시하고 false).
    // Python Future 완료에 해당하며, 결과는 다음 tick 이 거둔다.
    bool deliver(std::int64_t id, const msg::SequenceResult& result);

    // has_future 는 거두지 않은 제출이 있는지(Python future is not None), running 은 아직 끝나지 않았는지입니다.
    // 수동 시퀀스·전투 입력이 겹치지 않게 다른 부품이 확인한다.
    bool has_future() const { return future_id_.has_value(); }
    bool running() const { return future_id_.has_value() && !future_result_.has_value(); }  // (언어/문법 설명) && 로 두 조건 결합: 제출 id 는 있지만 결과는 아직 없음 = 실행 중.
    std::optional<std::int64_t> future_id() const { return future_id_; }

    // excluded_type 은 유형 서명이 지금 우클릭 기준과 맞지 않으면 그 사유를, 맞으면 비어 있음을 돌려줍니다.
    // 첫 우클릭(또는 최근 전투 상대)과 같은 유형만 노려 사냥 대상이 번지지 않게 한다. 객체 목록 판정에도 쓴다.
    std::optional<std::string> excluded_type(const std::optional<MonsterType>& signature) const;

    // satiety_sequence 는 포만감 회복 시퀀스(포만감.json)를 검증해 돌려줍니다. 없거나 틀리면 예외.
    // 사용자가 편집기로 바꾼 파일을 다음 사용부터 반영하려고 ConfigLoaded 로 받은 최신 내용을 쓴다.
    nlohmann::json satiety_sequence() const;

    // request_portraits 는 다음 틱부터 초상화를 다시 확인하게 합니다(now 이후에 요청한 프레임만 쓴다).
    // 전투 종료·캐릭터 변경처럼 누가 죽었을 수 있는 시점마다 엔진이 부른다.
    void request_portraits(double now);
    // reset_portrait_baseline 은 초상화 기준값을 버려, 다음 확인이 포만감 시퀀스 → 기준 저장부터 다시 하게 합니다.
    // 접속·캐릭터 변경·자동 사냥 시작처럼 부대 구성이나 생사를 모르는 시점에는 이전 기준과 비교할 수 없다.
    void reset_portrait_baseline();
    // awaiting_portraits 는 지금 초상화 프레임이 필요한지 돌려줍니다.
    // 엔진이 이 값으로 초상화 판독 모드를 켜고, 받은 판독을 hunter 에 넘길지 정한다.
    bool awaiting_portraits(double now) const;
    bool checking_portraits = false;
    bool toggled_portraits = false;
    double portraits_after = 0;
    std::optional<msg::PortraitReading> portraits;
    std::optional<msg::PortraitReading> portrait_baseline;   // 모두 살아 있을 때 읽은 칸별 밝기
    bool baseline_fed = false;                                // 기준을 읽기 전 포만감 시퀀스를 마쳤는지
    bool enabled = false;
    double next_click = 0;              // 다음 우클릭을 제출할 수 있는 monotonic
    double next_candidate_log = 0;      // 후보 없음 사유를 다시 로그로 남길 monotonic(2초 간격)
    std::optional<CharacterKey> future_character;
    std::optional<std::uint16_t> target_id;   // 진행 중 우클릭의 대상(우클릭이 아니면 비어 있음)
    std::optional<MonsterType> target_type;
    std::optional<MonsterType> last_clicked_type;   // 이후 우클릭을 제한하는 유형 기준
    std::optional<int> last_confirmed_battle;
    std::optional<double> field_idle_since;   // 마지막 전투 이후 필드에 머문 시작 monotonic
    std::optional<int> observed_battle;
    int min_satiety = 0;                      // 0 이면 최소 포만감 검사를 끈다
    std::optional<FieldAction> field_action;
    std::optional<CharacterKey> field_character;
    double mode_next = 0;                     // A 를 다시 보낼 수 있는 monotonic
    double mode_setup_after = 0;              // A 뒤 F 를 보내기 전 기다리는 monotonic
    std::optional<int> prepared_epoch;        // F 를 보낸 전투모드 epoch
    double satiety_chance = 0;                // 이미 추첨한 포만감 구간의 확률
    std::string reason = "자동 사냥 꺼짐";

    // satiety_file 은 ConfigLoaded(SatietySequence) 로 받은 포만감.json 내용입니다(없으면 비어 있음).
    // satiety_error 는 읽기 실패 사유(파일 없음 등)이고, 시퀀스가 필요할 때 이 문구로 실패한다.
    std::optional<nlohmann::json> satiety_file;
    std::string satiety_error = "[Errno 2] No such file or directory: '포만감.json'";  // (앱으로서 설명) 기본값이 "파일 없음" 오류 문구: 설정을 받기 전에는 포만감 시퀀스를 쓸 수 없다.

private:
    // submit_field·prepare_field·recover_satiety 는 Python 같은 이름의 메서드입니다(우클릭이 아닌 준비·회복 입력).
    // 결과를 거둘 때 종류(FieldAction)에 따라 후속 상태를 바꾸므로 제출과 종류 기록을 한 곳에서 한다.
    std::string submit_field(common::InputKind kind, const nlohmann::json& sequence, FieldAction action,
                             const std::string& text);
    std::optional<std::string> prepare_field(const msg::StateSnapshot& state, const HidReadiness& status,
                                             double monotonic);
    std::optional<std::string> recover_satiety(const std::optional<int>& satiety, const HidReadiness& status);

    InputPort& port_;  // (언어/문법 설명) 참조 멤버(T&): 생성 때 한 번 묶이면 다른 객체로 바꿀 수 없고 null 이 될 수 없다. 반드시 초기화 리스트에서 초기화.
    Random& random_;
    const common::InputSettings& inputs_;
    std::optional<std::int64_t> future_id_;
    std::optional<msg::SequenceResult> future_result_;
};

}  // namespace pi::decide
