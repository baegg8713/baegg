/*
 * [파일 개요] src/interpret/vision/frame_interpreter.cpp
 * (앱으로서 설명) FrameInterpreter 의 구현입니다. 두 스레드가 등장합니다.
 *   - 엔진 스레드: bus.dispatch 안에서 on_policy / on_frame / on_feed / Tick handler 가 실행된다. 프레임을 슬롯(pending_)에 넣기만 한다.
 *   - 판독 스레드(worker_): run() 루프가 슬롯에서 프레임을 꺼내 락 밖에서 OpenCV 판독(interpret)을 하고 FrameReading 을 publish 한다.
 *   늦은 프레임을 버리는 검사(is_current)를 받을 때·꺼낼 때·보낼 때 세 번 합니다.
 * (개발지식을 위한 설명) "락은 짧게, 무거운 일은 락 밖에서" 가 동시성 설계의 기본 원칙입니다. 판독 중에 락을 쥐면 엔진 스레드 전체가 멈춥니다.
 */
// FrameInterpreter 구현입니다(원본 legacy/pi_app/frame_input.py 의 offer·_interpret).
#include "interpret/vision/frame_interpreter.hpp"

#include "interpret/vision/camera_motion.hpp"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>


namespace pi::interpret {
namespace {

// kExceptionPrefix 는 예외 배치 판독 문구의 접두어입니다.
// classify 가 예외 배치를 이 문구로 알리고, 해석기는 이 접두어로 예외 배치의 두 프레임 확인을 시작한다(Python 과 같은 판정).
constexpr std::string_view kExceptionPrefix = "예외 패턴";  // (언어/문법 설명) std::string_view: 문자열을 복사하지 않고 가리키기만 하는 가벼운 읽기 전용 뷰(C++17)

}  // namespace

bool FrameInterpreter::PatternCandidate::same_as(const PatternCandidate& other) const {
    return policy_id == other.policy_id && connection == other.connection && exception == other.exception &&
           me == other.me && others == other.others && detail == other.detail;
}

// (언어/문법 설명) 위임 생성자(C++11): 다른 생성자를 불러 초기화를 맡긴다. 운영은 실제 판독 함수를 기본으로 쓴다
FrameInterpreter::FrameInterpreter(bus::Bus& bus)
    : FrameInterpreter(bus, ColorAnalyzer([](const std::vector<std::uint8_t>& jpeg, msg::ReadingMode mode, double offset,
                                            const std::optional<msg::ColorDetectParams>& color) {
          return vision::classify_battle_frame(jpeg, mode, offset, color);
      })) {}

/*
 * (앱으로서 설명) 생성자에서 이 계층이 받을 메시지를 모두 구독하고 판독 스레드를 띄웁니다. 구독 목록을 보면 이 계층의 입력이 한눈에 보입니다.
 * (개발지식을 위한 설명) 발행-구독(pub/sub) 버스: 보내는 쪽(ScreenAdapter, DecisionEngine)은 이 클래스를 모르고 메시지 타입만 압니다(느슨한 결합).
 * (언어/문법 설명) ": bus_(bus), analyzer_(...)" 는 멤버 초기화 목록입니다. 참조 멤버는 반드시 여기서 초기화해야 합니다.
 *   [this](const msg::FramePolicy& policy) { ... } 는 this 포인터를 캡처한 람다로, 버스가 나중에 호출할 때 이 객체의 멤버 함수를 부릅니다.
 *   std::thread([this] { run(); }) 는 새 스레드에서 run() 을 실행합니다.
 */
FrameInterpreter::FrameInterpreter(bus::Bus& bus, Analyzer analyzer)
    : FrameInterpreter(bus, ColorAnalyzer([analyzer = std::move(analyzer)](const std::vector<std::uint8_t>& jpeg,
                                                                           msg::ReadingMode mode, double offset,
                                                                           const std::optional<msg::ColorDetectParams>&) {
          return analyzer(jpeg, mode, offset);
      })) {}

FrameInterpreter::FrameInterpreter(bus::Bus& bus, ColorAnalyzer analyzer) : bus_(bus), analyzer_(std::move(analyzer)) {
    bus_.subscribe<msg::FramePolicy>([this](const msg::FramePolicy& policy) { on_policy(policy); });
    bus_.subscribe<msg::FrameReceived>([this](const msg::FrameReceived& frame) { on_frame(frame); });
    bus_.subscribe<msg::FeedStatus>([this](const msg::FeedStatus& status) { on_feed(status); });
    bus_.subscribe<msg::Tick>([this](const msg::Tick& tick) {
        tick_mono_.store(tick.now_mono);  // (언어/문법 설명) atomic 의 store/load 는 다른 스레드에서 찢어진 값(torn read)을 보지 않게 보장한다
        tick_wall_ns_.store(tick.now_wall_ns);
    });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { stop(); });
    worker_ = std::thread([this] { run(); });
}

FrameInterpreter::~FrameInterpreter() { stop(); }

// (개발지식을 위한 설명) 종료 절차: 플래그를 락 안에서 세우고 → 락 밖에서 깨우고 → join 으로 스레드가 끝나기를 기다린다
void FrameInterpreter::stop() {
    {  // (언어/문법 설명) 블록 범위로 lock_guard 의 수명을 제한해 notify 전에 락을 푼다
        std::lock_guard lock(mutex_);  // (언어/문법 설명) RAII 락: 생성 때 잠그고 블록을 벗어나면 자동으로 푼다. 템플릿 인자는 CTAD 로 추론
        closed_ = true;
    }
    wake_.notify_all();
    // (개발지식을 위한 설명) 자기 자신을 join 하면 교착(예외)이 되므로, 판독 스레드 안에서 stop 이 불린 경우는 건너뛴다. joinable() 로 두 번째 호출도 안전하다
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

void FrameInterpreter::on_policy(const msg::FramePolicy& policy) {
    std::lock_guard lock(mutex_);
    if (policy_ && policy_->policy_id == policy.policy_id) return;  // (앱으로서 설명) 같은 조건이면 무시. policy_id 는 판단 계층이 조건이 바뀔 때만 올리는 세대 번호
    policy_ = Policy{policy.policy_id, policy.key, policy.mode, policy.hp_center_offset, policy.color};
    // 이전 조건으로 요청한 대기 프레임은 해석할 가치가 없다(Python 은 작업 스레드가 꺼낸 뒤 버린다. 결과는 같다).
    pending_.reset();
}

void FrameInterpreter::on_feed(const msg::FeedStatus& status) {
    if (status.connected) return;
    std::lock_guard lock(mutex_);
    // 끊긴 연결에서 늦게 도착한 프레임과 판독 중인 결과를 버린다(Python disconnected 가 연결 세대를 올리는 것과 같은 효과).
    if (max_connection_) connection_floor_ = std::max(connection_floor_, *max_connection_ + 1);
    // 화면 adapter 가 알려 준 끊김 세대 이전의 프레임도 버린다(세대를 직접 알면 추정보다 정확하다).
    connection_floor_ = std::max(connection_floor_, status.connection);
    pending_.reset();
}

bool FrameInterpreter::is_current(const msg::FrameReceived& frame) const {
    return policy_ && frame.policy_id == policy_->policy_id && frame.connection >= connection_floor_;
}

/*
 * (앱으로서 설명) 화면 adapter 가 받은 프레임을 판독 대기 슬롯에 넣습니다. 이미 대기 중인 프레임이 있으면 그것은 "건너뜀(analyzed=false)" 으로 알리고 교체합니다.
 * (개발지식을 위한 설명) 연결 세대 추정: 더 큰 connection 번호의 프레임이 오면 이전 연결은 끝난 것으로 보고 하한(connection_floor_)을 올립니다.
 * (언어/문법 설명) pending_ = frame; 은 optional 에 값을 복사해 넣습니다. notify_one 은 기다리는 판독 스레드 하나를 깨웁니다.
 */
void FrameInterpreter::on_frame(const msg::FrameReceived& frame) {
    // 거절 14 사진은 저장 adapter 가 받는다. 판독 대기 자리를 차지하지 않는다(Python offer 와 같다).
    if (frame.reason) return;
    std::lock_guard lock(mutex_);
    if (!max_connection_ || frame.connection > *max_connection_) max_connection_ = frame.connection;
    // 더 새 연결의 프레임이 왔으면 이전 연결은 끝난 것이다.
    connection_floor_ = std::max(connection_floor_, frame.connection);
    if (!is_current(frame)) return;
    if (pending_ && is_current(*pending_)) {
        // 판독이 밀려 건너뛴 프레임도 analyzed=false 로 알린다. 지금 판단 계층은 이것을 버리고 아무도 기록하지 않는다;
        // 밀림을 세거나 진단에 남기려는 구독자가 생길 때를 위해 보내 둔다.
        auto skipped = base_reading(*pending_, *policy_);
        skipped.analyzed = false;
        bus_.publish(std::move(skipped));
    }
    pending_ = frame;
    wake_.notify_one();
}

msg::FrameReading FrameInterpreter::base_reading(const msg::FrameReceived& frame, const Policy& policy) const {
    msg::FrameReading reading;
    reading.policy_id = frame.policy_id;
    reading.key = policy.key;
    reading.connection = frame.connection;
    reading.jpeg = frame.jpeg;
    reading.detail = frame.detail;
    reading.requested_at = frame.requested_at;
    reading.timing = frame.timing;
    return reading;
}

/*
 * (앱으로서 설명) 판독 스레드에서 프레임 한 장을 판독하고, Pattern 모드면 "두 프레임 연속 확인" 을 적용합니다.
 *   - 첫 번째로 본 배치: detail 에 ' · 다음 프레임 확인' 을 붙이고 pattern 은 비워 둔다.
 *   - 직전과 같은 배치: 정상이면 pattern 을 싣고, 예외 배치면 exception=true 인 pattern 을 실어 판단 계층이 퇴각하게 한다.
 * (개발지식을 위한 설명) 판독 함수가 던진 예외를 여기서 잡아 문구로 바꿉니다. 작업 스레드에서 잡지 않은 예외는 std::terminate 로 프로그램 전체를 죽입니다.
 * (언어/문법 설명) try { ... } catch (const std::exception& error) 로 예외를 참조로 잡고 error.what() 으로 메시지를 얻습니다.
 *   starts_with 는 C++20 의 std::string 멤버 함수입니다.
 */
msg::FrameReading FrameInterpreter::interpret(const msg::FrameReceived& frame, const Policy& policy) {
    auto reading = base_reading(frame, policy);
    // 판독 모드가 있고, JPEG 가 있으며, 거상 창 프레임(GSC1)일 때만 판독한다. 바탕화면 프레임은 보여 주기만 한다.
    if (policy.mode != msg::ReadingMode::None && frame.jpeg && !frame.jpeg->empty() && frame.game_visible) {
        try {
            auto analysis = analyzer_(*frame.jpeg, policy.mode, policy.hp_center_offset, policy.color);  // (언어/문법 설명) frame.jpeg 는 shared_ptr<const vector<uint8_t>>(msg::Bytes). * 로 벡터를 꺼내 복사 없이 참조로 넘긴다
            reading.detail = analysis.detail;
            reading.portraits = analysis.portraits;
            reading.direction = analysis.direction;
            reading.camera = std::move(analysis.camera);
            reading.scene = std::move(analysis.scene);
            reading.retreat = analysis.retreat;
            reading.color = std::move(analysis.color);
            if (!analysis.motion_gray.empty()) reading.motion = track_motion(frame, policy, analysis.motion_gray);
            if (policy.mode == msg::ReadingMode::Pattern &&
                (analysis.pattern || reading.detail.starts_with(kExceptionPrefix))) {
                PatternCandidate candidate{policy.policy_id, frame.connection, !analysis.pattern, {}, {}, {}};
                if (analysis.pattern) {
                    candidate.me = analysis.pattern->me;
                    candidate.others = analysis.pattern->others;
                } else {
                    candidate.me = analysis.direction;
                    candidate.detail = reading.detail;
                }
                const bool confirmed = previous_pattern_ && previous_pattern_->same_as(candidate);
                previous_pattern_ = candidate;
                if (!confirmed) {
                    reading.detail += " · 다음 프레임 확인";
                } else if (!analysis.pattern) {
                    // 예외 배치가 두 번 확인되면 상대 방향이 빈 exception 판독으로 넘긴다. 판단은 '3부대 조건 불충족' 으로 퇴각한다.
                    reading.pattern = msg::PatternReading{reading.detail, analysis.direction, {}, {}, true};
                } else {
                    reading.pattern = std::move(analysis.pattern);
                }
            } else {
                previous_pattern_.reset();
            }
        } catch (const std::exception& error) {
            // 한 프레임의 판독 오류로 작업 스레드가 죽으면 이후 판단이 모두 멈추므로 문구로 남기고 계속한다.
            previous_pattern_.reset();
            reading.pattern.reset();
            reading.camera.reset();
            reading.scene.reset();
            reading.color.reset();
            reading.motion.reset();
            reading.direction.reset();
            reading.retreat = msg::RetreatOverlay::Unknown;
            reading.detail = std::string("미니맵 분석 실패 · ") + error.what();
        }
    } else {
        previous_pattern_.reset();
    }
    // 판독 끝 시각은 시계 대신 마지막 Tick 으로 채운다(해석 계층은 시계를 직접 읽지 않는다, Tick 주기만큼 이를 수 있다).
    reading.timing.ready_at = tick_mono_.load();
    reading.timing.analyzed_wall_ns = tick_wall_ns_.load();
    return reading;
}

/*
 * (앱으로서 설명) 판독 스레드의 무한 루프. 프레임이 올 때까지 잠들고, 오면 꺼내 판독하고, 여전히 유효하면 결과를 버스에 보냅니다.
 * (개발지식을 위한 설명) condition_variable::wait(lock, 조건) 은 "가짜 깨어남(spurious wakeup)" 이 있어도 조건이 참이 될 때까지 다시 잠듭니다.
 *   항상 조건(술어)과 함께 쓰는 것이 정석입니다. 결과 publish 를 락 안에서 하는 이유는 on_frame 의 '건너뜀' 알림과 순서를 맞추기 위해서입니다.
 * (언어/문법 설명) std::unique_lock 은 condition_variable 이 기다리는 동안 락을 풀었다가 깨어날 때 다시 잡을 수 있는 락입니다(lock_guard 는 불가).
 *   continue 는 루프의 다음 반복으로, return 은 함수(=스레드) 종료입니다.
 */
msg::CameraMotion FrameInterpreter::track_motion(const msg::FrameReceived& frame, const Policy& policy, const cv::Mat& gray) {
    const bool same_battle = motion_ && motion_->capture_epoch == policy.key.capture_epoch &&
                             motion_->session == policy.key.session && motion_->battle_number == policy.key.battle_number &&
                             motion_->connection == frame.connection;
    if (!same_battle) {
        // 새 전투의 첫 프레임: 비교할 영상이 없으니 누적을 0 에서 시작하고 이전 전투와 섞이지 않게 epoch 를 올린다.
        const std::uint64_t epoch = motion_ ? motion_->motion.epoch + 1 : 0;
        motion_ = MotionState{policy.key.capture_epoch, policy.key.session, policy.key.battle_number, frame.connection,
                              gray, frame.requested_at, {}};
        motion_->motion.epoch = epoch;
        motion_->motion.current = true;
        return motion_->motion;
    }
    const double min_response = policy.color ? policy.color->min_response : 0;
    const double gap = policy.color ? policy.color->motion_gap_ms / 1000.0 : 0;
    const auto estimate = vision::estimate_motion(motion_->previous, gray, min_response);
    msg::CameraMotion& motion = motion_->motion;
    if (!estimate) {
        motion.step = {};
        motion.response = 0;
        motion.measured = false;
        motion.current = false;
        // 스킬 이펙트 같은 일시적 방해는 이 프레임만 건너뛴다(previous 를 유지해 다음 프레임을 마지막으로 잰 프레임과 비교).
        // 허용 시간을 넘게 계속 못 재면 그 사이 움직임을 알 수 없으니, 지금 프레임에서 0 부터 새 epoch 로 다시 센다.
        if (frame.requested_at - motion_->previous_at > gap) {
            motion.offset = {};
            motion.current = true;
            ++motion.epoch;
            motion_->previous = gray;
            motion_->previous_at = frame.requested_at;
        }
        return motion;
    }
    motion_->previous = gray;
    motion_->previous_at = frame.requested_at;
    motion.step = estimate->shift;
    motion.offset = {motion.offset.x + estimate->shift.x, motion.offset.y + estimate->shift.y};
    motion.response = estimate->response;
    motion.measured = true;
    motion.current = true;
    return motion;
}

void FrameInterpreter::run() {
    while (true) {
        msg::FrameReceived frame;
        Policy policy;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return closed_ || pending_.has_value(); });
            // 깨어났는데 처리할 것이 없으면 stop 된 것이다. 남은 프레임은 처리하고 끝난다.
            if (!pending_) return;
            frame = std::move(*pending_);
            pending_.reset();
            // 기다리는 사이 요청이나 연결이 바뀌었으면 해석할 가치가 없다.
            if (!is_current(frame)) continue;
            policy = *policy_;
        }
        auto reading = interpret(frame, policy);
        std::lock_guard lock(mutex_);
        // 판독하는 동안 요청·연결이 바뀌었으면 결과를 버린다. 락 안에서 보내 건너뛴 프레임 알림과 순서가 섞이지 않게 한다.
        if (is_current(frame)) bus_.publish(std::move(reading));
    }
}

}  // namespace pi::interpret
