/*
 * [파일 개요] src/decide/decision_engine.hpp
 * (앱으로서 설명) DecisionEngine 은 Pi 앱의 "두뇌"다. 판단 계층에서 버스에 붙는 유일한 클래스이고, 다음을 받아서 다음을 낸다.
 *   받는 것: Tick(10ms 시계), StateChanged(패킷으로 갱신된 게임 상태 스냅숏), FrameReading(노트북 화면 판독),
 *            SequenceFinished·HidStatus(블루투스 HID 결과·상태), ConfigLoaded(저장된 설정), UI 명령(사냥 시작·보정·시퀀스 실행 등).
 *   내는 것: SubmitSequence·CancelSequence(HID 입력), FramePolicy·RequestReasonFrame(화면 요청 조건), SaveConfig·Trace*(저장),
 *            UiView(10Hz 화면 갱신), CommandReply(명령 결과), LogLine(로그), AcknowledgeRejection(상태 계층에 거절 해제).
 *   안에 들고 있는 부품: Hunter(필드 자동 사냥), BattleCamera(전투 진행), CornerCalibration·ScreenMapping(게임 좌표→화면 좌표 보정),
 *            VideoPolicy(화면 요청 속도), InputArbiter(입력 소유권), BattleTraceRecorder(전투 진단 기록).
 * (개발지식을 위한 설명) Facade + 이벤트 루프 핸들러 구조. 외부(버스)와의 연결은 이 클래스가 전부 맡고,
 *   판단 규칙은 버스를 모르는 부품에 나눠 둔다(테스트 용이성, 관심사 분리).
 *   모든 handler 가 엔진 스레드 하나에서 실행되므로 멤버에 락이 없다(단일 스레드 액터 모델과 비슷).
 */
// 판단 계층의 버스 연결부입니다: 상태·판독·HID 결과·UI 명령을 받아 부품(Hunter·BattleCamera·보정·영상 정책)을 진행시키고 입력을 낸다.
// 원본: legacy/pi_app/decision.py(DecisionRuntime) 와 ui.py 의 poll/refresh 중 판단에 해당하는 부분.
// 부품은 버스를 모르는 순수 클래스이고, 이 클래스만 버스에 붙는다. handler 는 엔진 스레드에서만 불리므로 락이 없다.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>  // (언어/문법 설명) <variant>: std::variant(여러 타입 중 하나를 담는 타입 안전한 공용체).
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
/*
 * (앱으로서 설명) 앱 조립 지점(src/app/app.cpp)이 bus 와 Random 을 넘겨 하나 만든다. 생성자에서 필요한 메시지를 모두 subscribe 한다.
 * (개발지식을 위한 설명) 의존성 주입(DI): 난수 원천(Random)을 밖에서 받아, 테스트는 고정된 값으로 결정적(deterministic)으로 돌린다.
 * (언어/문법 설명) 복사 생성자·복사 대입을 = delete 로 막았다. 버스에 this 를 캡처한 handler 를 등록하므로 복사본이 생기면 안 된다.
 */
class DecisionEngine {
public:
    // DecisionEngine 은 버스에 구독을 등록하고 기본 설정으로 시작합니다(설정은 ConfigLoaded 로 받는다).
    // random 은 클릭 간격·포만감 추첨용이고, 테스트가 고정 값을 넣을 수 있게 주입받는다(null 이면 MersenneRandom).
    DecisionEngine(bus::Bus& bus, std::shared_ptr<Random> random);  // (언어/문법 설명) bus::Bus& 는 참조(소유하지 않음), std::shared_ptr<Random> 은 공유 소유 스마트 포인터(참조 카운트로 수명 관리).
    DecisionEngine(const DecisionEngine&) = delete;
    using SequenceLoader = std::function<nlohmann::json()>;
    void configure_reconnect(double seconds, SequenceLoader first, SequenceLoader second,
                             std::vector<std::string> command);
    DecisionEngine& operator=(const DecisionEngine&) = delete;

    // 아래 접근자는 테스트·진단용입니다(다른 계층은 버스로만 상태를 본다).
    // 부품 상태를 직접 확인해야 하는 단위 테스트(전투 계획·사냥 기준)를 위해 둔다.
    Hunter& hunter() { return hunter_; }
    BattleCamera* battle_camera() { return battle_camera_.get(); }  // (언어/문법 설명) unique_ptr::get(): 소유권은 그대로 두고 원시 포인터만 꺼낸다(전투가 없으면 nullptr).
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
    /*
     * (앱으로서 설명) EnginePort 는 Hunter 에게 넘기는 InputPort 구현이다. Hunter 가 submit 하면 검증 후 SubmitSequence 를 버스에 발행한다.
     * (개발지식을 위한 설명) 어댑터 패턴: 추상 포트(InputPort)를 엔진의 내부 기능에 연결한다. 이 덕분에 Hunter 는 버스를 모른다.
     * (언어/문법 설명) 중첩 클래스(nested class)는 바깥 클래스의 private 멤버에 접근할 수 있다.
     *   explicit 생성자는 DecisionEngine 에서 EnginePort 로의 암시적 변환을 막는다. override 는 부모의 가상 함수를 재정의함을 컴파일러가 검사하게 한다.
     */
    class EnginePort : public InputPort {
    public:
        explicit EnginePort(DecisionEngine& engine) : engine_(engine) {}
        std::int64_t submit(msg::InputOwner owner, const nlohmann::json& steps, bool jitter) override;
        void cancel() override;

    private:
        DecisionEngine& engine_;
    };

    // BattleSubmission 은 전투 입력 하나의 진단 연결 정보입니다(Python record_result 클로저의 directory·input_id).
    // (앱으로서 설명) 전투 입력 제출 id → (진단 기록 id, 전투 안 입력 번호). 결과가 오면 어느 전투 진단 폴더의 몇 번째 입력인지 찾아 기록한다.
    struct BattleSubmission {
        std::optional<std::uint64_t> trace_id;
        int input_id = 0;
    };

    // Deferred 는 상태 반영 뒤(같은 패킷의 StateChanged 를 받은 뒤)에 처리할 사건입니다.
    // Python apply_record 는 state.apply 뒤의 상태로 거절·종료를 처리했으므로 순서를 맞추려고 미룬다.
    /*
     * (앱으로서 설명) 상태 계층은 "전투 거절·거절 공지·전투 종료" 사건을 같은 패킷의 StateChanged 보다 먼저 보낸다.
     *   엔진은 이것들을 deferred_ 에 모았다가 다음 StateChanged(또는 Tick)에서 "패킷 반영 뒤 상태"로 처리한다(flush_deferred).
     * (개발지식을 위한 설명) 지연 처리(deferred processing): 사건과 상태 갱신의 순서를 맞추려고 처리 시점을 늦춘다.
     * (언어/문법 설명) std::variant<A,B,C>: 셋 중 하나의 값을 담는다. std::visit 나 std::get_if 로 실제 타입별로 꺼낸다.
     */
    using Deferred = std::variant<msg::BattleRejected, msg::RejectionNoticeSeen, msg::BattleEnded>;

    // on_* 는 구독한 메시지마다 하나씩 있는 버스 handler 입니다(엔진 스레드에서만 불린다).
    // 메시지를 받는 곳을 한 묶음으로 두어 이 계층이 무엇에 의존하는지 한눈에 보이게 한다.
    // (개발지식을 위한 설명) 메시지 handler 목록. 생성자에서 bus.subscribe<메시지>(람다 → on_xxx) 로 연결된다. 이 목록이 곧 판단 계층의 입력 계약이다.
    void on_tick(const msg::Tick& tick);
    void on_state_changed(const msg::StateChanged& message);
    void on_character_or_map_changed(const msg::CharacterOrMapChanged& message);
    void on_frame_reading(const msg::FrameReading& reading);
    void on_feed_status(const msg::FeedStatus& status);
    void on_sequence_finished(const msg::SequenceFinished& finished);
    void on_reason_frame_processed(const msg::ReasonFrameProcessed& result);
    void on_hid_status(const msg::HidStatus& status);
    void on_config_loaded(const msg::ConfigLoaded& config);
    void on_shutdown();
    void on_stop_capture();

    // 아래는 Python DecisionRuntime·ui 의 같은 이름 메서드를 옮긴 판단 흐름입니다(명령은 실패하면 DecisionError).
    // 이름을 맞춰 두어 Python 판과 나란히 놓고 동작을 대조할 수 있게 한다.
    /*
     * (앱으로서 설명) 핵심 흐름 함수 요약:
     *   on_tick() 이 매 10ms 마다 flush_deferred → advance → advance_video 순서로 부른다.
     *   advance(): 좌표 보정 진행, 끝난 전투의 남은 입력 취소, 수동 시퀀스 결과 거두기, manual 칸이 비었으면 Hunter::tick(필드 사냥).
     *   advance_video(): 영상 요청 정책(VideoPolicy) 갱신 → 필요하면 BattleCamera 생성 → 모인 프레임 판독으로 배치 확정·부대 추적
     *     → 전투 중이면 update_battle_camera().
     *   update_battle_camera(): 감시(16초·정체) 취소, BLE·사망 확인 뒤 BattleCamera::next_sequence 결과를 run_sequence(battle=true)로 제출한다.
     *   handle_rejected(): 거절 14 → 입력 정지 → 1초 뒤 커서 이동 → 사진·후처리 → 공지 → 자동 사냥 복원.
     *   run_sequence()/start_hunting()/start_corner() 등: UI 명령 처리. 실패는 DecisionError → CommandReply(ok=false).
     */
    void flush_deferred();
    void handle_rejected(const msg::BattleRejected& message);
    void handle_rejection_notice(const msg::RejectionNoticeSeen& message);
    void handle_battle_ended(const msg::BattleEnded& message);
    void advance_rejection_workflow();
    void finish_rejection_workflow(const std::string& result);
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
    /*
     * (앱으로서 설명) UI 명령(request_id 를 가진 메시지)을 처리할 때 공통 틀: action 을 실행하고, 성공이면 ok=true,
     *   예외가 나면 그 what() 문구로 ok=false 를 CommandReply 로 보낸다(std::exception 전체를 잡는다). action 이 돌려준 문자열은 message 가 된다.
     * (언어/문법 설명) 템플릿 멤버 함수 + 전달 참조(F&& action): 어떤 호출 가능 객체(람다)든 받는다. 정의는 .cpp 에 있어 그 파일 안에서만 쓴다.
     */
    template <class F>
    void reply(std::uint64_t request_id, F&& action);

    /*
     * (앱으로서 설명) 아래는 엔진의 상태 멤버다. 주요 의미:
     *   snapshot_(최근 상태 스냅숏), tick_(최근 Tick 시각), battle_camera_(지금 전투, 없으면 null), deferred_(미룬 사건),
     *   ble_(HID 준비 상태), closing_(종료 중), rejection_paused_(거절 14 로 모든 입력 차단), battle_handled_(사용자가 멈춘 전투 — 자동 입력 재부착 금지),
     *   latest_·pending_frames_(최근 화면 판독), shown_·rate_(UI 표시 단계와 요청 FPS), video_mode_("자동"/"20 FPS"/"사진 한 장"/"무시").
     * (언어/문법 설명) 멤버는 선언 순서대로 생성된다. port_ 가 *this 를 참조하고 hunter_ 가 port_ 를 쓰므로 이 순서가 중요하다.
     *   std::unique_ptr<BattleCamera>: 단독 소유 포인터. 전투가 끝나면 reset() 으로 지우고 새 전투에 새로 만든다.
     *   std::shared_ptr<const StateSnapshot>: 상태 계층이 만든 불변 스냅숏을 복사 없이 공유한다.
     */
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
    std::map<std::int64_t, BattleSubmission> battle_submissions_;  // (언어/문법 설명) std::map: 키 순으로 정렬된 연관 컨테이너(레드블랙 트리). 제출 id 로 진단 연결 정보를 찾는다.
    std::vector<Deferred> deferred_;

    HidReadiness ble_;
    std::optional<int> ble_io_cpu_;
    bool closing_ = false;
    bool hunt_manually_stopped_ = false;
    bool mobile_manual_ = false;
    double mobile_view_until_ = 0;
    std::optional<double> battle_expected_since_;
    bool battle_delay_reported_ = false;
    bool login_hunt_pending_ = false;
    bool login_tab_pending_ = false;
    std::optional<double> login_started_;
    int normal_battles_ = 0, abnormal_battles_ = 0;
    std::optional<BattleKey> pending_retreat_;
    bool pending_retreat_normal_ = false;
    void finish_login_session();
    enum class ReconnectPhase { Idle, Logout, Photo, Script, LoginReady, Login };
    ReconnectPhase reconnect_phase_ = ReconnectPhase::Idle;
    double reconnect_interval_ = 0, reconnect_due_ = 0, photo_deadline_ = 0;
    std::int64_t reconnect_id_ = 0;
    SequenceLoader load_logout_steps_, load_login_steps_;
    std::vector<std::string> reconnect_command_;
    void advance_reconnect();
    void stop_reconnect(const std::string& reason);
    std::deque<double> reason_frame_deadlines_;
    bool rejection_paused_ = false;
    bool rejection_workflow_active_ = false;
    bool rejection_capture_move_due_ = false;
    bool rejection_postprocess_ready_ = false;
    enum class ReasonPhoto { Idle, Requested, DiscardResult };
    ReasonPhoto reason_photo_ = ReasonPhoto::Idle;
    bool resume_hunting_after_rejection_ = false;
    int rejection_min_satiety_ = 0;
    std::optional<std::int64_t> rejection_capture_move_id_;
    std::optional<std::int64_t> rejection_notification_id_;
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
