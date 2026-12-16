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
#include "common/reconnect_settings.hpp"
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

// kLoginTabSettleSeconds 는 접속 후 Tab 입력이 끝난 뒤 패턴 판독을 다시 켜기까지 기다리는 시간(초)입니다.
// Tab 이 미니맵 대비를 바꾸기 전에 찍힌 프레임으로 패턴을 읽으면 못 읽거나 잘못 읽어 퇴각한다.
inline constexpr double kLoginTabSettleSeconds = 0.3;

// kPatternUnreadSeconds 는 전투 시작 미니맵을 이 시간(초) 동안 계속 못 읽으면 Tab 을 누르고, Tab 뒤에도 못 읽으면 퇴각하는 기준입니다.
// 미니맵 대비가 낮으면(Tab 꺼짐) 흰 사각형을 못 찾는다. 전투 진입 직후 화면 전환 중의 몇 장 때문에 Tab 을 누르지 않도록 여유를 둔다.
inline constexpr double kPatternUnreadSeconds = 1.5;

// kPendingInputMaxSeconds 는 선점 입력이 앞 입력의 취소를 기다릴 수 있는 최대 시간(초)입니다.
// 취소는 보통 수십 ms 안에 끝난다. 그보다 오래 걸려 화면이 바뀐 뒤 늦게 실행되는 일이 없게 넘으면 버리고 다시 판단하게 한다.
inline constexpr double kPendingInputMaxSeconds = 1.0;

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
    // SequenceReader 는 시퀀스 파일 하나를 읽어 돌려주는 함수입니다(읽기 실패는 예외).
    // 판단 계층은 파일을 직접 열지 않아, 조립 지점(app)이 읽는 방법을 넣어 준다.
    using SequenceReader = std::function<nlohmann::json(const std::string& path)>;
    // set_reconnect_reader 는 재접속 시퀀스 파일을 읽을 함수와 상대 경로의 기준(pi 디렉터리)을 정합니다.
    // 설정(경로·주기·명령)은 reconnect.json 과 재접속 탭에서 오고, 파일은 재접속할 때마다 다시 읽어 고친 내용이 바로 반영된다.
    void set_reconnect_reader(SequenceReader reader, std::string base_dir);
    // reconnect_settings 는 지금 적용 중인 재접속 설정입니다(테스트 확인용).
    const common::ReconnectSettings& reconnect_settings() const { return reconnect_settings_; }
    // input_settings 는 지금 적용 중인 입력 설정입니다(테스트가 우선순위·시퀀스를 바꿔 볼 때 쓴다).
    // 운영에서는 input_settings.json 과 SaveInputSettings 로만 바뀐다.
    common::InputSettings& input_settings() { return input_settings_; }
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
        std::int64_t submit(common::InputKind kind, const nlohmann::json& steps, bool jitter) override;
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
    // run_sequence 는 검사(check_run)를 거쳐 수동 칸의 입력을 요청하고 제출 id 를 돌려줍니다.
    // 낮은 우선순위 입력이 실행 중이면 그것을 취소하고 이어서 실행하고, 같거나 높은 입력이 있으면 DecisionError 다.
    // log_start 가 false 면 '시퀀스 실행 시작' 로그를 남기지 않는다(휴대폰 조이스틱처럼 잦은 입력이 로그를 덮지 않게).
    std::int64_t run_sequence(const nlohmann::json& steps, common::InputKind kind, bool allow_during_hunt = false,
                              bool log_start = true);
    // request_input 은 우선순위에 따라 입력을 바로 제출하거나, 낮은 입력을 취소한 뒤 실행하도록 대기 칸에 둡니다.
    // HID 는 한 번에 하나만 실행하고 실행 중 제출은 busy 로 버려지므로, 겹침을 엔진에서 미리 풀어 높은 입력이 무시되지 않게 한다.
    // 받으면 제출 id, 받을 수 없으면(같거나 높은 입력이 있음) 비어 있다. 사냥이 아닌 입력은 수동 칸에도 기록한다.
    // 우선순위는 입력 설정에서 kind 로 찾는다.
    std::optional<std::int64_t> request_input(common::InputKind kind, const nlohmann::json& steps, bool jitter);
    // cancel_input 은 id 의 입력이 실행 중이면 그것만 취소하고, 대기 칸에 있으면 꺼내 취소 결과를 냅니다.
    // 취소 신호가 다른 주인의 입력을 끊지 않게 대상을 정해 보낸다.
    void cancel_input(std::int64_t id);
    // cancel_all_inputs 는 실행 중 입력과 대기 칸을 모두 취소합니다.
    // 입력 중단·전투 감시처럼 누가 낸 입력이든 멈춰야 하는 곳에서 쓴다.
    void cancel_all_inputs();
    // submit_input 은 SubmitSequence 를 내고 그 입력을 실행 중으로 기록합니다.
    // 실행 중 기록이 있어야 다음 요청이 선점할지 거절할지 정할 수 있다.
    void submit_input(const PendingInput& input);
    // drop_pending 은 대기 칸의 입력을 버리고 그 주인에게 취소 결과를 보냅니다.
    // 결과가 한 번은 와야 주인(사냥·전투 계획·수동 칸)이 기다림을 풀고 다시 판단한다.
    void drop_pending(const std::string& reason);
    // publish_input_settings_view 는 입력 설정 탭이 보일 현재 값(설정·포만감·재접속 파일 경로)을 냅니다.
    // 세 값이 서로 다른 때에 바뀌므로(설정 로드·포만감 파일 감시·재접속 설정), 바뀔 때마다 한 묶음으로 다시 보낸다.
    void publish_input_settings_view();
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
    // Hunter 가 참조로 읽으므로 hunter_ 보다 먼저 선언해 먼저 만들어지게 한다.
    common::InputSettings input_settings_ = common::InputSettings::defaults();
    Hunter hunter_;
    InputArbiter arbiter_;
    std::optional<std::int64_t> idle_cancel_id_;
    enum class ShufflePhase { Idle, Draining, Tracking, Stopping, Result, Failed };
    ShufflePhase shuffle_phase_ = ShufflePhase::Idle;
    std::int64_t shuffle_round_ = 0;
    std::int64_t shuffle_input_id_ = 0;
    bool feed_connected_ = false;
    bool shuffle_cancelled_ = false;
    void toggle_shuffle();
    void start_shuffle();
    void start_shuffle_when_ready();
    void end_shuffle(const std::string& message);
    void stop_shuffle();
    void finish_shuffle_tracking(const msg::ShuffleFinished& result);
    void fail_shuffle(const std::string& error);
    VideoPolicy video_;
    BattleTraceRecorder trace_;
    std::unique_ptr<BattleCamera> battle_camera_;
    // 이전 전투에서 배운 화살표 속도(미니맵 px/ms). 흰 사각형 크기가 고정이라 전투가 바뀌어도 같은 값이어서,
    // 새 전투의 첫 이동부터 거리만큼 한 번에 누르도록 넘겨준다.
    decltype(BattleCamera::rates) camera_rates_;
    // keep_camera_rates 는 지금 전투의 화살표 속도를 다음 전투용으로 보관합니다.
    // 전투 계획을 버리거나 바꾸기 직전에 불러, 배운 속도가 계획과 함께 사라지지 않게 한다.
    void keep_camera_rates();
    // check_pattern_unread 는 전투 시작 미니맵을 계속 못 읽는지 보고 Tab 요청이나 퇴각 사유를 정합니다.
    // 미니맵 대비가 낮아(Tab 꺼짐) 배치를 못 읽는 전투가 6초 정체 감시까지 아무것도 못 하고 기다리지 않게 한다.
    void check_pattern_unread(BattleCamera& plan, const msg::FrameReading& frame);
    // 전투 시작 미니맵을 못 읽기 시작한 프레임 시각(요청 시각)과, 판독 실패로 Tab 을 이미 누른 전투.
    // 못 읽으면 Tab → 다시 판독 → 그래도 못 읽으면 퇴각한다(Tab 은 전투마다 한 번).
    std::optional<double> pattern_unread_since_;
    std::int64_t pattern_unread_frame_ = 0;
    std::optional<BattleKey> pattern_tab_key_;
    bool pattern_tab_requested_ = false;  // 대기 중인 Tab 이 접속 후 Tab 이 아니라 판독 실패 재시도다(로그 문구용)
    std::map<std::int64_t, BattleSubmission> battle_submissions_;  // (언어/문법 설명) std::map: 키 순으로 정렬된 연관 컨테이너(레드블랙 트리). 제출 id 로 진단 연결 정보를 찾는다.
    std::vector<Deferred> deferred_;

    HidReadiness ble_;
    std::optional<int> ble_io_cpu_;
    bool closing_ = false;
    bool hunt_manually_stopped_ = false;
    bool mobile_manual_ = false;
    double mobile_view_until_ = 0;
    std::optional<double> field_without_battle_since_;
    bool battle_delay_reported_ = false;
    bool login_hunt_pending_ = false;
    bool login_tab_pending_ = false;
    std::optional<std::int64_t> login_tab_id_;   // 결과를 기다리는 접속 후 Tab 시퀀스 id
    double login_tab_settle_until_ = 0;          // Tab 이 미니맵에 적용될 때까지 패턴 판독을 미루는 monotonic
    std::optional<double> login_started_;
    int normal_battles_ = 0, abnormal_battles_ = 0;
    std::optional<BattleKey> pending_retreat_;
    bool pending_retreat_normal_ = false;
    void finish_login_session();
    // PhotoWait·LoginReady 는 설정한 대기(사진 전·시퀀스 2 전)가 끝나기를 기다리는 단계다(photo_at_·login_at_).
    enum class ReconnectPhase { Idle, Logout, PhotoWait, Photo, Script, LoginReady, Login };
    ReconnectPhase reconnect_phase_ = ReconnectPhase::Idle;
    double reconnect_due_ = 0, photo_deadline_ = 0, photo_at_ = 0, login_at_ = 0;
    std::int64_t reconnect_id_ = 0;
    common::ReconnectSettings reconnect_settings_;
    SequenceReader read_sequence_;
    std::string reconnect_base_;
    // reconnect_paths 는 시퀀스 1·2 파일의 절대 경로, reconnect_command 는 상대 경로 인자를 푼 스크립트 명령입니다.
    // 설정에는 사용자가 적은 그대로(상대 경로 포함) 두고, 쓸 때만 pi 디렉터리 기준으로 푼다.
    std::vector<std::string> reconnect_paths() const;
    std::vector<std::string> reconnect_command() const;
    // apply_reconnect_settings 는 재접속 설정을 바꾸고 다음 재접속 시각을 새 주기로 다시 잡습니다.
    // 진행 중인 재접속은 끝까지 두고(입력이 반쯤 나간 채 멈추지 않게), 다음 재접속부터 새 값을 쓴다.
    void apply_reconnect_settings(common::ReconnectSettings settings);
    // reconnect_status 는 상단·재접속 탭에 보일 재접속 상태 문구입니다.
    std::string reconnect_status() const;
    void start_reconnect();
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
    bool rejection_shuffle_branch_ = false;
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
