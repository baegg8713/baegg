// 판단 계층의 버스 연결부입니다: 상태·판독·HID 결과·UI 명령을 받아 부품(Hunter·BattleCamera·보정·영상 정책)을 진행시키고 입력을 낸다.
// 원본: legacy/pi_app/decision.py(DecisionRuntime) 와 ui.py 의 poll/refresh 중 판단에 해당하는 부분.
// 부품은 버스를 모르는 순수 클래스이고, 이 클래스만 버스에 붙는다. handler 는 엔진 스레드에서만 불리므로 락이 없다.
#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "bus/bus.hpp"
#include "decide/battle_camera.hpp"
#include "decide/battle_inputs.hpp"
#include "decide/corner_calibration.hpp"
#include "decide/hunter.hpp"
#include "decide/input_arbiter.hpp"
#include "decide/random.hpp"
#include "decide/screen_mapping.hpp"
#include "decide/status_view.hpp"
#include "decide/trace_recorder.hpp"
#include "decide/video_policy.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

namespace pi::decide {

// DecisionEngine 은 판단 계층 전체를 버스에 붙이는 객체입니다(Python DecisionRuntime).
// 입력 제출 경로를 이 객체 하나로 모아, 수동·사냥·전투 입력이 한 번에 하나만 실행되게 한다.
// 생성자에서 구독을 모두 등록하므로 bus 보다 먼저 사라지면 안 된다.
class DecisionEngine {
public:
    // DecisionEngine 은 버스에 구독을 등록하고 기본 설정으로 시작합니다(설정은 ConfigLoaded 로 받는다).
    // random 은 클릭 간격·포만감 추첨용이고, 테스트가 고정 값을 넣을 수 있게 주입받는다(null 이면 MersenneRandom).
    DecisionEngine(bus::Bus& bus, std::shared_ptr<Random> random);
    DecisionEngine(const DecisionEngine&) = delete;
    DecisionEngine& operator=(const DecisionEngine&) = delete;

    // 아래 접근자는 테스트·진단용입니다(다른 계층은 버스로만 상태를 본다).
    // 부품 상태를 직접 확인해야 하는 단위 테스트(전투 계획·사냥 기준)를 위해 둔다.
    Hunter& hunter() { return hunter_; }
    BattleCamera* battle_camera() { return battle_camera_.get(); }
    ScreenMapping& mapping() { return mapping_; }
    CornerCalibration& corner() { return corner_; }
    BattleInputs& battle_inputs() { return battle_inputs_; }
    bool rejection_paused() const { return rejection_paused_; }
    const std::optional<std::int64_t>& rejection_recording() const { return rejection_recording_; }
    double rejection_record_until() const { return rejection_record_until_; }
    const msg::FramePolicy& frame_policy() const { return video_.current(); }
    const std::optional<std::string>& pattern() const { return pattern_; }

private:
    // EnginePort 는 Hunter 가 쓰는 InputPort 구현입니다(검증 뒤 SubmitSequence·CancelSequence 발행).
    class EnginePort : public InputPort {
    public:
        explicit EnginePort(DecisionEngine& engine) : engine_(engine) {}
        std::int64_t submit(msg::InputOwner owner, const nlohmann::json& steps, bool jitter) override;
        void cancel() override;

    private:
        DecisionEngine& engine_;
    };

    // BattleSubmission 은 전투 입력 하나의 진단 연결 정보입니다(Python record_result 클로저의 directory·input_id).
    struct BattleSubmission {
        std::optional<std::uint64_t> trace_id;
        int input_id = 0;
    };

    // Deferred 는 상태 반영 뒤(같은 패킷의 StateChanged 를 받은 뒤)에 처리할 사건입니다.
    // Python apply_record 는 state.apply 뒤의 상태로 거절·종료를 처리했으므로 순서를 맞추려고 미룬다.
    using Deferred = std::variant<msg::BattleRejected, msg::RejectionNoticeSeen, msg::BattleEnded>;

    // on_* 는 구독한 메시지마다 하나씩 있는 버스 handler 입니다(엔진 스레드에서만 불린다).
    // 메시지를 받는 곳을 한 묶음으로 두어 이 계층이 무엇에 의존하는지 한눈에 보이게 한다.
    void on_tick(const msg::Tick& tick);
    void on_state_changed(const msg::StateChanged& message);
    void on_character_or_map_changed(const msg::CharacterOrMapChanged& message);
    void on_frame_reading(const msg::FrameReading& reading);
    void on_feed_status(const msg::FeedStatus& status);
    void on_sequence_finished(const msg::SequenceFinished& finished);
    void on_hid_status(const msg::HidStatus& status);
    void on_config_loaded(const msg::ConfigLoaded& config);
    void on_shutdown();
    void on_stop_capture();

    // 아래는 Python DecisionRuntime·ui 의 같은 이름 메서드를 옮긴 판단 흐름입니다(명령은 실패하면 DecisionError).
    // 이름을 맞춰 두어 Python 판과 나란히 놓고 동작을 대조할 수 있게 한다.
    void flush_deferred();
    void handle_rejected(const msg::BattleRejected& message);
    void handle_rejection_notice(const msg::RejectionNoticeSeen& message);
    void handle_battle_ended(const msg::BattleEnded& message);
    void advance();
    void advance_video();
    void update_battle_camera(const BattleKey& battle_key);
    void stop_inputs();
    void stop_inputs_from_ui();
    void cancel_corner();
    void run_sequence(const nlohmann::json& steps, bool battle);
    void start_hunting(int min_satiety);
    void start_corner();
    void finish_corner();
    void apply_corner();
    void set_click_offset(double offset);
    void reset_mapping();
    void preview_target(std::uint16_t ident);
    void save_mapping();
    void save_corner_records();
    void publish_view();
    void log(const std::string& text);

    // 아래는 지금 전투 키·배치 문구·관측 변환·시각을 꺼내는 도움 함수입니다.
    // 같은 계산(전투 키, Tick 시각)을 여러 handler 가 쓰므로 한 곳에 둔다.
    BattleKey battle_key() const;
    const std::optional<std::string>& current_pattern();
    std::optional<Observation> observation_of(const msg::FrameReading& frame) const;
    std::string pattern_text() const;
    double now_wall() const { return tick_.now_wall; }
    double now_mono() const { return tick_.now_mono; }

    // reply 는 명령 하나를 실행하고 결과를 CommandReply 로 돌려줍니다.
    // Python 이 ValueError 문구로 오류 창을 띄우던 것을 같은 문구의 ok=false 로 바꾼다.
    template <class F>
    void reply(std::uint64_t request_id, F&& action);

    bus::Bus& bus_;
    std::shared_ptr<Random> random_;
    EnginePort port_;
    msg::Tick tick_;
    std::shared_ptr<const msg::StateSnapshot> snapshot_;
    ScreenMapping mapping_;
    CornerCalibration corner_;
    BattleInputs battle_inputs_;
    Hunter hunter_;
    InputArbiter arbiter_;
    VideoPolicy video_;
    BattleTraceRecorder trace_;
    std::unique_ptr<BattleCamera> battle_camera_;
    std::map<std::int64_t, BattleSubmission> battle_submissions_;
    std::vector<Deferred> deferred_;

    HidReadiness ble_;
    std::optional<int> ble_io_cpu_;
    bool closing_ = false;
    bool rejection_paused_ = false;
    std::optional<BattleKey> battle_handled_;
    std::optional<std::int64_t> rejection_recording_;
    double rejection_record_until_ = 0;
    std::optional<std::string> pattern_;
    BattleKey pattern_key_;

    std::string video_mode_ = "자동";
    int shot_ = 0;
    std::optional<msg::FrameReading> latest_;
    std::deque<msg::FrameReading> pending_frames_;
    std::string feed_status_ = "노트북 연결 대기";
    std::uint64_t feed_connection_ = 0;   // 화면 adapter 가 알려 준 가장 최근 연결 세대
    std::string battle_feed_status_;

    std::string battle_detail_ = "전투 패턴 대기";
    std::optional<std::pair<BattleKey, std::string>> battle_wait_;
    double battle_wait_since_ = 0;

    Display shown_;
    int rate_ = 0;
    std::optional<std::string> last_stage_;
    std::optional<double> last_view_mono_;
    std::string hunting_reason_ = "좌표 보정 후 자동 우클릭을 켜세요.";
    std::string corner_message_ = "저장된 이동 기록 0개";
};

}  // namespace pi::decide
