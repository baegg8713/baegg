/*
 * [파일 개요] src/interpret/vision/frame_interpreter.hpp
 * (앱으로서 설명) 화면 판독 계층에서 "버스에 붙는 유일한 클래스" 입니다(계층마다 버스 연결 클래스는 하나, ARCHITECTURE §3).
 *   데이터 흐름: ScreenAdapter --FrameReceived--> FrameInterpreter(판독 스레드에서 classify_battle_frame) --FrameReading--> DecisionEngine.
 *   판단 계층이 보내는 FramePolicy(policy_id, 판독 모드)를 기억해 "지금 요청한 조건의 프레임" 만 판독합니다.
 * (개발지식을 위한 설명) 생산자-소비자 패턴 + 크기 1 의 "최신값 슬롯(latest-wins)". 큐 대신 슬롯 하나를 두면 처리가 밀려도 지연이 쌓이지 않습니다.
 *   실시간 시스템에서는 "모든 프레임 처리" 보다 "최신 프레임으로 판단" 이 중요하기 때문입니다.
 *   세대 번호(policy_id, connection)로 늦게 도착한 결과를 버리는 기법도 핵심입니다(ARCHITECTURE §6).
 * (언어/문법 설명) std::thread, std::mutex, std::condition_variable, std::atomic 을 함께 쓰는 전형적인 작업 스레드 클래스 예제입니다.
 */
// FrameInterpreter 는 화면 adapter 가 받은 JPEG 를 작업 스레드에서 판독해 FrameReading 으로 내보내는 해석 계층 부품입니다.
// OpenCV 판독은 수 ms~수십 ms 라 엔진 스레드(bus.dispatch)에서 하면 패킷·입력 처리가 밀리므로 자기 스레드로 넘긴다.
// 원본: legacy/pi_app/frame_input.py 의 FrameInterpretation 중 해석 부분(offer·_interpret·configure 의 상태 초기화).
// 요청 정책(request()·거절 사진 요청)은 화면 adapter, 기록 프레임 저장은 저장 adapter 가 맡는다.
#pragma once

#include <atomic>              // (언어/문법 설명) std::atomic: 락 없이 여러 스레드가 안전하게 읽고 쓰는 변수
#include <condition_variable>  // (언어/문법 설명) std::condition_variable: 조건이 될 때까지 스레드를 재우고 깨우는 도구
#include <cstdint>
#include <functional>          // (언어/문법 설명) std::function: 함수·람다를 담는 타입 소거 래퍼
#include <mutex>               // (언어/문법 설명) std::mutex, std::lock_guard, std::unique_lock
#include <optional>
#include <thread>              // (언어/문법 설명) std::thread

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
    // (언어/문법 설명) using 별칭: 긴 타입에 이름을 붙인다. std::function<반환(인자...)> 형태로 함수 시그니처를 표현한다
    // (개발지식을 위한 설명) 의존성 주입(DI): 판독 함수를 생성자로 바꿔 넣을 수 있어 mock 라이브러리 없이도 테스트가 결과를 통제한다
    // 세 번째 인자는 Camera 판독의 몬스터 중심 거리(frame px, FramePolicy.hp_center_offset)다.
    using Analyzer = std::function<vision::FrameAnalysis(const std::vector<std::uint8_t>&, msg::ReadingMode, double)>;
    // ColorAnalyzer 는 색상 식별 조건(FramePolicy.color)까지 받는 판독 함수입니다(기본은 vision::classify_battle_frame).
    // 색상 식별 모드가 생기며 네 번째 인자가 늘었고, 색상 조건을 쓰지 않는 기존 테스트의 Analyzer 는 그대로 받으려고 따로 둔다.
    using ColorAnalyzer = std::function<vision::FrameAnalysis(const std::vector<std::uint8_t>&, msg::ReadingMode, double,
                                                              const std::optional<msg::ColorDetectParams>&)>;

    explicit FrameInterpreter(bus::Bus& bus);  // (언어/문법 설명) explicit: Bus 가 FrameInterpreter 로 암시적 변환되는 것을 막는다
    FrameInterpreter(bus::Bus& bus, Analyzer analyzer);
    FrameInterpreter(bus::Bus& bus, ColorAnalyzer analyzer);
    ~FrameInterpreter();  // (개발지식을 위한 설명) 소멸자에서 stop() 으로 스레드를 join 한다. 스레드를 가진 객체는 소멸 전에 반드시 스레드를 정리해야 한다(RAII)
    FrameInterpreter(const FrameInterpreter&) = delete;  // (언어/문법 설명) 복사 금지. 스레드·뮤텍스·버스 참조를 가진 객체는 복사 의미가 없다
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
        double hp_center_offset = 0;
        std::optional<msg::ColorDetectParams> color;
    };

    /*
     * (앱으로서 설명) 전투 배치는 한 프레임만 보고 확정하지 않습니다. 직전 판독을 이 struct 로 기억했다가 다음 프레임과 같을 때만 확정합니다.
     *   배치를 잘못 읽으면 엉뚱한 부대를 향해 화면을 옮기고 공격하므로, 비용(한 프레임 지연)을 내고 정확도를 얻는 설계입니다.
     * (개발지식을 위한 설명) "N 회 연속 확인(debounce)" 은 센서·영상 입력의 일시적 오판을 거르는 흔한 기법입니다.
     * (언어/문법 설명) private 영역 안의 중첩 struct 는 바깥 클래스만 쓰는 내부 타입입니다.
     */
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

    // (개발지식을 위한 설명) 아래 멤버 중 mutex_ 로 지키는 값(policy_, connection_floor_, max_connection_, pending_, closed_)은
    //   엔진 스레드(handler)와 판독 스레드(run)가 함께 쓴다. previous_pattern_ 은 판독 스레드만 쓰므로 락이 필요 없다
    bus::Bus& bus_;  // (언어/문법 설명) 참조 멤버: 버스는 App 이 소유하고 이 객체보다 오래 산다. 참조 멤버가 있으면 대입 연산자가 자동 생성되지 않는다
    ColorAnalyzer analyzer_;
    mutable std::mutex mutex_;  // (언어/문법 설명) mutable: const 멤버 함수(is_current 를 부르는 쪽 등)에서도 잠글 수 있게 한다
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
    // MotionState 는 배경 이동량 누적 상태입니다(작업 스레드만 쓴다).
    // 배치 확정(Pattern) 전부터 Camera 판독까지 한 전투 동안 이어 더해야 해서, 판독 조건이 아니라 전투(키)·연결 단위로 둔다.
    // previous 는 마지막으로 이동을 잰 프레임이라, 이펙트 등으로 한 장을 못 재도 다음 프레임을 그 프레임과 비교한다.
    struct MotionState {
        std::uint64_t capture_epoch = 0;
        std::int64_t session = 0;
        int battle_number = 0;
        std::uint64_t connection = 0;
        cv::Mat previous;          // 마지막으로 이동을 잰(또는 시작) 프레임의 motion_gray
        double previous_at = 0;    // 그 프레임의 요청 시각(mono)
        msg::CameraMotion motion;  // 지금까지의 누적
    };
    std::optional<MotionState> motion_;
    // track_motion 은 판독한 프레임의 축소 영상으로 누적 이동량을 갱신해 돌려줍니다(작업 스레드).
    // 전투·연결이 바뀌면 새로 시작하고, 허용 시간(motion_gap_ms)을 넘게 못 재면 epoch 를 올려 판단 계층이 끊긴 누적을 섞지 않게 한다.
    msg::CameraMotion track_motion(const msg::FrameReceived& frame, const Policy& policy, const cv::Mat& gray);
    // 마지막 Tick 시각. 작업 스레드가 판독 끝 시각(ready_at·analyzed_wall_ns)을 시계 없이 채우는 데 쓴다.
    // (개발지식을 위한 설명) 계층 규칙상 해석 계층은 시계를 직접 읽지 않는다(시간은 Tick 으로만 받는다). 그래서 테스트가 시간을 완전히 통제할 수 있다
    std::atomic<double> tick_mono_{0};  // (언어/문법 설명) {0} 중괄호 초기화. atomic 은 복사할 수 없어 = 초기화 대신 이 형태를 쓴다
    std::atomic<std::int64_t> tick_wall_ns_{0};
    std::thread worker_;  // (언어/문법 설명) 멤버 선언 순서 = 초기화 순서. 스레드를 맨 마지막에 두어 다른 멤버가 준비된 뒤 스레드가 시작되게 한다(생성자 본문에서 시작)
};

}  // namespace pi::interpret
