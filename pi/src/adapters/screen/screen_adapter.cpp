#include "adapters/screen/screen_adapter.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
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

namespace pi::adapters {

namespace {

// ConnectionLost 는 연결 하나를 버려야 하는 오류입니다(Python EOFError·OSError·ValueError·ConnectionError).
// 이 예외는 serve 밖으로 나가 그 연결만 닫고 다음 연결을 기다리게 한다.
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
    return data;
}

// get_be64 는 big-endian u64 를 읽습니다.
// 헤더의 sequence·sender_ns 가 network byte order 다.
std::uint64_t get_be64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

// get_be32 는 big-endian u32 를 읽습니다.
// 헤더의 size 와 커서 응답의 x·y 가 network byte order 다.
std::uint32_t get_be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

}  // namespace

ScreenAdapter::ScreenAdapter(bus::Bus& bus, ScreenOptions options) : bus_(bus), options_(std::move(options)) {
    bus_.subscribe<msg::FramePolicy>([this](const msg::FramePolicy& m) { on_policy(m); });
    bus_.subscribe<msg::RequestReasonFrame>([this](const msg::RequestReasonFrame& m) { on_reason(m); });
    bus_.subscribe<msg::CursorCheckRequest>([this](const msg::CursorCheckRequest& m) { on_cursor(m); });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { request_stop(); });

    std::string failure;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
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
        ::freeaddrinfo(found);
    }
    if (listener_ < 0) {
        // Python run 의 바깥 except OSError 와 같다: 상태 문구로 알리고 수신하지 않는다.
        set_status(false, "영상 수신 시작 실패 · " + failure);
        bus_.publish(msg::LogLine{"영상 수신 시작 실패 · " + failure, "screen"});
    } else {
        set_status(false, "노트북 연결 대기");
        listen_thread_ = std::thread([this] { listen_loop(); });
    }
    deadline_thread_ = std::thread([this] { cursor_deadlines(); });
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
void ScreenAdapter::request_stop() {
    stopping_ = true;
    {
        std::lock_guard lock(stop_mutex_);
    }
    stop_wake_.notify_all();
    std::lock_guard lock(conn_mutex_);
    if (conn_fd_ >= 0) ::shutdown(conn_fd_, SHUT_RDWR);
}

// wait_stop 은 최대 seconds 초 기다리고, 그 사이 멈춤이 요청되면 true 를 돌려줍니다(Python stop.wait).
// 요청 간격 대기 중에도 종료에 바로 반응하게 한다.
bool ScreenAdapter::wait_stop(double seconds) {
    std::unique_lock lock(stop_mutex_);
    return stop_wake_.wait_for(lock, std::chrono::duration<double>(std::max(0.0, seconds)),
                               [this] { return stopping_.load(); });
}

// on_policy 는 판단 계층의 새 요청 조건을 받습니다(Python FrameInterpretation.configure 의 요청 부분).
// policy_id 가 바뀔 때만 새 token 을 붙여, 같은 조건에서는 진행 중인 한 장 요청(once)이 다시 나가지 않게 한다.
void ScreenAdapter::on_policy(const msg::FramePolicy& policy) {
    std::lock_guard lock(mutex_);
    if (!has_policy_ || policy.policy_id != policy_.policy_id) policy_token_ = next_token_++;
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
    return Request{policy_token_, policy_, false};
}

// set_status 는 연결 상태 문구가 바뀌었을 때만 FeedStatus 를 보냅니다.
// 같은 문구를 반복해 보내 UI·진단이 불필요하게 갱신되지 않게 한다.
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
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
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
        }
        if (!error.empty() && !stopping_) bus_.publish(msg::LogLine{"노트북 화면 연결 끊김 · " + error, "screen"});
        set_status(false, "노트북 연결 대기");
    }
}

// check_cursor 는 커서 위치를 마감까지 반복 질의하고 결과를 보냅니다(Python check_desktop_cursor).
// supported 가 false(구버전 송신기)면 묻지 않고 바로 실패를 돌려준다. 소켓 오류는 결과를 보낸 뒤 다시 던져 연결을 끊는다.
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
void ScreenAdapter::finish_cursor(const std::shared_ptr<CursorCheck>& check, bool confirmed,
                                  std::optional<msg::PointI> actual, std::string detail) {
    if (check->claimed.exchange(true)) return;
    msg::CursorCheckResult result;
    result.sequence_id = check->request.sequence_id;
    result.step = check->request.step;
    result.confirmed = confirmed;
    result.actual = actual;
    result.detail = std::move(detail);
    bus_.publish(std::move(result));
}

// cursor_deadlines 는 마감 스레드 본문으로, 마감 + 0.05초가 지나도록 결과가 없는 커서 확인을 실패로 끝냅니다.
// Python confirm_cursor 의 Future 타임아웃(0.85s)과 같다. 송신기가 없거나 응답하지 않아도 HID 가 결과를 반드시 받게 한다.
// 마감이 지난 요청도 대기열에서는 빼지 않는다(Python 과 같다: 소켓 스레드가 다음에 꺼내 버린다).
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
void ScreenAdapter::serve(int fd) {
    send_all(fd, {'P'}, kFrameTimeoutS);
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
        Request request = current_request();
        const auto& policy = request.policy;
        int rate = negotiated ? policy.rate : (policy.rate ? policy.rate : 1);
        // 기록 구간이 끝났는데 판단 계층이 아직 조건을 안 바꿨으면, 기록용 FPS 대신 전투 판독(10 FPS) 또는 쉼으로 내린다.
        if (negotiated && policy.recording && mono() >= policy.record_until_mono)
            rate = policy.mode != msg::ReadingMode::None ? 10 : 0;
        if (rate == 0 || (rate == 1 && once == request.token)) {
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
            once = request.token;
        }
        msg::FrameReceived frame;
        frame.policy_id = policy.policy_id;
        frame.connection = connection;
        frame.jpeg = jpeg;
        frame.game_visible = magic == "GSC1";
        frame.detail = detail;
        frame.requested_at = requested_at;
        frame.reason = request.reason;
        auto& timing = frame.timing;
        timing.frame_id = frame_id_;
        timing.sequence = static_cast<std::int64_t>(sequence);
        timing.sender_ns = static_cast<std::int64_t>(sender_ns);
        timing.bytes = size;
        timing.expected_fps = rate;
        timing.scheduled_at = scheduled_at;
        timing.received_at = mono();
        timing.request_wall_ns = request_wall_ns;
        timing.received_wall_ns = wall_ns();
        timing.frame_request = record ? "R" : "F";
        if (jpeg) {
            preview_ = jpeg;
            preview_frame_id_ = frame_id_;
        }
        if (request.reason) {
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
