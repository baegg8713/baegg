// 화면 adapter: 노트북 송신기의 TCP 연결을 받아, 판단 계층이 정한 조건대로 JPEG 를 한 장씩 요청·수신합니다.
// Python 판 screen.ScreenFeed 전체와 frame_input.FrameInterpretation 의 요청 정책 부분(request·request_reason·connected·
// disconnected·offer 의 요청·폐기 판단)을 옮겼다. 판독(OpenCV)은 해석 계층이 msg::FrameReceived 를 받아 한다.
//
// 와이어 형식(big-endian, Python 과 바이트 단위로 같다):
// - 접속 직후 Pi → 노트북: 'P'.
// - 프레임 요청: 'F', 또는 'R' + u64 기록 ID(노트북도 같은 프레임을 저장).
// - 응답: '!4sQQI' (magic, sequence, sender_ns, size) + size 바이트 JPEG. magic GSC1=거상 창, DNON=바탕화면, NONE/FAIL=본문 없음.
//   sequence 63번 비트=BATTLE_REQUEST_FLAG, 62번 비트=DESKTOP_CONTROL_FLAG(R·X 지원).
// - 커서 확인: Pi → 'X', 노트북 → '!Bii' (valid, x, y).
/*
 * [파일 개요] adapters/screen/screen_adapter.hpp
 *
 * (앱으로서 설명)
 *   앱의 "입력 2 — 노트북 화면" 의 입구. 노트북의 send_gersang.py 가 Pi(10.42.1.1:9001)에 TCP 로 접속하면,
 *   Pi 가 필요할 때만 'F' 를 보내 화면 JPEG 를 한 장씩 받아 msg::FrameReceived 로 버스에 흘린다.
 *   그 뒤 흐름: FrameReceived → interpret/vision(FrameInterpreter, OpenCV 판독) → FrameReading → decide.
 *   얼마나 자주 요청할지는 판단 계층이 msg::FramePolicy(FPS·판독 종류·기록 여부)로 정한다.
 *   또 HID 가 마우스를 옮긴 뒤 "커서가 정말 그 위치에 갔는가" 를 노트북에 'X' 로 물어 확인한다(CursorCheckRequest/Result).
 *   받음: FramePolicy, RequestReasonFrame, CursorCheckRequest, Shutdown
 *   보냄: FrameReceived, FeedStatus, LatestPreview(UI 미리보기), CursorCheckResult, LogLine
 *
 * (개발지식을 위한 설명)
 *   - 풀(pull) 방식: 송신기가 계속 밀어 보내면(push) Pi 판독이 밀려 지연이 쌓인다. 요청-응답으로 흐름 제어를 한다.
 *   - 직접 정의한 바이너리 프로토콜: Python struct 형식 '!4sQQI' 는 '!'=네트워크(big-endian), 4s=4바이트 문자열,
 *     Q=u64, Q=u64, I=u32 → 합 24바이트 헤더. 그 뒤 size 바이트 JPEG 본문(길이 접두 프레이밍, length-prefixed framing).
 *   - 기능 협상(capability negotiation): 송신기가 62번 비트를 켜서 "R·X 를 안다" 고 알릴 때만 새 명령을 쓴다.
 *     구버전 상대를 깨지 않고 프로토콜을 확장하는 일반적인 방법이다.
 *   - BSD 소켓 API: socket → bind → listen → accept → read/write. 한 번에 연결 하나만 처리한다.
 *
 * (언어/문법 설명)
 *   1ULL << 63 은 unsigned long long 1 을 63비트 왼쪽으로 민 값(최상위 비트만 1). ULL 접미사가 없으면 int 로 시프트되어 미정의 동작이다.
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>     // (언어/문법 설명) std::shared_ptr: 참조 카운트로 공유 소유하는 스마트 포인터
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"

namespace pi::adapters {

// ScreenOptions 는 화면 adapter 의 수신 주소입니다.
// Pi 의 노트북 연결용 주소(README)에만 바인드해 다른 망에서 접속하지 못하게 한다. port 0 이면 임의 포트(테스트용).
// (개발지식을 위한 설명) 0.0.0.0(모든 인터페이스) 대신 특정 IP 에 bind 하면 Wi-Fi 쪽 다른 장치가 접속할 수 없다(노출 최소화).
//   port 0 으로 bind 하면 OS 가 빈 포트를 골라 주므로 병렬 테스트끼리 포트가 겹치지 않는다.
struct ScreenOptions {
    std::string host = "10.42.1.1";
    std::uint16_t port = 9001;
    std::string shuffle_script = "../shuffle_live.py";
};

// (언어/문법 설명) screen_detail 네임스페이스: 이 adapter 의 내부 상수지만 테스트가 볼 수 있게 헤더에 둔다.
namespace screen_detail {

// kBattleRequestFlag 는 응답 sequence 의 63번 비트 플래그입니다.
// 값을 해석하지 않고 순수 프레임 번호를 얻으려고 지우기만 한다(송신기 쪽 의미는 이 저장소에서 확인되지 않는다).
inline constexpr std::uint64_t kBattleRequestFlag = 1ULL << 63;
// kDesktopControlFlag 는 송신기가 바탕화면 제어('R' 기록 요청·'X' 커서 확인)를 지원함을 알리는 62번 비트입니다.
// 구버전 송신기에 모르는 명령을 보내 스트림이 깨지지 않도록, 이 비트를 본 뒤에만 R·X 를 쓴다.
inline constexpr std::uint64_t kDesktopControlFlag = 1ULL << 62;
// kHeaderSize 는 응답 헤더 '!4sQQI' 의 바이트 수입니다(4+8+8+4).
// 송신기(send_gersang.py)와 바이트 단위로 같아야 한다.
inline constexpr std::size_t kHeaderSize = 24;
// kMaxJpeg 는 한 프레임 JPEG 최대 크기(16 MiB)입니다(receive_gersang.MAX_JPEG).
// 깨진 헤더의 size 로 거대한 버퍼를 잡지 않게 막는다.
// (개발지식을 위한 설명) 네트워크에서 온 길이 값을 그대로 믿고 메모리를 잡으면 메모리 고갈 공격/버그가 된다. 상한 검사는 필수다.
inline constexpr std::uint32_t kMaxJpeg = 16 * 1024 * 1024;
// kCursorQueueLimit 은 커서 확인 대기열 크기입니다(Python Queue(maxsize=4)).
// 송신기가 응답하지 않을 때 요청이 끝없이 쌓이지 않게 한다.
inline constexpr std::size_t kCursorQueueLimit = 4;
// kCursorTolerancePx 는 커서 일치로 보는 허용 오차(데스크톱 px)입니다.
// 좌표 반올림 정도의 차이는 일치로 본다(Python ±3).
inline constexpr int kCursorTolerancePx = 3;
// kCursorWaitGraceS 는 요청자의 마감(deadline_mono) 뒤 결과를 기다려 주는 여유(초)입니다.
// Python confirm_cursor 가 소켓 스레드 마감(0.8s)보다 0.05s 길게(0.85s) 기다리던 것과 같다.
inline constexpr double kCursorWaitGraceS = 0.05;
// kPreviewIntervalS 는 LatestPreview 를 보내는 최소 간격(초)입니다(최대 10Hz).
// UI 미리보기는 판독보다 덜 자주 그려도 되므로 버스·UI 부담을 줄인다.
inline constexpr double kPreviewIntervalS = 0.1;

}  // namespace screen_detail

// ScreenAdapter 는 노트북 화면 수신기입니다. 리슨 스레드가 연결 하나씩 받아 요청·수신을 반복합니다.
// 노트북이 계속 밀어 보내면 Pi 판독이 밀려 지연이 쌓이므로, Pi 가 필요한 때 필요한 속도로만 한 장씩 요청한다.
// 요청·응답·커서 질의가 한 소켓에서 번갈아 오가므로 모두 소켓 스레드 하나가 순서대로 한다.
/*
 * (앱으로서 설명) App 이 만든다. 스레드 2개:
 *   - 리슨 스레드(listen_loop → serve): accept 로 노트북 연결을 받아, 연결이 살아 있는 동안 요청/수신/커서 질의를 반복.
 *   - 커서 마감 스레드(cursor_deadlines): 노트북이 답하지 않아도 마감 시각에 CursorCheckResult(실패)를 내 HID 가 무한히 기다리지 않게.
 *   판단 계층의 FramePolicy 가 바뀌면 policy_token_ 이 새로 붙어, 이전 조건으로 요청한 프레임은 버린다.
 * (개발지식을 위한 설명)
 *   - 한 소켓을 한 스레드만 읽고 쓰므로 요청·응답 순서가 꼬이지 않는다(프로토콜이 순차적이라 동시성 대신 직렬화).
 *   - stop() 은 블로킹 read 에 걸린 스레드를 shutdown(2) 으로 깨운다(소켓을 닫으면 읽기가 0/오류로 돌아온다).
 *   - "결과를 정확히 한 번" 보장: 두 스레드가 같은 CursorCheck 의 결과를 낼 수 있어 atomic<bool> claimed 의
 *     exchange(true) 로 먼저 잡은 쪽만 보낸다(compare-and-swap 계열의 락 없는 한 번 실행).
 * (언어/문법 설명)
 *   - std::atomic<bool> 는 복사할 수 없어 CursorCheck 를 shared_ptr 로 공유한다.
 *   - std::atomic<bool> stopping_{false}; 처럼 중괄호 초기화를 쓴다(atomic 은 = 복사 초기화가 C++17 전에는 안 됐다).
 *   - 멤버 함수 뒤 const(bound_port() const)는 "이 함수는 객체를 바꾸지 않는다" 는 약속이다.
 */
class ScreenAdapter {
public:
    // ScreenAdapter 는 handler 를 등록하고, 주소에 바인드한 뒤 리슨 스레드와 커서 마감 스레드를 띄웁니다.
    // 바인드를 생성자에서 해 포트 충돌을 바로 알리고(FeedStatus '영상 수신 시작 실패 · …'), 테스트가 bound_port 로 포트를 안다.
    ScreenAdapter(bus::Bus& bus, ScreenOptions options);
    ~ScreenAdapter();
    ScreenAdapter(const ScreenAdapter&) = delete;
    ScreenAdapter& operator=(const ScreenAdapter&) = delete;

    // stop 은 연결을 끊고 스레드를 멈춰 join 합니다. 여러 번 불러도 된다.
    // 앱 종료 때 소켓·스레드가 남지 않게 한다.
    void stop();

    // bound_port 는 실제로 바인드한 포트입니다(바인드 실패면 0).
    // ScreenOptions.port=0 으로 띄운 테스트가 접속할 포트를 알려고 쓴다.
    // (언어/문법 설명) 클래스 안에서 본문까지 정의한 멤버 함수는 암묵적으로 inline 이다.
    std::uint16_t bound_port() const { return bound_port_; }

private:
    // Request 는 소켓 스레드가 한 번 판단에 쓰는 요청 조건입니다(Python FrameRequest).
    // token 이 객체 identity(is) 비교를 대신한다: 조건이 바뀌거나 거절 사진을 요청할 때마다 새 token 이 붙는다.
    // (앱으로서 설명) reason=true 면 "전투 거절 14" 의 증거 사진 요청이다(일반 FPS 요청보다 우선).
    struct Request {
        std::uint64_t token = 0;
        msg::FramePolicy policy;
        bool reason = false;
        std::optional<std::int64_t> reconnect;
    };

    // CursorCheck 는 커서 확인 요청 하나와 결과를 한 번만 보내기 위한 표시입니다.
    // 소켓 스레드와 마감 스레드가 함께 결과를 낼 수 있어 먼저 claim 한 쪽만 보낸다(Python Future.set_result 와 같은 목적).
    struct CursorCheck {
        msg::CursorCheckRequest request;
        std::atomic<bool> claimed{false};
    };

    // (개발지식을 위한 설명) 버스 handler 3개(엔진 스레드)는 공유 상태에 값만 적고 바로 돌아온다. 소켓 I/O 는 리슨 스레드가 한다.
    void on_policy(const msg::FramePolicy& policy);
    void on_reason(const msg::RequestReasonFrame&);  // (언어/문법 설명) 인자 이름을 생략: 메시지 내용은 안 쓰고 "왔다" 는 사실만 쓴다
    void on_cursor(const msg::CursorCheckRequest& request);
    void request_stop();

    Request current_request();  // (개발지식을 위한 설명) 락을 잡고 지금 조건의 스냅숏을 복사해 돌려준다
    void listen_loop();
    void serve(int fd);  // (개발지식을 위한 설명) fd = 파일 디스크립터. 유닉스에서 소켓도 파일처럼 정수 번호로 다룬다
    void check_cursor(int fd, const std::shared_ptr<CursorCheck>& check, bool supported);
    void cursor_deadlines();
    void finish_cursor(const std::shared_ptr<CursorCheck>& check, bool confirmed, std::optional<msg::PointI> actual,
                       std::string detail);
    void set_status(bool connected, const std::string& text);
    bool wait_stop(double seconds);  // (개발지식을 위한 설명) sleep 대신 쓰는 "중지되면 바로 깨는 대기"
    void flush_preview(bool force);

    bus::Bus& bus_;
    ScreenOptions options_;
    int listener_ = -1;  // (개발지식을 위한 설명) listen 소켓 fd. -1 은 "없음" 의 관례
    std::mutex conn_mutex_;
    int conn_fd_ = -1;                   // 지금 연결(없으면 -1). stop 이 shutdown 으로 막힌 읽기를 깨운다
    std::uint16_t bound_port_ = 0;

    std::atomic<bool> stopping_{false};
    std::mutex stop_mutex_;
    std::condition_variable stop_wake_;

    // 요청 조건(엔진 스레드가 쓰고 소켓 스레드가 읽는다).
    std::mutex mutex_;
    msg::FramePolicy policy_;
    bool has_policy_ = false;
    std::uint64_t policy_token_ = 1;
    std::optional<std::uint64_t> reason_token_;  // (앱으로서 설명) 거절 사진 요청이 걸려 있으면 그 token, 아니면 비어 있음
    std::optional<std::uint64_t> reconnect_token_;
    std::int64_t reconnect_id_ = 0;
    std::uint64_t next_token_ = 2;
    std::uint64_t connection_ = 0;      // 연결·끊김마다 1씩 오른다(Python _connection)
    std::deque<std::shared_ptr<CursorCheck>> cursor_queue_;   // 소켓 스레드가 꺼낼 대기열(최대 4)
    std::deque<std::shared_ptr<CursorCheck>> cursor_pending_; // 결과를 아직 못 낸 모든 요청(마감 스레드가 본다)
    bool status_known_ = false;
    bool status_connected_ = false;
    std::string status_text_;
    std::uint64_t status_connection_ = 0;

    std::optional<msg::ShuffleControl> shuffle_command_;  // protected by mutex_
    std::atomic<bool> cursor_connected_{false};
    std::int64_t frame_id_ = 0;          // 누적 요청 번호(소켓 스레드만 쓴다)
    msg::Bytes preview_;                 // 아직 보내지 않은 최신 미리보기
    std::int64_t preview_frame_id_ = 0;
    double preview_sent_at_ = -1e9;      // (언어/문법 설명) -1e9 는 지수 표기 실수(-10억). "아주 오래 전" 이라 첫 미리보기가 바로 나간다

    std::thread listen_thread_;
    std::thread deadline_thread_;
};

}  // namespace pi::adapters
