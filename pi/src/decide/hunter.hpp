// 일반 필드 자동 사냥 정책입니다: 전투모드 준비, 포만감 회복, 5분 정체 복구, 가장 가까운 몬스터 우클릭.
// 원본: legacy/pi_app/hunting.py(Hunter). 버스를 모르고 InputPort 로만 입력을 낸다.
// 시간: now 는 epoch 초(패킷 시각과 비교), monotonic 은 steady 초(간격·타이머).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "decide/input_port.hpp"
#include "decide/random.hpp"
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
// 0.70~0.80초에서 매번 균등 추첨해 고정 주기를 피한다.
inline constexpr double kClickIntervalSeconds = .75;
inline constexpr double kClickJitterSeconds = .05;

// combat_setup_sequence 는 전투모드 확인 뒤 한 번 누르는 키(F) 시퀀스입니다.
// 전투모드 확인 후 F 를 눌러야 몬스터 선택을 시작한다(README). 전투모드 epoch 마다 한 번만 보낸다.
nlohmann::json combat_setup_sequence();

// field_recovery_prefix 는 필드 정체 복구 때 포만감 시퀀스 앞에 붙이는 입력(Esc → 2초 → Esc → 250ms)입니다.
// 열린 창·메뉴가 클릭을 가로막아 사냥이 멈춘 상태를 풀려는 것으로 보인다.
nlohmann::json field_recovery_prefix();

// CharacterKey 는 사냥 상태를 이어 쓸 수 있는 캐릭터 단위입니다(Python (state, session, player)).
// 다른 캐릭터·세션·캡처의 유형 기준과 타이머를 이어 쓰지 않으려고 비교한다.
struct CharacterKey {
    std::uint64_t capture_epoch = 0;
    std::optional<std::int64_t> session;
    std::optional<std::uint16_t> player;
    bool operator==(const CharacterKey&) const = default;
};

// FieldAction 은 진행 중 제출의 종류입니다(Python field_action, 우클릭이면 None).
// 결과를 거둘 때 종류에 따라 전투모드 준비 완료·포만감 처리 같은 후속 상태를 바꾼다.
struct FieldAction {
    enum class Kind { Mode, Prepare, Feed, Recovery } kind = Kind::Mode;
    int epoch = 0;   // Prepare 일 때 F 를 보낸 전투모드 epoch
};

// Hunter 는 일반 필드 자동 입력의 상태(진행 중 제출, 대상, 유형 기준, 타이머)를 들고 틱마다 다음 행동을 정합니다.
// HID 는 한 번에 시퀀스 하나만 받으므로 제출 하나로 진행 중 입력을 추적하고, 끝난 결과를 보고 다음 판단을 한다.
class Hunter {
public:
    // Hunter 는 입력 통로와 난수 원천을 받아 꺼진 상태로 시작합니다.
    // 버스·HID 를 모르고 통로로만 입력을 내야 엔진 없이 테스트할 수 있어 둘 다 주입받는다.
    Hunter(InputPort& port, Random& random);

    // tick 은 지난 제출 결과를 거두고 필드 조건을 확인한 뒤 필요한 입력 하나를 제출합니다.
    // 한 틱에 최대 한 건만 제출하고, 우선순위는 5분 복구 → 포만감 → 전투모드 준비 → 우클릭이다.
    // 반환은 로그로 남길 문구(없으면 비어 있음)이고, 지금 대기 사유는 항상 reason 에 남는다. 오류는 예외(호출자가 입력을 멈춘다).
    std::optional<std::string> tick(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                    const HidReadiness& status, double now, double monotonic);

    // stop 은 자동 사냥을 끄고 진행 중인 시퀀스를 취소합니다.
    // 결과는 비우지 않는다: 다음 tick 이 완료를 거둬야 수동 시퀀스가 "자동 입력 중단 완료"를 확인할 수 있다.
    void stop();

    // deliver 는 제출 결과를 받습니다(제출 id 가 지금 것이 아니면 무시하고 false).
    // Python Future 완료에 해당하며, 결과는 다음 tick 이 거둔다.
    bool deliver(std::int64_t id, const msg::SequenceResult& result);

    // has_future 는 거두지 않은 제출이 있는지(Python future is not None), running 은 아직 끝나지 않았는지입니다.
    // 수동 시퀀스·전투 입력이 겹치지 않게 다른 부품이 확인한다.
    bool has_future() const { return future_id_.has_value(); }
    bool running() const { return future_id_.has_value() && !future_result_.has_value(); }
    std::optional<std::int64_t> future_id() const { return future_id_; }

    // excluded_type 은 유형 서명이 지금 우클릭 기준과 맞지 않으면 그 사유를, 맞으면 비어 있음을 돌려줍니다.
    // 첫 우클릭(또는 최근 전투 상대)과 같은 유형만 노려 사냥 대상이 번지지 않게 한다. 객체 목록 판정에도 쓴다.
    std::optional<std::string> excluded_type(const std::optional<MonsterType>& signature) const;

    // satiety_sequence 는 포만감 회복 시퀀스(포만감.json)를 검증해 돌려줍니다. 없거나 틀리면 예외.
    // 사용자가 편집기로 바꾼 파일을 다음 사용부터 반영하려고 ConfigLoaded 로 받은 최신 내용을 쓴다.
    nlohmann::json satiety_sequence() const;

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
    std::string satiety_error = "[Errno 2] No such file or directory: '포만감.json'";

private:
    // submit_field·prepare_field·recover_satiety 는 Python 같은 이름의 메서드입니다(우클릭이 아닌 준비·회복 입력).
    // 결과를 거둘 때 종류(FieldAction)에 따라 후속 상태를 바꾸므로 제출과 종류 기록을 한 곳에서 한다.
    std::string submit_field(const nlohmann::json& sequence, FieldAction action, const std::string& text);
    std::optional<std::string> prepare_field(const msg::StateSnapshot& state, const HidReadiness& status,
                                             double monotonic);
    std::optional<std::string> recover_satiety(const std::optional<int>& satiety, const HidReadiness& status);

    InputPort& port_;
    Random& random_;
    std::optional<std::int64_t> future_id_;
    std::optional<msg::SequenceResult> future_result_;
};

}  // namespace pi::decide
