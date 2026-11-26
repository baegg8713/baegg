// FrameInterpreter 는 화면 adapter 가 받은 JPEG 를 작업 스레드에서 판독해 FrameReading 으로 내보내는 해석 계층 부품입니다.
// OpenCV 판독은 수 ms~수십 ms 라 엔진 스레드(bus.dispatch)에서 하면 패킷·입력 처리가 밀리므로 자기 스레드로 넘긴다.
// 원본: legacy/pi_app/frame_input.py 의 FrameInterpretation 중 해석 부분(offer·_interpret·configure 의 상태 초기화).
// 요청 정책(request()·거절 사진 요청)은 화면 adapter, 기록 프레임 저장은 저장 adapter 가 맡는다.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "interpret/vision/frame_analysis.hpp"
#include "messages/frame.hpp"

namespace pi::interpret {

// FrameInterpreter 는 판독 대기 슬롯 하나와 작업 스레드 하나를 가진 프레임 해석기입니다.
// 해석이 수신보다 느릴 때 쌓인 프레임을 차례로 처리하면 판단이 점점 늦어지므로, 대기 프레임은 가장 새 것 하나만 둔다.
//
// 구독: msg::FramePolicy(지금 요청 조건), msg::FrameReceived(판독할 프레임), msg::FeedStatus(연결 끊김), msg::Tick(판독 끝 시각), msg::Shutdown.
// 발행: msg::FrameReading — 판독 결과(analyzed=true), 또는 판독 전에 더 새 프레임에 밀린 프레임(analyzed=false).
// 규칙
// - 지금 policy_id 와 다르거나 이전 연결에서 온 프레임은 받지 않는다. 판독 중 조건이 바뀌면 결과를 버린다.
// - mode=None·JPEG 없음·거상 창이 아닌 프레임도 판독 없이(detail = 수신 detail) 내보내, 판단·UI 가 최신 프레임을 알게 한다.
// - Pattern 모드의 배치는 같은 정책·연결에서 연속 두 프레임이 같아야 pattern 에 싣는다. 예외 배치도 두 번 확인되면 exception=true 로 싣는다.
class FrameInterpreter {
public:
    // Analyzer 는 JPEG 한 장을 판독하는 함수입니다(기본은 vision::classify_battle_frame).
    // 테스트가 판독을 붙잡거나 결과를 정해 슬롯 교체·두 프레임 확인을 결정적으로 확인하게 하려고 바꿀 수 있게 둔다(Python 테스트의 patch).
    using Analyzer = std::function<vision::FrameAnalysis(const std::vector<std::uint8_t>&, msg::ReadingMode)>;

    explicit FrameInterpreter(bus::Bus& bus);
    FrameInterpreter(bus::Bus& bus, Analyzer analyzer);
    ~FrameInterpreter();
    FrameInterpreter(const FrameInterpreter&) = delete;
    FrameInterpreter& operator=(const FrameInterpreter&) = delete;

    // stop 은 작업 스레드를 멈추고 기다립니다. 대기 중인 프레임이 있으면 그것까지 처리하고 끝난다(Python close 와 같다).
    // 소멸자도 부르므로 여러 번 불러도 된다.
    void stop();

private:
    // Policy 는 해석기가 기억하는 지금의 프레임 요청 조건입니다(FramePolicy 중 해석에 필요한 값).
    // 수신 프레임이 지금 조건의 것인지와 판독 모드를 정하는 데 쓴다.
    struct Policy {
        std::uint64_t policy_id = 0;
        msg::FrameKey key;
        msg::ReadingMode mode = msg::ReadingMode::None;
    };

    // PatternCandidate 는 직전 배치 판독(정책·연결·서명)입니다. 연속 두 프레임 확인에 쓴다.
    // 정상 배치는 (me, others), 예외 배치는 (direction, detail) 로 비교한다(Python previous_pattern).
    struct PatternCandidate {
        std::uint64_t policy_id = 0;
        std::uint64_t connection = 0;
        bool exception = false;
        std::optional<int> me;
        std::vector<int> others;
        std::string detail;
        // same_as 는 정책·연결·서명이 모두 같은지 돌려줍니다.
        // 다른 정책·연결에서 나온 같은 배치를 연속 확인으로 치지 않기 위해 셋을 함께 비교한다.
        bool same_as(const PatternCandidate& other) const;
    };

    // on_policy 는 새 요청 조건을 기억하고, 조건이 바뀌었으면 이전 조건의 대기 프레임을 버립니다.
    // 조건이 바뀐 뒤 이전 조건의 프레임을 판독하면 다른 전투 단계의 결과가 섞이기 때문이다(엔진 스레드).
    void on_policy(const msg::FramePolicy& policy);
    // on_frame 은 지금 조건·연결의 프레임을 판독 대기 슬롯에 넣고, 밀려난 대기 프레임은 analyzed=false 로 알립니다.
    // 해석이 밀려도 늘 최신 화면으로 판단하게 하려고 슬롯은 하나다(엔진 스레드).
    void on_frame(const msg::FrameReceived& frame);
    // on_feed 는 연결이 끊겼을 때 이전 연결 프레임을 더 받지 않게 합니다.
    // 끊긴 뒤 오래된 화면으로 전투 판단을 계속하지 않게 하기 위해서다(엔진 스레드).
    void on_feed(const msg::FeedStatus& status);
    // is_current 는 프레임이 지금 조건·연결의 것인지 돌려줍니다. mutex_ 를 쥔 채 부른다.
    // 받을 때·판독 전·판독 후 세 번 같은 기준으로 늦은 프레임을 버리려고 한 곳에 둔다.
    bool is_current(const msg::FrameReceived& frame) const;
    // base_reading 은 판독 없이 수신 정보만 담은 FrameReading 을 만듭니다.
    // 판독하지 않는 프레임(mode=None 등)과 밀려난 프레임도 같은 형태로 내보내기 위해서다.
    msg::FrameReading base_reading(const msg::FrameReceived& frame, const Policy& policy) const;
    // interpret 는 프레임 한 장을 판독하고 배치 두 프레임 확인을 적용합니다(작업 스레드).
    // 오판 한 장으로 전투 배치를 정하지 않도록 직전 판독과 비교하는 상태(previous_pattern_)를 이 스레드만 쓴다.
    msg::FrameReading interpret(const msg::FrameReceived& frame, const Policy& policy);
    // run 은 작업 스레드 본체입니다. 대기 프레임을 꺼내 락 밖에서 판독하고 결과를 보낸다.
    // OpenCV 판독 동안 엔진 스레드의 handler 가 락을 기다리지 않게 하려고 락 밖에서 판독한다.
    void run();

    bus::Bus& bus_;
    Analyzer analyzer_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Policy> policy_;
    // connection_floor_ 보다 작은 연결 세대의 프레임은 끝난 연결의 것이라 버린다.
    // 연결 세대를 알리는 메시지가 없어, 받은 프레임의 가장 큰 세대와 FeedStatus(끊김)로 추정한다.
    std::uint64_t connection_floor_ = 0;
    std::optional<std::uint64_t> max_connection_;
    std::optional<msg::FrameReceived> pending_;
    bool closed_ = false;
    // 작업 스레드만 쓰는 값.
    std::optional<PatternCandidate> previous_pattern_;
    // 마지막 Tick 시각. 작업 스레드가 판독 끝 시각(ready_at·analyzed_wall_ns)을 시계 없이 채우는 데 쓴다.
    std::atomic<double> tick_mono_{0};
    std::atomic<std::int64_t> tick_wall_ns_{0};
    std::thread worker_;
};

}  // namespace pi::interpret
