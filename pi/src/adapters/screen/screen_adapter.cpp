/*
 * [파일 개요] adapters/screen/screen_adapter.cpp
 *
 * (앱으로서 설명)
 *   ScreenAdapter 구현. 노트북 송신기(send_gersang.py)와의 TCP 대화를 모두 여기서 한다.
 *     생성자: 10.42.1.1:9001 에 bind/listen, 리슨 스레드·커서 마감 스레드 시작.
 *     listen_loop: 연결을 기다리고(accept) serve 로 넘기며, 끊기면 다시 기다린다.
 *     serve: [커서 질의 처리] → [지금 요청 조건 확인] → [시각이 되면 'F'/'R' 요청 → 헤더+JPEG 수신 → FrameReceived 발행] 반복.
 *     check_cursor: 'X' 를 보내 Windows 실제 커서 좌표를 받아 HID 가 옮긴 위치와 비교한다.
 *
 * (개발지식을 위한 설명)
 *   - 블로킹 소켓 + poll(2) 로 타임아웃을 구현한다: poll 로 "읽을/쓸 수 있을 때까지 최대 N ms" 기다린 뒤 recv/send.
 *   - TCP 는 메시지 경계가 없는 바이트 스트림이라 recv 가 일부만 돌려줄 수 있다. read_exact 로 정확히 n 바이트를 모은다.
 *   - 오류 처리 전략: 연결 하나의 어떤 오류든 ConnectionLost 예외로 serve 밖까지 던져 그 연결만 닫고 재대기.
 *   - TCP_NODELAY: Nagle 알고리즘을 끄고 작은 요청 바이트('F')를 바로 보낸다(지연 최소화).
 *   - 프레임 요청 속도 제어: due(다음 요청 시각)를 interval 씩 늘리되, 늦어졌으면 최대 반 간격만 당겨 몰림을 막는다.
 *
 * (언어/문법 설명)
 *   사용자 정의 예외(struct ConnectionLost : std::runtime_error), 상속 생성자(using ...::runtime_error),
 *   reinterpret_cast(소켓 주소 구조체 변환), std::erase_if(C++20), throw; (현재 예외 다시 던지기) 등이 나온다.
 */
#include "adapters/screen/screen_adapter.hpp"

#include <arpa/inet.h>
#include <netdb.h>        // (개발지식을 위한 설명) getaddrinfo: 호스트·포트 문자열 → 소켓 주소 구조체
#include <netinet/in.h>   // (개발지식을 위한 설명) sockaddr_in, ntohs 등 IPv4 주소 정의
#include <netinet/tcp.h>  // (개발지식을 위한 설명) TCP_NODELAY
#include <poll.h>         // (개발지식을 위한 설명) poll: fd 가 준비될 때까지 기다리기
#include <sys/socket.h>   // (개발지식을 위한 설명) socket/bind/listen/accept/send/recv/shutdown
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "messages/storage.hpp"
#include "adapters/screen/shuffle_process.hpp"

namespace pi::adapters {

namespace {

// ConnectionLost 는 연결 하나를 버려야 하는 오류입니다(Python EOFError·OSError·ValueError·ConnectionError).
// 이 예외는 serve 밖으로 나가 그 연결만 닫고 다음 연결을 기다리게 한다.
// (언어/문법 설명) struct 도 class 처럼 상속할 수 있다(기본 접근이 public 이라는 점만 다르다).
//   using std::runtime_error::runtime_error; 는 부모 생성자를 그대로 물려받는 "상속 생성자"(C++11)다.
struct ConnectionLost : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// kFrameTimeoutS 는 프레임 요청·응답의 소켓 타임아웃(초)입니다(Python conn.settimeout(3)).
// 송신기가 멈추면 3초 안에 연결을 끊고 다시 기다리게 한다.
constexpr double kFrameTimeoutS = 3.0;
// kCursorTimeoutS 는 커서 질의 응답 타임아웃(초)입니다(Python settimeout(.25)).
// 커서 응답은 짧아야 하므로 프레임용 3초 대신 짧게 묻는다.
constexpr double kCursorTimeoutS = 0.25;
// kCursorRetryS 는 커서가 아직 목표에 없을 때 다시 묻는 간격(초)입니다.
// 마우스 이동 보고 직후에는 Windows 커서가 아직 따라오지 않았을 수 있어 15ms 뒤 다시 묻는다.
constexpr double kCursorRetryS = 0.015;

// mono 는 지금의 steady_clock 초입니다.
// FramePolicy.record_until_mono·CursorCheckRequest.deadline_mono 와 같은 시계로 비교해야 한다.
double mono() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// wall_ns 는 지금의 epoch 나노초입니다.
// timing 의 *_wall_ns 를 노트북 쪽 송신 기록(sender_ns)과 대조하려고 벽시계로 남긴다.
std::int64_t wall_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// os_error 는 Python OSError 문구와 비슷한 "[Errno N] 설명" 을 만듭니다.
// 상태 문구·로그를 Python 판과 같은 모양으로 남기려는 것이다.
std::string os_error(int error) { return "[Errno " + std::to_string(error) + "] " + std::strerror(error); }

// wait_fd 는 fd 가 events 가 될 때까지 최대 seconds 초 기다립니다. 준비되면 true.
// 소켓 타임아웃(Python settimeout)을 poll 로 구현한다. EINTR 는 남은 시간으로 다시 기다린다.
/*
 * (개발지식을 위한 설명) poll(fds, 개수, 타임아웃ms): 반환값 >0 준비됨, 0 시간 초과, <0 오류.
 *   events 에 POLLIN(읽을 데이터 있음/상대가 닫음) 또는 POLLOUT(쓸 공간 있음)을 준다.
 *   시그널로 끊기면(EINTR) 마감 시각까지 남은 시간으로 다시 기다린다(마감 기반 재시도 패턴).
 * (언어/문법 설명) pollfd p{fd, events, 0}; 은 C 구조체를 중괄호로 필드 순서대로 초기화(집합체 초기화).
 */
bool wait_fd(int fd, short events, double seconds) {
    double deadline = mono() + seconds;
    for (;;) {
        double left = std::max(0.0, deadline - mono());
        pollfd p{fd, events, 0};
        int rc = ::poll(&p, 1, static_cast<int>(std::ceil(left * 1000)));
        if (rc > 0) return true;
        if (rc == 0) return false;
        if (errno != EINTR) throw ConnectionLost(os_error(errno));
    }
}

// send_all 은 bytes 를 모두 보냅니다(Python sendall). 타임아웃·오류면 ConnectionLost.
// 요청 바이트가 반쯤만 나가면 송신기와 프로토콜이 어긋나므로 끝까지 보내거나 연결을 버린다.
// (개발지식을 위한 설명) MSG_NOSIGNAL: 상대가 끊은 소켓에 쓸 때 SIGPIPE 시그널(기본 동작은 프로세스 종료!) 대신 EPIPE 오류를 받는다.
void send_all(int fd, const std::vector<std::uint8_t>& bytes, double timeout) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        if (!wait_fd(fd, POLLOUT, timeout)) throw ConnectionLost("timed out");
        ssize_t n = ::send(fd, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            throw ConnectionLost(os_error(errno));
        }
        sent += static_cast<std::size_t>(n);
    }
}

// read_exact 는 정확히 n 바이트를 받습니다(receive_gersang.read_exact).
// TCP recv 는 요청보다 적게 돌려줄 수 있어 헤더·본문 경계를 지키려면 다 찰 때까지 반복해야 한다.
// 상대가 닫으면 'sender disconnected', 한 번의 recv 가 timeout 초 넘게 기다리면 'timed out'.
// (개발지식을 위한 설명) recv 가 0 을 돌려주면 상대가 연결을 정상 종료(FIN)했다는 뜻이다.
// (언어/문법 설명) std::vector<std::uint8_t> data(n); 은 n 개를 0 으로 채운 벡터. 소괄호 생성자에 주의(중괄호면 원소 1개 n).
std::vector<std::uint8_t> read_exact(int fd, std::size_t n, double timeout) {
    std::vector<std::uint8_t> data(n);
    std::size_t got = 0;
    while (got < n) {
        if (!wait_fd(fd, POLLIN, timeout)) throw ConnectionLost("timed out");
        ssize_t k = ::recv(fd, data.data() + got, n - got, 0);
        if (k == 0) throw ConnectionLost("sender disconnected");
        if (k < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            throw ConnectionLost(os_error(errno));
        }
        got += static_cast<std::size_t>(k);
    }
    return data;  // (언어/문법 설명) 지역 벡터 반환은 이동(또는 복사 생략, NRVO)되어 복사 비용이 없다.
}

// get_be64 는 big-endian u64 를 읽습니다.
// 헤더의 sequence·sender_ns 가 network byte order 다.
std::uint64_t get_be64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];  // (개발지식을 위한 설명) 앞 바이트부터 8비트씩 밀어 넣는다
    return v;
}

// get_be32 는 big-endian u32 를 읽습니다.
// 헤더의 size 와 커서 응답의 x·y 가 network byte order 다.
std::uint32_t get_be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

}  // namespace

/*
 * (앱으로서 설명) 조립 때 한 번. 구독 4개 등록 → 서버 소켓 열기 → 성공하면 "노트북 연결 대기" 상태와 리슨 스레드,
 *   실패하면(포트 사용 중, 10.42.1.1 주소가 없음 등) "영상 수신 시작 실패" 상태를 UI 에 알린다. 앱은 계속 뜬다.
 * (개발지식을 위한 설명) TCP 서버 소켓 순서: getaddrinfo → socket → setsockopt(SO_REUSEADDR) → bind → listen.
 *   SO_REUSEADDR 은 앱을 재시작할 때 이전 연결의 TIME_WAIT 때문에 bind 가 실패(EADDRINUSE)하지 않게 한다.
 *   listen(fd, 1): 대기열 1 — 노트북 하나만 받는다. getsockname 으로 실제 포트(port 0 이었을 때)를 알아낸다.
 *   ntohs: network-to-host short, big-endian 포트 번호를 CPU 순서로 바꾼다.
 * (언어/문법 설명) reinterpret_cast<sockaddr*>(&bound): sockaddr_in* 를 범용 sockaddr* 로 보는 저수준 형 변환.
 *   소켓 API 가 C 식 "구조체 상속 흉내" 를 쓰기 때문에 필요하다.
 */
ScreenAdapter::ScreenAdapter(bus::Bus& bus, ScreenOptions options) : bus_(bus), options_(std::move(options)) {
    bus_.subscribe<msg::ShuffleControl>([this](const msg::ShuffleControl& command) {
        std::lock_guard lock(mutex_);
        if (cursor_connected_) shuffle_command_ = command;
        else bus_.publish(msg::ShuffleFinished{command.round, 0, "노트북 화면 연결 끊김"});
    });
    bus_.subscribe<msg::FramePolicy>([this](const msg::FramePolicy& m) { on_policy(m); });
    bus_.subscribe<msg::RequestReasonFrame>([this](const msg::RequestReasonFrame& m) { on_reason(m); });
    bus_.subscribe<msg::RequestReconnectFrame>([this](const msg::RequestReconnectFrame& m) {
        std::lock_guard lock(mutex_);
        reconnect_token_ = next_token_++;
        reconnect_id_ = m.id;
    });
    bus_.subscribe<msg::CursorCheckRequest>([this](const msg::CursorCheckRequest& m) { on_cursor(m); });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { request_stop(); });

    std::string failure;
    addrinfo hints{};
    hints.ai_family = AF_INET;        // (개발지식을 위한 설명) IPv4
    hints.ai_socktype = SOCK_STREAM;  // (개발지식을 위한 설명) TCP
    hints.ai_flags = AI_PASSIVE;      // (개발지식을 위한 설명) 서버용(bind 할) 주소
    addrinfo* found = nullptr;
    std::string port = std::to_string(options_.port);
    int rc = ::getaddrinfo(options_.host.empty() ? nullptr : options_.host.c_str(), port.c_str(), &hints, &found);
    if (rc != 0) {
        failure = std::string("[Errno ") + std::to_string(rc) + "] " + gai_strerror(rc);
    } else {
        int fd = ::socket(found->ai_family, found->ai_socktype | SOCK_CLOEXEC, found->ai_protocol);
        int one = 1;
        if (fd < 0) {
            failure = os_error(errno);
        } else if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
                   ::bind(fd, found->ai_addr, found->ai_addrlen) != 0 || ::listen(fd, 1) != 0) {
            failure = os_error(errno);
            ::close(fd);
        } else {
            sockaddr_in bound{};
            socklen_t length = sizeof bound;
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &length);
            bound_port_ = ntohs(bound.sin_port);
            listener_ = fd;
        }
        ::freeaddrinfo(found);  // (개발지식을 위한 설명) getaddrinfo 가 할당한 결과 목록 해제
    }
    if (listener_ < 0) {
        // Python run 의 바깥 except OSError 와 같다: 상태 문구로 알리고 수신하지 않는다.
        set_status(false, "영상 수신 시작 실패 · " + failure);
        bus_.publish(msg::LogLine{"영상 수신 시작 실패 · " + failure, "screen"});
    } else {
        set_status(false, "노트북 연결 대기");
        listen_thread_ = std::thread([this] { listen_loop(); });
    }
    deadline_thread_ = std::thread([this] { cursor_deadlines(); });  // (앱으로서 설명) 수신 실패여도 커서 확인 요청에 "미연결" 로 답해야 하므로 항상 띄운다
}

ScreenAdapter::~ScreenAdapter() { stop(); }

void ScreenAdapter::stop() {
    request_stop();
    if (listen_thread_.joinable()) listen_thread_.join();
    if (deadline_thread_.joinable()) deadline_thread_.join();
    if (listener_ >= 0) {
        ::close(listener_);
        listener_ = -1;
    }
}

// request_stop 은 멈춤 표시를 세우고 막혀 있는 대기·읽기를 깨웁니다(Python feed.stop.set()).
// msg::Shutdown 에서도 불리므로 join 하지 않는다(엔진 스레드를 막지 않게).
/*
 * (개발지식을 위한 설명) 빈 블록 { lock_guard lock(stop_mutex_); } 는 "잃어버린 깨움(lost wakeup)" 방지용이다.
 *   대기 쪽이 조건(stopping_)을 확인한 직후·잠들기 직전 사이에 notify 가 오면 놓칠 수 있는데,
 *   같은 mutex 를 한 번 잡았다 풀면 대기 쪽이 확실히 잠든 뒤(또는 확인 전)에 notify 하게 된다.
 *   shutdown(SHUT_RDWR) 은 다른 스레드의 블로킹 recv/poll 을 즉시 깨운다(close 와 달리 fd 번호 재사용 위험이 없다).
 */
void ScreenAdapter::request_stop() {
    stopping_ = true;  // (언어/문법 설명) atomic<bool> 에 대입은 원자적 store
    {
        std::lock_guard lock(stop_mutex_);
    }
    stop_wake_.notify_all();
    std::lock_guard lock(conn_mutex_);
    if (conn_fd_ >= 0) ::shutdown(conn_fd_, SHUT_RDWR);
}

// wait_stop 은 최대 seconds 초 기다리고, 그 사이 멈춤이 요청되면 true 를 돌려줍니다(Python stop.wait).
// 요청 간격 대기 중에도 종료에 바로 반응하게 한다.
// (언어/문법 설명) wait_for(lock, 시간, 조건자): 조건이 참이 되거나 시간이 지나면 깨어 조건자의 결과를 돌려준다.
//   stopping_.load() 는 atomic 값을 원자적으로 읽는다.
bool ScreenAdapter::wait_stop(double seconds) {
    std::unique_lock lock(stop_mutex_);
    return stop_wake_.wait_for(lock, std::chrono::duration<double>(std::max(0.0, seconds)),
                               [this] { return stopping_.load(); });
}

// on_policy 는 판단 계층의 새 요청 조건을 받습니다(Python FrameInterpretation.configure 의 요청 부분).
// policy_id 가 바뀔 때만 새 token 을 붙여, 같은 조건에서는 진행 중인 한 장 요청(once)이 다시 나가지 않게 한다.
// (앱으로서 설명) 예: 필드에서 전투로 바뀌면 판단 계층이 FPS 10·판독 Pattern 인 새 FramePolicy 를 보낸다.
void ScreenAdapter::on_policy(const msg::FramePolicy& policy) {
    std::lock_guard lock(mutex_);
    if (!has_policy_ || policy.policy_id != policy_.policy_id) policy_token_ = next_token_++;  // (언어/문법 설명) 후위 증가: 현재 값을 쓰고 그 뒤 1 올린다
    has_policy_ = true;
    policy_ = policy;
}

// on_reason 은 전투 거절 14 사진 한 장을 다음 요청으로 겁니다(Python request_reason).
// 부를 때마다 새 요청이라 이전 사진 요청이 이미 채워졌어도 한 장을 더 받는다.
void ScreenAdapter::on_reason(const msg::RequestReasonFrame&) {
    std::lock_guard lock(mutex_);
    reason_token_ = next_token_++;
}

// on_cursor 는 커서 확인 요청을 대기열에 넣습니다(Python confirm_cursor 의 put_nowait).
// 대기열이 차 있으면 기다리지 않고 바로 실패를 돌려준다. 결과는 소켓 스레드나 마감 스레드가 정확히 한 번 보낸다.
/*
 * (앱으로서 설명) HID 실행 스레드가 마우스를 goto 로 옮긴 뒤 클릭 전에 보내는 요청. "정말 그 자리에 커서가 있나?"
 *   확인되지 않으면 HID 는 클릭하지 않고 cursor_unconfirmed 로 끝낸다(엉뚱한 곳 클릭 방지).
 * (언어/문법 설명) std::make_shared<CursorCheck>() 는 객체와 참조 카운트를 한 번의 할당으로 만드는 권장 방식이다.
 *   같은 shared_ptr 를 두 큐(cursor_queue_, cursor_pending_)에 넣어 한 객체를 공유한다.
 */
void ScreenAdapter::on_cursor(const msg::CursorCheckRequest& request) {
    auto check = std::make_shared<CursorCheck>();
    check->request = request;
    {
        std::lock_guard lock(mutex_);
        if (cursor_queue_.size() < screen_detail::kCursorQueueLimit) {
            cursor_queue_.push_back(check);
            cursor_pending_.push_back(check);
            return;
        }
    }
    finish_cursor(check, false, std::nullopt, "커서 확인 대기열이 가득 참");
}

// current_request 는 소켓 스레드가 지금 보낼 요청 조건입니다(Python request()).
// 거절 사진 요청이 걸려 있으면 일반 요청보다 먼저 사진 한 장이 오게 그것을 돌려준다.
// (언어/문법 설명) 반환형 ScreenAdapter::Request: 클래스 밖에서 정의할 때 중첩 타입은 클래스 이름으로 한정해야 한다.
//   *reason_token_ 은 optional 안의 값을 꺼내는 역참조 연산자다.
ScreenAdapter::Request ScreenAdapter::current_request() {
    std::lock_guard lock(mutex_);
    if (reason_token_) {
        Request request;
        request.token = *reason_token_;
        request.policy.policy_id = policy_.policy_id;
        request.policy.rate = 1;
        request.reason = true;
        return request;
    }
    if (reconnect_token_) {
        Request request{};
        request.token = *reconnect_token_;
        request.policy.rate = 1;
        request.reconnect = reconnect_id_;
        return request;
    }
    return Request{policy_token_, policy_, false, std::nullopt};
}

// set_status 는 연결 상태 문구가 바뀌었을 때만 FeedStatus 를 보냅니다.
// 같은 문구를 반복해 보내 UI·진단이 불필요하게 갱신되지 않게 한다.
// (앱으로서 설명) FeedStatus 는 UI 상단의 "노트북 연결됨/대기" 표시와, 해석·판단 계층의 연결 세대 확인에 쓰인다.
void ScreenAdapter::set_status(bool connected, const std::string& text) {
    std::uint64_t connection = 0;
    {
        std::lock_guard lock(mutex_);
        connection = connection_;
        // 연결 세대가 바뀌면 문구가 같아도 보낸다(해석 계층이 끊긴 연결의 늦은 프레임을 세대로 버린다).
        if (status_known_ && status_connected_ == connected && status_text_ == text
            && status_connection_ == connection) return;
        status_known_ = true;
        status_connected_ = connected;
        status_text_ = text;
        status_connection_ = connection;
    }
    bus_.publish(msg::FeedStatus{connected, text, connection});
}

// flush_preview 는 미리보기 JPEG 가 있고 마지막 전송 뒤 0.1초가 지났으면 LatestPreview 로 보냅니다.
// 20 FPS 로 받아도 UI 에는 최대 10Hz 로만 보내되, 마지막 한 장은 늦게라도 보낸다.
// (개발지식을 위한 설명) 스로틀링(throttling): 빠른 이벤트를 일정 간격으로 솎아 소비자 부담을 줄인다.
// (언어/문법 설명) preview_ 는 shared_ptr(msg::Bytes)라 if (!preview_) 로 비었는지 보고, reset() 으로 비운다.
void ScreenAdapter::flush_preview(bool force) {
    if (!preview_) return;
    double now = mono();
    if (!force && now - preview_sent_at_ < screen_detail::kPreviewIntervalS) return;
    preview_sent_at_ = now;
    bus_.publish(msg::LatestPreview{std::move(preview_), preview_frame_id_});
    preview_.reset();
}

// listen_loop 는 리슨 스레드 본문으로, 연결을 받아 serve 하고 끊기면 다시 기다리기를 멈출 때까지 반복합니다(Python run).
// 송신기 재시작·네트워크 끊김이 앱 재시작 없이 회복되게, 연결 하나의 오류는 그 연결만 버린다.
/*
 * (앱으로서 설명) 노트북 송신기를 껐다 켜도 Pi 앱은 그대로 두면 된다 — 이 루프가 다시 받아 준다.
 * (개발지식을 위한 설명) accept 를 바로 부르면 무한히 막혀 종료에 반응하지 못하므로, poll 0.3초로 기다렸다가
 *   준비됐을 때만 accept4 한다. accept4 는 accept + 플래그(SOCK_CLOEXEC)를 한 번에 설정하는 리눅스 함수다.
 *   연결이 끝나면 connection_ 세대를 올려 끊긴 연결의 늦은 프레임을 다른 계층이 버리게 한다.
 */
void ScreenAdapter::listen_loop() {
    while (!stopping_) {
        bool ready = false;
        try {
            // 0.3초마다 풀어 멈춤을 확인한다.
            ready = wait_fd(listener_, POLLIN, 0.3);
        } catch (const std::exception&) {
            ready = false;
        }
        if (!ready) continue;
        int fd = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // (개발지식을 위한 설명) Nagle 끄기: 1바이트 요청도 즉시 전송
        {
            std::lock_guard lock(conn_mutex_);
            conn_fd_ = fd;
            if (stopping_) ::shutdown(fd, SHUT_RDWR);
        }
        std::string error;
        try {
            serve(fd);
        } catch (const std::exception& e) {
            error = e.what();
        }
        {
            std::lock_guard lock(conn_mutex_);
            conn_fd_ = -1;
            ::close(fd);
        }
        flush_preview(true);
        cursor_connected_ = false;
        {
            // 이전 연결의 프레임이 새 연결과 섞이지 않게 세대를 올린다(Python disconnected).
            std::lock_guard lock(mutex_);
            ++connection_;
            shuffle_command_.reset();
        }
        if (!error.empty() && !stopping_) bus_.publish(msg::LogLine{"노트북 화면 연결 끊김 · " + error, "screen"});
        set_status(false, "노트북 연결 대기");
    }
}

// check_cursor 는 커서 위치를 마감까지 반복 질의하고 결과를 보냅니다(Python check_desktop_cursor).
// supported 가 false(구버전 송신기)면 묻지 않고 바로 실패를 돌려준다. 소켓 오류는 결과를 보낸 뒤 다시 던져 연결을 끊는다.
/*
 * (앱으로서 설명) 'X' → 응답 9바이트 '!Bii'(valid 1B, x 4B, y 4B). 목표와 ±3px 이내면 확인 성공.
 *   아직 커서가 안 따라왔으면 15ms 뒤 다시 묻고, 마감(deadline_mono)이 지나면 "응답 시간 초과" 로 실패.
 * (언어/문법 설명)
 *   - send_all(fd, {'X'}, ...) 의 {'X'} 는 중괄호로 vector<uint8_t> 임시 객체를 만든다(initializer_list).
 *   - static_cast<std::int32_t>(get_be32(...)) 로 부호 없는 32비트를 부호 있는 값으로 해석(음수 좌표 가능).
 *   - catch 블록 안의 throw; 는 잡은 예외를 그대로 다시 던진다(결과는 보내고 연결 끊기는 바깥에 맡긴다).
 */
void ScreenAdapter::check_cursor(int fd, const std::shared_ptr<CursorCheck>& check, bool supported) {
    const auto& request = check->request;
    bool matched = false;
    std::optional<msg::PointI> actual;
    std::string detail = supported ? "커서 응답 시간 초과" : "송신기가 커서 확인을 지원하지 않음";
    try {
        while (supported && !stopping_ && mono() < request.deadline_mono) {
            send_all(fd, {'X'}, kCursorTimeoutS);
            auto reply = read_exact(fd, 9, kCursorTimeoutS);
            bool valid = reply[0] != 0;
            int x = static_cast<std::int32_t>(get_be32(reply.data() + 1));
            int y = static_cast<std::int32_t>(get_be32(reply.data() + 5));
            matched = valid && std::abs(request.target.x - x) <= screen_detail::kCursorTolerancePx &&
                      std::abs(request.target.y - y) <= screen_detail::kCursorTolerancePx;
            if (valid) {
                actual = msg::PointI{x, y};
                detail = "Windows 실제 커서 (" + std::to_string(x) + "," + std::to_string(y) + ")";
            } else {
                detail = "Windows 커서 위치 조회 실패";
            }
            // 위치 조회 자체가 실패하면 다시 물어도 같을 것으로 보고 멈춘다.
            if (matched || !valid) break;
            wait_stop(kCursorRetryS);
        }
    } catch (const std::exception& error) {
        finish_cursor(check, matched, actual, std::string("노트북 커서 응답 수신 실패 · ") + error.what());
        throw;
    }
    finish_cursor(check, matched, actual, detail);
}

// finish_cursor 는 커서 확인 결과를 한 번만 보냅니다.
// 소켓 스레드와 마감 스레드가 같은 요청의 결과를 동시에 낼 수 있어 먼저 claim 한 쪽만 보낸다.
// (언어/문법 설명) atomic::exchange(true) 는 값을 true 로 바꾸면서 "이전 값" 을 원자적으로 돌려준다.
//   이전 값이 false 였던 단 한 스레드만 통과한다(락 없는 1회 실행 보장).
void ScreenAdapter::finish_cursor(const std::shared_ptr<CursorCheck>& check, bool confirmed,
                                  std::optional<msg::PointI> actual, std::string detail) {
    if (check->claimed.exchange(true)) return;
    msg::CursorCheckResult result;
    result.sequence_id = check->request.sequence_id;  // (앱으로서 설명) HID 가 (sequence_id, step) 으로 자기 요청의 답인지 확인한다
    result.step = check->request.step;
    result.confirmed = confirmed;
    result.actual = actual;
    result.detail = std::move(detail);
    bus_.publish(std::move(result));
}

// cursor_deadlines 는 마감 스레드 본문으로, 마감 + 0.05초가 지나도록 결과가 없는 커서 확인을 실패로 끝냅니다.
// Python confirm_cursor 의 Future 타임아웃(0.85s)과 같다. 송신기가 없거나 응답하지 않아도 HID 가 결과를 반드시 받게 한다.
// 마감이 지난 요청도 대기열에서는 빼지 않는다(Python 과 같다: 소켓 스레드가 다음에 꺼내 버린다).
/*
 * (개발지식을 위한 설명) 감시자(watchdog) 스레드 패턴: 10ms 마다 깨어 마감이 지난 요청을 찾는다.
 *   만료 목록을 락 안에서 모으고, 버스 발행(finish_cursor)은 락 밖에서 한다(락을 쥔 채 외부 호출을 하지 않는 원칙).
 * (언어/문법 설명) std::erase_if(컨테이너, 조건자)는 C++20 함수로, 조건이 참인 원소를 지운다(erase-remove 관용구 대체).
 *   람다 [&] 는 now·expired 를 참조로 캡처한다.
 */
void ScreenAdapter::cursor_deadlines() {
    while (!wait_stop(0.01)) {
        std::vector<std::shared_ptr<CursorCheck>> expired;
        double now = mono();
        {
            std::lock_guard lock(mutex_);
            std::erase_if(cursor_pending_, [&](const std::shared_ptr<CursorCheck>& check) {
                if (check->claimed) return true;
                if (now >= check->request.deadline_mono + screen_detail::kCursorWaitGraceS) {
                    expired.push_back(check);
                    return true;
                }
                return false;
            });
        }
        for (const auto& check : expired)
            finish_cursor(check, false, std::nullopt,
                          cursor_connected_ ? "노트북 커서 응답 시간 초과" : "노트북 송신기 미연결");
    }
}

// serve 는 연결 하나에서 요청 조건에 맞춰 프레임을 한 장씩 요청·수신하고, 사이사이 커서 확인을 처리합니다(Python serve).
// 첫 응답 전(negotiated=false)에는 송신기 기능을 모르므로 R·X 를 보내지 않고, rate 0 이어도 한 장은 받아 플래그를 확인한다.
/*
 * (앱으로서 설명) 화면 수신의 심장. 한 반복(iteration):
 *   1) 미리보기 정리, 커서 확인 요청이 있으면 먼저 처리(HID 가 기다리는 중이라 우선)
 *   2) 현재 요청 조건(token, FPS, 기록) 읽기. rate 0(쉼)이거나 한 장 요청이 이미 채워졌으면 25ms 쉬고 다시
 *   3) due 시각까지 기다림 → 'F' 또는 'R'+기록ID(u64 big-endian 8바이트) 전송
 *   4) 24바이트 헤더 수신 → magic/sequence/sender_ns/size 해석 → JPEG 본문 수신
 *   5) FrameReceived(policy_id·connection·jpeg·timing) 발행. 거절 사진(reason)은 걸린 요청과 맞을 때만 발행.
 * (개발지식을 위한 설명)
 *   - token 비교로 "기다리는 사이 조건이 바뀌었나" 를 확인하고, 바뀌었으면 처음부터 다시 판단한다(낡은 결정 방지).
 *   - 비트 마스크: wire_sequence & ~(플래그들) 로 상위 두 비트를 지워 순수 번호를 얻는다(~ 는 비트 반전).
 *   - timing 필드(요청·수신 시각, sender_ns)는 지연 분석용 계측(instrumentation)이다.
 * (언어/문법 설명)
 *   - std::string magic(header.begin(), header.begin() + 4); 반복자 구간으로 문자열 생성.
 *   - auto& timing = frame.timing; 참조 별칭으로 긴 이름을 줄여 필드를 채운다.
 *   - for (int shift = 56; shift >= 0; shift -= 8) 로 u64 를 상위 바이트부터 8개로 쪼갠다(big-endian 직렬화).
 */
void ScreenAdapter::serve(int fd) {
    send_all(fd, {'P'}, kFrameTimeoutS);  // (앱으로서 설명) 인사 바이트 'P'. 송신기가 Pi 와 연결됐음을 안다
    std::int64_t shuffle_round = 0;
    ShuffleProcess shuffle;
    double next_shuffle_warning = 0;
    double normal_due = 0;
    std::optional<std::uint64_t> normal_token;
    cursor_connected_ = true;
    std::uint64_t connection = 0;
    {
        std::lock_guard lock(mutex_);
        connection = ++connection_;
    }
    set_status(true, "노트북 연결됨");
    // once: 한 장(rate 1) 요청이 이미 채워진 요청 token. 같은 요청에 두 장째를 보내지 않게 한다.
    std::optional<std::uint64_t> once;
    // due: 다음 프레임을 요청할 mono 시각(0 이면 아직 없음).
    double due = 0;
    bool negotiated = false;
    bool desktop_control = false;
    while (!stopping_) {
        flush_preview(false);
        if (negotiated) {
            std::shared_ptr<CursorCheck> check;
            {
                std::lock_guard lock(mutex_);
                if (!cursor_queue_.empty()) {
                    check = cursor_queue_.front();
                    cursor_queue_.pop_front();
                }
            }
            if (check) check_cursor(fd, check, desktop_control);
        }
        std::optional<msg::ShuffleControl> shuffle_request;
        {
            std::lock_guard lock(mutex_);
            shuffle_request.swap(shuffle_command_);
        }
        if (shuffle_request) {
            shuffle.stop();
            shuffle_round = shuffle_request->round;
            if (!shuffle_request->start) {
                bus_.publish(msg::ShuffleFinished{shuffle_round, 0, "셔플 중지"});
            } else {
                try {
                    bus_.publish(msg::LogLine{"셔플 실행 요청 · /usr/bin/python3 " + options_.shuffle_script +
                                              " --source -", "screen"});
                    shuffle.start(options_.shuffle_script);
                    next_shuffle_warning = 0;
                    bus_.publish(msg::LogLine{"셔플 Python 프로세스 시작 · 화면 전송 대기", "screen"});
                } catch (const std::exception& error) {
                    bus_.publish(msg::ShuffleFinished{shuffle_round, 0, error.what()});
                }
            }
        }
        std::string shuffle_error;
        if (auto result = shuffle.poll_result(shuffle_error))
            bus_.publish(msg::ShuffleFinished{shuffle_round, *result, shuffle_error});
        Request request = current_request();
        const auto& policy = request.policy;
        int rate = negotiated ? policy.rate : (policy.rate ? policy.rate : 1);
        // 기록 구간이 끝났는데 판단 계층이 아직 조건을 안 바꿨으면, 기록용 FPS 대신 전투 판독(10 FPS) 또는 쉼으로 내린다.
        if (negotiated && policy.recording && mono() >= policy.record_until_mono)
            rate = policy.mode != msg::ReadingMode::None ? 10 : 0;
        const int normal_rate = rate;
        const bool normal_enabled = rate > 0 && (rate != 1 || once != request.token);
        if (shuffle.running()) rate = std::max(rate, 20);
        if (!shuffle.running() && !normal_enabled) {
            // 요청하지 않는 동안 송신기가 보내는 것은 없어야 한다. 읽을 것이 생기면 끊김(EOF)이거나 프로토콜 위반이다.
            if (wait_fd(fd, POLLIN, 0.025)) throw ConnectionLost("Unexpected stream or disconnect");
            continue;
        }
        // 다음 요청 시각까지 최대 0.1초 단위로 기다려, 그 사이 조건 변경·커서 확인에 빨리 반응한다.
        if (wait_stop(std::min(0.1, due - mono()))) break;
        // 기다리는 동안 요청이 바뀌었으면 새 조건으로 처음부터 다시 판단한다.
        if (request.token != current_request().token) continue;
        double scheduled_at = due != 0 ? due : mono();
        double requested_at = mono();
        const bool deliver_normal = normal_enabled &&
            (normal_rate == rate || normal_token != request.token || requested_at + 0.002 >= normal_due);
        ++frame_id_;
        // 한 장 요청(rate 1)은 10 FPS 간격으로 잡는다.
        double interval = 1.0 / (rate == 1 ? 10 : rate);
        // 늦어진 만큼 따라잡되 최대 반 간격만 당겨, 지연 뒤 요청이 몰려 나가지 않게 한다.
        due = std::max(due, requested_at - interval / 2) + interval;
        bool record = policy.recording && requested_at < policy.record_until_mono && desktop_control;
        std::int64_t request_wall_ns = wall_ns();
        std::vector<std::uint8_t> command{static_cast<std::uint8_t>(record ? 'R' : 'F')};
        if (record) {
            auto id = static_cast<std::uint64_t>(*policy.recording);
            for (int shift = 56; shift >= 0; shift -= 8) command.push_back(static_cast<std::uint8_t>(id >> shift));
        }
        send_all(fd, command, kFrameTimeoutS);
        auto header = read_exact(fd, screen_detail::kHeaderSize, kFrameTimeoutS);
        // (개발지식을 위한 설명) 헤더 배치: [0..3] magic, [4..11] sequence, [12..19] sender_ns, [20..23] size
        std::string magic(header.begin(), header.begin() + 4);
        std::uint64_t wire_sequence = get_be64(header.data() + 4);
        std::uint64_t sender_ns = get_be64(header.data() + 12);
        std::uint32_t size = get_be32(header.data() + 20);
        desktop_control = (wire_sequence & screen_detail::kDesktopControlFlag) != 0;
        negotiated = true;
        std::uint64_t sequence = wire_sequence & ~(screen_detail::kBattleRequestFlag | screen_detail::kDesktopControlFlag);
        msg::Bytes jpeg;
        std::string detail;
        if (size == 0 && (magic == "NONE" || magic == "FAIL")) {
            detail = magic == "NONE" ? "거상 창 없음" : "화면 캡처 대기";
        } else {
            // 알 수 없는 magic·크기는 스트림 동기가 깨진 것이라 연결을 끊는다.
            if ((magic != "GSC1" && magic != "DNON") || size == 0 || size > screen_detail::kMaxJpeg)
                throw ConnectionLost("Invalid frame");
            jpeg = msg::make_bytes(read_exact(fd, size, kFrameTimeoutS));
            detail = magic == "DNON" ? "거상 창 없음" : "화면 수신 중";
            // 본문이 온 경우에만 한 장 요청이 채워진 것으로 본다. NONE/FAIL 이면 다음 주기에 다시 요청한다.
            if (deliver_normal) once = request.token;
        }
        if (shuffle.running() && (!jpeg || magic == "DNON") && requested_at >= next_shuffle_warning) {
            bus_.publish(msg::LogLine{"셔플 화면 확인 필요 · " + detail, "screen"});
            next_shuffle_warning = requested_at + 3;
        }
        if (shuffle.running() && jpeg) {
            try {
                shuffle.offer(jpeg);
            } catch (const std::exception& error) {
                shuffle.stop();
                bus_.publish(msg::ShuffleFinished{shuffle_round, 0, error.what()});
            }
        }
        if (!deliver_normal) continue;
        normal_token = request.token;
        normal_due = requested_at + 1.0 / std::max(1, normal_rate);
        msg::FrameReceived frame;
        frame.policy_id = policy.policy_id;    // (앱으로서 설명) 어떤 요청 조건으로 받은 프레임인지(판독·판단이 낡은 것을 거른다)
        frame.connection = connection;
        frame.jpeg = jpeg;
        frame.game_visible = magic == "GSC1";  // (앱으로서 설명) 거상 창이 보이는 화면인지
        frame.detail = detail;
        frame.requested_at = requested_at;
        frame.reason = request.reason;
        auto& timing = frame.timing;
        timing.frame_id = frame_id_;
        timing.sequence = static_cast<std::int64_t>(sequence);
        timing.sender_ns = static_cast<std::int64_t>(sender_ns);
        timing.bytes = size;
        timing.expected_fps = normal_rate;
        timing.scheduled_at = scheduled_at;
        timing.received_at = mono();
        timing.request_wall_ns = request_wall_ns;
        timing.received_wall_ns = wall_ns();
        timing.frame_request = record ? "R" : "F";
        if (jpeg) {
            preview_ = jpeg;  // (개발지식을 위한 설명) shared_ptr 복사: JPEG 바이트는 공유되고 참조 카운트만 오른다
            preview_frame_id_ = frame_id_;
        }
        if (request.reconnect) {
            std::lock_guard lock(mutex_);
            if (reconnect_token_ == request.token) {
                reconnect_token_.reset();
                frame.reconnect = request.reconnect;
                bus_.publish(std::move(frame));
            }
        } else if (request.reason) {
            // 지금 걸려 있는 거절 사진 요청과 같은 연결의 본문 있는 응답만 받는다. 그 밖의 거절 사진 응답은 버린다(Python offer).
            bool accept = false;
            {
                std::lock_guard lock(mutex_);
                accept = jpeg && reason_token_ == request.token && connection == connection_;
                if (accept) reason_token_.reset();
            }
            if (accept) bus_.publish(std::move(frame));
        } else {
            // 기록 구간 안에서 요청한 본문 있는 프레임만 기록 표시를 붙인다(저장 adapter 가 보관한다).
            if (policy.recording && jpeg && requested_at < policy.record_until_mono) frame.recording = policy.recording;
            bus_.publish(std::move(frame));
        }
        flush_preview(false);
    }
}

}  // namespace pi::adapters
