// FrameInterpreter 구현입니다(원본 legacy/pi_app/frame_input.py 의 offer·_interpret).
#include "interpret/vision/frame_interpreter.hpp"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>


namespace pi::interpret {
namespace {

// kExceptionPrefix 는 예외 배치 판독 문구의 접두어입니다.
// classify 가 예외 배치를 이 문구로 알리고, 해석기는 이 접두어로 예외 배치의 두 프레임 확인을 시작한다(Python 과 같은 판정).
constexpr std::string_view kExceptionPrefix = "예외 패턴";

}  // namespace

bool FrameInterpreter::PatternCandidate::same_as(const PatternCandidate& other) const {
    return policy_id == other.policy_id && connection == other.connection && exception == other.exception &&
           me == other.me && others == other.others && detail == other.detail;
}

FrameInterpreter::FrameInterpreter(bus::Bus& bus) : FrameInterpreter(bus, vision::classify_battle_frame) {}

FrameInterpreter::FrameInterpreter(bus::Bus& bus, Analyzer analyzer) : bus_(bus), analyzer_(std::move(analyzer)) {
    bus_.subscribe<msg::FramePolicy>([this](const msg::FramePolicy& policy) { on_policy(policy); });
    bus_.subscribe<msg::FrameReceived>([this](const msg::FrameReceived& frame) { on_frame(frame); });
    bus_.subscribe<msg::FeedStatus>([this](const msg::FeedStatus& status) { on_feed(status); });
    bus_.subscribe<msg::Tick>([this](const msg::Tick& tick) {
        tick_mono_.store(tick.now_mono);
        tick_wall_ns_.store(tick.now_wall_ns);
    });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { stop(); });
    worker_ = std::thread([this] { run(); });
}

FrameInterpreter::~FrameInterpreter() { stop(); }

void FrameInterpreter::stop() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

void FrameInterpreter::on_policy(const msg::FramePolicy& policy) {
    std::lock_guard lock(mutex_);
    if (policy_ && policy_->policy_id == policy.policy_id) return;
    policy_ = Policy{policy.policy_id, policy.key, policy.mode};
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

msg::FrameReading FrameInterpreter::interpret(const msg::FrameReceived& frame, const Policy& policy) {
    auto reading = base_reading(frame, policy);
    // 판독 모드가 있고, JPEG 가 있으며, 거상 창 프레임(GSC1)일 때만 판독한다. 바탕화면 프레임은 보여 주기만 한다.
    if (policy.mode != msg::ReadingMode::None && frame.jpeg && !frame.jpeg->empty() && frame.game_visible) {
        try {
            auto analysis = analyzer_(*frame.jpeg, policy.mode);
            reading.detail = analysis.detail;
            reading.direction = analysis.direction;
            reading.camera = std::move(analysis.camera);
            reading.scene = std::move(analysis.scene);
            reading.retreat = analysis.retreat;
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
