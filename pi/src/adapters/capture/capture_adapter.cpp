/*
 * [파일 개요] adapters/capture/capture_adapter.cpp
 *
 * (앱으로서 설명)
 *   CaptureAdapter 의 구현. 크게 세 덩어리다.
 *     1) 버스 handler(on_*): UI 명령과 해석 계층의 알림을 받는다(엔진 스레드).
 *     2) 작업 스레드(post/work): 인터페이스 목록 조회, "현재 패킷저장" 파일 쓰기.
 *     3) 캡처 스레드(run_capture): pcap 을 열고 패킷을 받아 CapturedPacket 으로 보낸다.
 *   캡처 수명: on_start → (스레드) run_capture 루프 → 중지/오류/파일 끝 → CaptureEnded 한 번.
 *
 * (개발지식을 위한 설명)
 *   - libpcap 사용 순서: pcap_create → 옵션 설정(snaplen/promisc/timeout/immediate) → pcap_activate
 *     → pcap_compile + pcap_setfilter(BPF) → pcap_next_ex 반복 → pcap_close.
 *   - 블로킹 함수(pcap_next_ex)를 다른 스레드에서 멈추려면 pcap_breakloop 를 부르고, 타임아웃(100ms)마다 중지 표시도 확인한다.
 *   - 원자적 파일 쓰기: 임시 파일에 다 쓴 뒤 rename(2). rename 은 같은 파일시스템 안에서 원자적이라
 *     읽는 쪽은 "예전 파일 또는 완성된 새 파일" 만 보게 된다(반쯤 쓴 파일 없음).
 *
 * (언어/문법 설명)
 *   람다 캡처([this, id = request.request_id]), std::lock_guard/std::unique_lock, condition_variable::wait(lock, 조건),
 *   std::move, try/catch 등 현대 C++ 동시성·자원 관리 문법이 모여 있다.
 */
#include "adapters/capture/capture_adapter.hpp"

#include <arpa/inet.h>  // (개발지식을 위한 설명) POSIX: inet_pton/inet_ntop(IP 문자열 ↔ 바이너리)
#include <fcntl.h>      // (개발지식을 위한 설명) POSIX: open() 과 O_* 플래그
#include <unistd.h>     // (개발지식을 위한 설명) POSIX: write/close/unlink

#include <algorithm>
#include <cerrno>      // (언어/문법 설명) errno: 직전 시스템 호출의 오류 번호(스레드마다 따로 있다)
#include <chrono>      // (언어/문법 설명) 시간·시계 라이브러리
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>  // (언어/문법 설명) C++17 std::filesystem: 경로·디렉터리 조작
#include <stdexcept>

#include <pcap/pcap.h>  // (개발지식을 위한 설명) libpcap 본 헤더. .cpp 에서만 include 해 헤더 의존을 숨긴다.

#include <nlohmann/json.hpp>  // (개발지식을 위한 설명) nlohmann/json: 헤더만 있는 C++ JSON 라이브러리

#include "common/py_json.hpp"
#include "messages/storage.hpp"

namespace pi::adapters {

namespace capture_detail {

// (앱으로서 설명) 게임 서버 IP 를 알면 "and host <IP>" 를 붙여 다른 서버의 같은 포트 트래픽까지 걸러 낸다.
std::string capture_filter(const std::string& server) {
    std::string filter = "ip and tcp and (port 8000 or port 4011)";
    if (!server.empty()) filter += " and host " + server;
    return filter;
}

/*
 * (앱으로서 설명) 저장 JSONL 의 "time" 필드를 Python 판과 글자 하나 다르지 않게 만들기 위한 함수.
 * (개발지식을 위한 설명) epoch(1970-01-01 UTC 이후 초)를 로컬 시간대로 바꾸고, tm_gmtoff(UTC 와의 차이 초)로 "+09:00" 을 만든다.
 *   localtime_r 은 스레드 안전 버전(_r = reentrant)이다. localtime 은 내부 정적 버퍼를 공유해 스레드에서 위험하다.
 * (언어/문법 설명) std::tm tm{}; 의 {} 는 값 초기화로 모든 필드를 0 으로 만든다.
 *   char head[32]; std::strftime(head, sizeof head, ...) 는 고정 크기 C 버퍼에 서식 문자열을 쓰는 C 식 관용구다.
 */
std::string local_time(double epoch) {
    // Python datetime.fromtimestamp 처럼 마이크로초로 짝수 반올림한 뒤 밀리초는 버린다(isoformat timespec='milliseconds').
    double whole = std::floor(epoch);
    auto seconds = static_cast<std::time_t>(whole);  // (언어/문법 설명) auto: 오른쪽 식의 타입으로 추론
    auto micros = static_cast<long>(std::nearbyint((epoch - whole) * 1e6));  // (언어/문법 설명) nearbyint: 현재 반올림 모드(기본 짝수 반올림)로 정수화
    if (micros >= 1000000) {
        seconds += 1;
        micros -= 1000000;
    }
    std::tm tm{};
    localtime_r(&seconds, &tm);
    char head[32];
    std::strftime(head, sizeof head, "%Y-%m-%dT%H:%M:%S", &tm);
    long offset = tm.tm_gmtoff;
    char sign = offset < 0 ? '-' : '+';
    offset = std::labs(offset);
    char out[128];
    std::snprintf(out, sizeof out, "%s.%03ld%c%02ld:%02ld", head, micros / 1000, sign, offset / 3600, (offset % 3600) / 60);
    return out;  // (언어/문법 설명) char 배열이 std::string 으로 암시적 변환되어 반환된다.
}

// is_frequent_record 는 최근 목록에서 빼는 잦은 메시지 종류인지 돌려줍니다(capture_adapter.hpp 설명).
// 종류 이름은 해석 계층(interpret/packet/decode.cpp)이 붙이는 kind 와 같다.
bool is_frequent_record(const std::string& kind) {
    return kind == "entity_position_updates" || kind == "movement_grid_candidate" || kind == "client_movement_candidate";
}

}  // namespace capture_detail

namespace {

// steady_seconds 는 지금의 steady_clock 초입니다.
// CapturedPacket.captured_mono 는 엔진 Tick.now_mono 와 같은 시계여야 전투 와치독 기준점이 맞는다.
// (개발지식을 위한 설명) steady_clock 은 시스템 시간 변경(NTP 보정 등)에 영향받지 않고 단조 증가해 경과 시간 측정에 쓴다.
//   system_clock 은 벽시계(달력 시각)라 표시·기록용이다. 이 앱은 *_mono / *_wall 이름으로 둘을 구분한다.
// (언어/문법 설명) duration<double> 로 변환하면 초 단위 실수가 되고 .count() 로 숫자를 꺼낸다.
double steady_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// file_stamp 는 저장 파일 이름에 넣을 로컬 시각 '%Y%m%d_%H%M%S_%f' 입니다.
// 마이크로초까지 넣어 연속 저장해도 파일명이 겹치지 않게 한다(Python 과 같은 형식).
std::string file_stamp() {
    auto now = std::chrono::system_clock::now();
    auto micros = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();  // (언어/문법 설명) duration_cast: 단위 변환(버림)
    std::time_t seconds = static_cast<std::time_t>(micros / 1000000);
    std::tm tm{};
    localtime_r(&seconds, &tm);
    char head[32];
    std::strftime(head, sizeof head, "%Y%m%d_%H%M%S", &tm);
    char out[48];
    std::snprintf(out, sizeof out, "%s_%06lld", head, static_cast<long long>(micros % 1000000));
    return out;
}

// hex 는 바이트열을 소문자 16진 문자열로 바꿉니다(Python bytes.hex()).
// 저장 파일의 payload_hex 를 Python 판과 같게 쓰기 위해 쓴다.
std::string hex(const std::vector<std::uint8_t>& bytes) {
    static const char digits[] = "0123456789abcdef";  // (언어/문법 설명) 함수 안 static: 프로그램 동안 한 번만 만들어진다.
    std::string out;
    out.reserve(bytes.size() * 2);  // (언어/문법 설명) 미리 용량을 잡아 += 마다 재할당하지 않게 한다.
    for (auto b : bytes) {          // (언어/문법 설명) 범위 기반 for: 컨테이너의 각 원소를 차례로
        out += digits[b >> 4];      // 상위 4비트(니블)
        out += digits[b & 0x0F];    // 하위 4비트
    }
    return out;
}

// errno_text 는 Python OSError 의 str 과 비슷한 "[Errno N] 설명: '경로'" 문구를 만듭니다.
// 사용자 오류 창에 Python 판과 같은 모양의 원인을 보이려는 것이다.
std::string errno_text(int error, const std::string& path) {
    return "[Errno " + std::to_string(error) + "] " + std::strerror(error) + ": '" + path + "'";
}

// activate_error 는 pcap_activate 실패 코드를 사용자가 할 일을 알 수 있는 문구로 바꿉니다.
// 권한 부족(cap_net_raw 없음)이 가장 흔한 실패라 해결 방법을 함께 적는다.
std::string activate_error(int code, const std::string& interface_name, const std::string& detail) {
    std::string suffix = detail.empty() ? "" : " · " + detail;
    switch (code) {
        case PCAP_ERROR_PERM_DENIED:
            // (언어/문법 설명) 나란히 붙은 문자열 리터럴 "..." "..." 는 컴파일러가 하나로 이어 붙인다.
            return "캡처 권한이 없습니다(cap_net_raw 필요). "
                   "sudo setcap cap_net_raw,cap_net_admin=eip <pi_app 실행 파일> 로 권한을 준 뒤 다시 시작하세요." + suffix;
        case PCAP_ERROR_NO_SUCH_DEVICE:
            return "캡처 인터페이스 '" + interface_name + "' 이(가) 없습니다. 어댑터 목록을 다시 확인하세요." + suffix;
        case PCAP_ERROR_IFACE_NOT_UP:
            return "캡처 인터페이스 '" + interface_name + "' 이(가) 켜져 있지 않습니다." + suffix;
        default:
            return std::string("캡처 시작 실패 · ") + pcap_statustostr(code) + suffix;
    }
}

}  // namespace

/*
 * (앱으로서 설명) App 조립 때 불린다. 이 adapter 가 반응할 6가지 메시지를 등록하고 작업 스레드를 띄운다.
 * (개발지식을 위한 설명) 구독은 조립 단계에서만 한다(버스 규칙). 캡처 스레드는 여기서 띄우지 않고 StartCapture 때 띄운다.
 * (언어/문법 설명)
 *   - ": bus_(bus), options_(std::move(options))" 는 멤버 초기화 리스트. 참조 멤버(bus_)는 반드시 여기서 초기화해야 한다.
 *   - std::move(options): 값으로 받은 인자를 복사 대신 "이동" 해 문자열 버퍼를 넘겨받는다.
 *   - [this](const msg::ListInterfaces& m) { on_list(m); } 는 람다. this 를 캡처해 멤버 함수를 부른다.
 *     subscribe<M> 의 <M> 은 템플릿 인자로 메시지 타입을 지정한다.
 */
CaptureAdapter::CaptureAdapter(bus::Bus& bus, CaptureOptions options) : bus_(bus), options_(std::move(options)) {
    bus_.subscribe<msg::ListInterfaces>([this](const msg::ListInterfaces& m) { on_list(m); });
    bus_.subscribe<msg::StartCapture>([this](const msg::StartCapture& m) { on_start(m); });
    bus_.subscribe<msg::StopCapture>([this](const msg::StopCapture& m) { on_stop(m); });
    bus_.subscribe<msg::SaveRecentPackets>([this](const msg::SaveRecentPackets& m) { on_save(m); });
    bus_.subscribe<msg::PacketEvent>([this](const msg::PacketEvent& m) { on_record(m); });
    bus_.subscribe<msg::PacketDecodeFailed>([this](const msg::PacketDecodeFailed& m) { on_decode_failed(m); });
    bus_.subscribe<msg::PacketsInterpreted>([this](const msg::PacketsInterpreted& m) { on_interpreted(m); });
    worker_ = std::thread([this] { work(); });  // (언어/문법 설명) 새 스레드를 만들어 람다(work 호출)를 실행. 이동 대입으로 멤버에 담는다.
}

CaptureAdapter::~CaptureAdapter() { stop(); }  // (언어/문법 설명) 소멸자: join 하지 않은 std::thread 가 파괴되면 std::terminate 되므로 반드시 정리

/*
 * (앱으로서 설명) 앱 종료(App::stop) 때 불린다. 캡처를 멈추고 두 스레드가 끝날 때까지 기다린다.
 * (개발지식을 위한 설명) 순서: 중지 표시 → 작업 스레드에 closing_ 알림 → join. 캡처 스레드는 락 안에서 꺼내(move) 락 밖에서 join 한다.
 *   락을 잡은 채 join 하면, 그 스레드가 같은 락을 기다리는 경우 서로 영원히 기다리는 교착(deadlock)이 된다.
 * (언어/문법 설명) { ... } 로 감싼 블록은 lock_guard 의 수명을 줄여 블록 끝에서 자동으로 락을 푼다(RAII).
 *   std::lock_guard lock(m); 처럼 템플릿 인자를 안 적어도 되는 것은 C++17 CTAD(클래스 템플릿 인자 추론) 덕분이다.
 */
void CaptureAdapter::stop() {
    request_stop("");
    {
        std::lock_guard lock(task_mutex_);
        closing_ = true;
    }
    task_wake_.notify_all();  // (개발지식을 위한 설명) 값을 바꾼 뒤 락을 풀고 깨우는 것이 정석. 깨어난 쪽이 바로 락을 얻을 수 있다.
    if (worker_.joinable()) worker_.join();  // (언어/문법 설명) joinable: 아직 join/detach 하지 않은 실행 중 스레드인지. 두 번 join 하면 예외라 확인한다.
    std::thread capture;
    {
        std::lock_guard lock(capture_mutex_);
        capture = std::move(capture_thread_);  // (언어/문법 설명) std::thread 는 복사 불가·이동만 가능. 이동 뒤 원본은 빈 스레드가 된다.
    }
    if (capture.joinable()) capture.join();
}

// post 는 작업 스레드에 일을 넘깁니다.
// handler 가 파일·인터페이스 조회로 엔진 스레드를 막지 않게 한다. 닫힌 뒤에는 버린다.
void CaptureAdapter::post(std::function<void()> task) {
    {
        std::lock_guard lock(task_mutex_);
        if (closing_) return;
        tasks_.push_back(std::move(task));
    }
    task_wake_.notify_one();  // (개발지식을 위한 설명) 기다리는 소비자 하나만 깨운다.
}

// work 는 작업 스레드 본문으로, 받은 순서대로 일을 실행합니다.
// 예외가 스레드를 죽이지 않게 각 일이 스스로 잡아 CommandReply 로 바꾼다.
/*
 * (개발지식을 위한 설명) 전형적인 소비자 루프: 락을 잡고 "닫힘 또는 일이 있음" 이 될 때까지 기다린 뒤, 일을 꺼내고
 *   락을 푼 상태에서 실행한다. 실행을 락 밖에서 해야 그동안 post 가 막히지 않는다.
 *   닫힌 뒤에도 남은 일은 다 처리하고(tasks_ 가 빌 때만 return) 끝난다.
 * (언어/문법 설명) for (;;) 는 무한 루프. std::unique_lock 은 lock_guard 와 달리 잠시 풀었다 다시 잡을 수 있어
 *   condition_variable::wait 에 필요하다. wait(lock, 조건자)는 가짜 깨어남(spurious wakeup)에도 조건을 다시 확인한다.
 */
void CaptureAdapter::work() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(task_mutex_);
            task_wake_.wait(lock, [this] { return closing_ || !tasks_.empty(); });
            if (tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        task();
    }
}

// on_list 는 pcap_findalldevs 로 인터페이스 목록을 만들어 InterfacesListed 로 보냅니다(Python interfaces()).
// 목록이 비면 권한·설치 문제일 가능성이 커서 원인 안내 문구를 오류로 보낸다.
/*
 * (앱으로서 설명) UI 캡처 탭의 "어댑터 목록" 콤보 상자를 채운다. 결과는 InterfacesListed + CommandReply 두 메시지.
 * (개발지식을 위한 설명) pcap_findalldevs 는 연결 리스트(pcap_if_t, next 포인터)를 할당해 돌려주고,
 *   쓰고 나면 pcap_freealldevs 로 해제해야 한다(C 라이브러리의 수동 메모리 관리).
 * (언어/문법 설명) [this, id = request.request_id] 는 초기화 캡처(C++14). request 는 handler 가 끝나면 사라지므로
 *   필요한 값만 복사해 람다에 넣어 다른 스레드에서 안전하게 쓴다.
 */
void CaptureAdapter::on_list(const msg::ListInterfaces& request) {
    post([this, id = request.request_id] {
        msg::InterfacesListed listed;
        char errbuf[PCAP_ERRBUF_SIZE] = {};  // (개발지식을 위한 설명) libpcap 은 오류 문구를 호출자가 준 버퍼에 써 준다.
        pcap_if_t* devices = nullptr;
        if (pcap_findalldevs(&devices, errbuf) != 0) {
            listed.error = std::string("어댑터 목록 조회 실패: ") + errbuf;
        } else {
            for (pcap_if_t* d = devices; d; d = d->next) {  // (언어/문법 설명) 연결 리스트 순회. 포인터가 nullptr 이면 거짓이 되어 멈춘다.
                listed.names.emplace_back(d->name ? d->name : "");  // (언어/문법 설명) emplace_back: 원소를 컨테이너 안에서 바로 생성
                listed.descriptions.emplace_back(d->description ? d->description : "");
            }
            pcap_freealldevs(devices);
            if (listed.names.empty())
                listed.error = "캡처 어댑터가 없습니다. libpcap 설치 상태와 캡처 권한(cap_net_raw)을 확인하세요.";
        }
        bool ok = listed.error.empty();
        std::string error = listed.error;  // (언어/문법 설명) 아래에서 listed 를 move 하므로 그 전에 복사해 둔다.
        if (!ok) bus_.publish(msg::LogLine{"어댑터 오류: " + error, "capture"});
        bus_.publish(std::move(listed));
        bus_.publish(msg::CommandReply{id, ok, error, ""});  // (언어/문법 설명) 집합체 초기화: 필드 선언 순서대로 값을 채운다.
    });
}

// on_start 는 새 캡처를 시작합니다(Python CaptureService.start).
// 이전 캡처가 CaptureEnded 로 끝나기 전에는 두 캡처가 겹치지 않게 거절한다. 장치 열기 오류는 캡처 스레드가 CaptureEnded 로 알린다.
/*
 * (앱으로서 설명) UI "캡처 시작". 검사(이미 캡처 중? 어댑터 선택? 서버 IP 형식?) → 세대 번호 올림 → CaptureStarted 발행
 *   (해석·상태 계층이 새로 시작) → 사용자에게 "재접속하라" 안내(SYN 을 봐야 재조립하므로) → 캡처 스레드 시작.
 * (개발지식을 위한 설명) inet_pton → inet_ntop 왕복으로 IP 문자열을 정규화한다("010.1.1.1" 같은 입력 방지).
 *   카운터(sent_/interpreted_)를 0 으로 돌려 역압 계산을 새로 시작한다.
 * (언어/문법 설명) auto reply_error = [&](...) {...}; 는 지역 람다. [&] 는 주변 변수(request, this)를 참조로 캡처한다.
 *   "return reply_error(...);" 는 void 함수가 void 식을 return 하는 문법으로, 답을 보내고 곧바로 빠져나오는 축약이다.
 *   ++generation_ 은 전위 증가: 먼저 올리고 그 값을 쓴다.
 */
void CaptureAdapter::on_start(const msg::StartCapture& request) {
    auto reply_error = [&](const std::string& error) {
        bus_.publish(msg::CommandReply{request.request_id, false, error, ""});
    };
    std::uint64_t capture = 0;
    std::string server = request.server;
    {
        std::lock_guard lock(capture_mutex_);
        if (active_) return reply_error("기존 캡처를 먼저 중지하세요.");
        if (request.interface_name.empty()) return reply_error("어댑터를 선택하세요.");
        if (!server.empty()) {
            in_addr address{};
            if (inet_pton(AF_INET, server.c_str(), &address) != 1)  // (언어/문법 설명) c_str(): std::string 을 C 문자열(const char*)로
                return reply_error("'" + server + "' does not appear to be an IPv4 address");
            char normalized[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &address, normalized, sizeof normalized);
            server = normalized;
        }
        if (capture_thread_.joinable()) capture_thread_.join();  // 이미 CaptureEnded 를 보낸 스레드라 곧 끝난다
        capture = ++generation_;
        active_ = true;
        stop_requested_ = false;
        stop_reason_.clear();
        sent_ = 0;
        interpreted_ = 0;
    }
    {
        std::lock_guard lock(recent_mutex_);
        recent_.clear();
        recent_skipped_ = 0;
        recent_capture_ = capture;
    }
    bus_.publish(msg::CaptureStarted{capture, request.interface_name, server});
    bus_.publish(msg::CommandReply{request.request_id, true, "",
                                   "실시간 캡처 시작. 이미 접속 중이면 재접속하여 TCP 시작과 캐릭터 상태를 수집하세요."});
    std::lock_guard lock(capture_mutex_);
    // (언어/문법 설명) 람다 캡처에서 name = request.interface_name 은 복사본을 만든다. 스레드는 handler 보다 오래 살기 때문이다.
    capture_thread_ = std::thread([this, capture, name = request.interface_name, server] { run_capture(capture, name, server); });
}

// on_stop 은 진행 중인 캡처에 중지를 요청합니다(Python CaptureService.stop).
// 캡처가 없어도 성공으로 답한다. 실제 종료는 캡처 스레드가 CaptureEnded 로 알린다.
void CaptureAdapter::on_stop(const msg::StopCapture& request) {
    request_stop("");
    bus_.publish(msg::CommandReply{request.request_id, true, "", ""});
}

// on_decode_failed 는 해석 계층이 복구할 수 없는 오류를 알렸을 때 그 캡처를 멈춥니다.
// Python 해석 스레드가 control.stop() 을 부르던 것과 같다. 다른 세대의 늦은 알림은 무시한다.
void CaptureAdapter::on_decode_failed(const msg::PacketDecodeFailed& failed) {
    {
        std::lock_guard lock(capture_mutex_);
        if (!active_ || failed.capture != generation_) return;  // (개발지식을 위한 설명) 세대 번호로 늦은 알림 거르기
    }
    request_stop("패킷 해석 오류 · " + failed.error);
}

// on_interpreted 는 해석 계층이 처리한 누적 개수를 받아 역압으로 기다리는 캡처 스레드를 깨웁니다.
// 이전 캡처의 늦은 알림이 새 캡처의 카운터를 바꾸지 않게 세대를 확인하고, 누적 값이라 큰 값만 받는다.
/*
 * (앱으로서 설명) 해석 계층(PacketInterpreter)이 256개 처리할 때마다 보내는 확인을 받는다. 역압의 "소비자 → 생산자" 신호.
 * (개발지식을 위한 설명) 차이값(delta)이 아니라 누적값을 보내면 메시지 하나가 늦거나 빠져도 다음 메시지로 자연히 맞춰진다.
 *   이처럼 "같은 메시지를 여러 번/순서 뒤바뀌어 받아도 결과가 같은" 성질을 멱등성(idempotency)이라 한다.
 */
void CaptureAdapter::on_interpreted(const msg::PacketsInterpreted& interpreted) {
    {
        std::lock_guard lock(capture_mutex_);
        if (!active_ || interpreted.capture != generation_ || interpreted.processed <= interpreted_) return;
        interpreted_ = interpreted.processed;
    }
    backlog_wake_.notify_all();
}

// request_stop 은 중지 표시를 세우고 열린 pcap 과 역압으로 기다리는 캡처 스레드를 깨웁니다.
// 핸들을 열기 전에 불려도 캡처 스레드가 열자마자 표시를 보고 끝나게 한다(Python CaptureControl.attach 와 같은 목적).
// 엔진이 멈춘 종료 중에는 확인이 다시 오지 않으므로, 기다림은 이 표시로만 풀린다.
// (개발지식을 위한 설명) 캡처 스레드가 잠들 수 있는 두 곳(pcap_next_ex, backlog_wake_ 대기)을 모두 깨워야 확실히 멈춘다.
void CaptureAdapter::request_stop(const std::string& reason) {
    {
        std::lock_guard lock(capture_mutex_);
        if (!active_ || stop_requested_) return;
        stop_requested_ = true;
        stop_reason_ = reason;
        if (handle_) pcap_breakloop(handle_);  // (개발지식을 위한 설명) 다른 스레드에서 불러도 되는 libpcap 함수. pcap_next_ex 가 PCAP_ERROR_BREAK 를 돌려준다.
    }
    backlog_wake_.notify_all();
}

// on_save 는 최근 게임 메시지(이동 메시지 제외)를 JSONL 로 저장합니다(Python PacketInterpretation.save_recent_packets 를 메시지 단위로 바꿈).
// 보관 목록은 요청 순간에 복사하고 파일 쓰기만 작업 스레드에서 한다. 임시 파일 → rename 이라 반쯤 쓴 .jsonl 이 남지 않는다.
/*
 * (앱으로서 설명) UI "현재 패킷저장" 버튼. logs/packet_snapshots/packets_<시각>.jsonl 에 최근 메시지 100개를
 *   한 줄에 하나씩(JSON Lines) 쓴다. 새 opcode 를 분석하거나 버그를 재현할 때 쓰는 원본 자료다.
 * (개발지식을 위한 설명)
 *   - JSONL(JSON Lines): 줄마다 독립 JSON 객체. 한 줄씩 스트리밍으로 읽고 grep 하기 쉽다.
 *   - POSIX 저수준 I/O: open(O_CREAT|O_EXCL) → write 반복(부분 쓰기·EINTR 처리) → close → rename.
 *     write 는 요청한 것보다 적게 쓸 수 있어 남은 양만큼 반복하고, 시그널로 끊기면(EINTR) 다시 시도한다.
 *     O_CLOEXEC 는 이 프로세스가 자식 프로세스를 exec 할 때 이 fd 가 새지 않게 한다.
 *   - 실패하면 임시 파일을 unlink 로 지워 흔적을 남기지 않는다.
 * (언어/문법 설명)
 *   - packets = std::move(packets) 로 벡터를 람다 안으로 옮긴다(복사 없이 소유권 이전).
 *   - namespace fs = std::filesystem; 는 네임스페이스 별칭. fs::path 의 / 연산자는 경로를 이어 붙인다.
 *   - nlohmann::ordered_json 은 키를 넣은 순서대로 유지하는 JSON 객체(Python dict 순서와 맞추려고).
 *   - throw std::runtime_error(...) 로 오류를 던지고 catch (const std::exception& error) 에서 받아 CommandReply 로 바꾼다.
 */
void CaptureAdapter::on_record(const msg::PacketEvent& event) {
    std::lock_guard lock(recent_mutex_);
    if (event.meta.capture != recent_capture_) return;
    if (capture_detail::is_frequent_record(event.kind)) {
        ++recent_skipped_;
        return;
    }
    recent_.push_back(event);
    while (recent_.size() > capture_detail::kRecentLimit) recent_.pop_front();  // (개발지식을 위한 설명) 고정 크기 링 버퍼처럼 오래된 것부터 버린다
}

void CaptureAdapter::on_save(const msg::SaveRecentPackets& request) {
    std::vector<msg::PacketEvent> records;
    std::uint64_t skipped = 0;
    {
        std::lock_guard lock(recent_mutex_);
        records.assign(recent_.begin(), recent_.end());  // (언어/문법 설명) 반복자 구간 [begin, end) 를 복사
        skipped = recent_skipped_;
    }
    post([this, id = request.request_id, records = std::move(records), skipped] {
        if (records.empty()) {
            bus_.publish(msg::CommandReply{id, false, "저장할 패킷이 없습니다. 패킷 캡처를 먼저 시작하세요.", ""});
            return;
        }
        namespace fs = std::filesystem;
        fs::path directory(options_.snapshot_dir);
        std::string path;
        std::string temporary;
        try {
            fs::create_directories(directory);  // (언어/문법 설명) mkdir -p 와 같다. 실패하면 filesystem_error 예외를 던진다.
            path = (directory / ("packets_" + file_stamp() + ".jsonl")).string();
            temporary = path.substr(0, path.size() - 6) + ".tmp";  // (앱으로서 설명) ".jsonl"(6글자)을 ".tmp" 로 바꾼 임시 이름
            std::string text;
            for (const auto& record : records) {  // (언어/문법 설명) const auto& : 복사 없이 읽기 전용 참조로 순회
                const auto& meta = record.meta;
                nlohmann::ordered_json row;
                row["schema"] = "gersang.record/1";
                row["time"] = capture_detail::local_time(meta.unix_s);
                row["unix_s"] = meta.unix_s;
                row["direction"] = meta.direction == msg::Direction::S2C ? "S2C" : "C2S";
                row["server_port"] = meta.server_port;
                row["src"] = meta.src;
                row["sport"] = meta.sport;
                row["dst"] = meta.dst;
                row["dport"] = meta.dport;
                row["session"] = meta.session;
                if (meta.opcode) {
                    char opcode[8];
                    std::snprintf(opcode, sizeof opcode, "0x%04X", *meta.opcode);
                    row["opcode"] = opcode;
                } else {
                    row["opcode"] = nullptr;
                }
                row["kind"] = record.kind;
                row["status"] = meta.status;
                row["length"] = meta.raw ? meta.raw->size() : 0;
                row["raw_hex"] = meta.raw ? hex(*meta.raw) : std::string();
                row["decoded"] = nlohmann::ordered_json::parse(record.fields.dump());
                text += common::py_dumps(row) + "\n";  // (앱으로서 설명) Python json.dumps 와 같은 공백·이스케이프로 직렬화
            }
            // O_EXCL: 같은 이름의 임시 파일이 이미 있으면 덮어쓰지 않고 실패한다(Python 'x' 모드).
            // (언어/문법 설명) ::open 의 앞 :: 는 전역 네임스페이스(POSIX C 함수)를 명시한다. 0644 는 8진수 권한(rw-r--r--).
            int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) throw std::runtime_error(errno_text(errno, temporary));
            std::size_t written = 0;
            while (written < text.size()) {
                ssize_t n = ::write(fd, text.data() + written, text.size() - written);  // (언어/문법 설명) ssize_t: 음수(-1 오류)를 담을 수 있는 크기 타입
                if (n < 0) {
                    if (errno == EINTR) continue;  // (개발지식을 위한 설명) 시그널에 끊긴 것뿐이라 다시 시도
                    int error = errno;  // (개발지식을 위한 설명) close/unlink 가 errno 를 덮어쓰기 전에 저장
                    ::close(fd);
                    ::unlink(temporary.c_str());
                    throw std::runtime_error(errno_text(error, temporary));
                }
                written += static_cast<std::size_t>(n);
            }
            ::close(fd);
            if (::rename(temporary.c_str(), path.c_str()) != 0) {  // (개발지식을 위한 설명) 원자적 교체의 핵심
                int error = errno;
                ::unlink(temporary.c_str());
                throw std::runtime_error(errno_text(error, path));
            }
        } catch (const std::exception& error) {  // (언어/문법 설명) 모든 표준 예외의 기반 클래스로 받는다. what() 이 문구
            bus_.publish(msg::CommandReply{id, false, error.what(), ""});
            return;
        }
        bus_.publish(msg::CommandReply{id, true, "",
                                       "최근 패킷 " + std::to_string(records.size()) + "개 저장 · 이동 메시지 " +
                                           std::to_string(skipped) + "개 제외 · " + path});
    });
}

// run_capture 는 캡처 스레드 본문입니다: pcap 을 열고 필터를 걸어 패킷마다 CapturedPacket 을 보냅니다.
// 어떤 경로로 끝나든 마지막에 CaptureEnded 를 정확히 한 번 보내 상태 계층이 OFFLINE 으로 바뀌게 한다.
/*
 * (앱으로서 설명) 게임 패킷이 앱으로 들어오는 실제 입구. 흐름:
 *   열기(실시간 인터페이스 또는 "file:" pcap 파일) → BPF 필터 → [루프: 패킷 받기 → TCP 파싱
 *   → 역압 대기 → CapturedPacket 발행] → 닫기 → CaptureEnded.
 *   CapturedPacket 에는 capture(세대), frame 번호, 벽시계 시각(time_wall), steady 시각(captured_mono), TCP 필드, payload 가 있다.
 * (개발지식을 위한 설명)
 *   - 역압 조건: sent_ - interpreted_ < 4096 이 될 때까지 잠든다. min(interpreted_, sent_) 는 뺄셈이 음수(부호 없는 정수 언더플로)가
 *     되지 않게 하는 방어다.
 *   - 패킷 payload 는 msg::make_bytes 로 shared_ptr<const vector> 로 만들어, 버스로 복사될 때 큰 바이트열을 다시 복사하지 않는다.
 *   - pcap 타임아웃(100ms)마다 status==0 으로 돌아와 중지 표시를 확인한다(폴링과 breakloop 이중 장치).
 * (언어/문법 설명)
 *   - interface_name.rfind(prefix, 0) == 0 은 "prefix 로 시작하는가" 의 관용구(C++20 starts_with 이전 방식).
 *   - std::optional 인 segment 는 if (!segment) 로 비었는지 보고, segment->src / *segment 로 안의 값에 접근한다.
 *   - std::move(*segment) 로 payload 벡터를 RecentPacket 으로 옮긴다(이미 make_bytes 로 복사해 둔 뒤라 안전하다).
 */
void CaptureAdapter::run_capture(std::uint64_t capture, std::string interface_name, std::string server) {
    std::string error;
    char errbuf[PCAP_ERRBUF_SIZE] = {};
    pcap_t* handle = nullptr;
    const std::string file_prefix = "file:";
    bool offline = interface_name.rfind(file_prefix, 0) == 0;
    if (offline) {
        // (앱으로서 설명) 테스트·재생용: 저장된 pcap 파일을 실시간 캡처처럼 흘려보낸다.
        std::string path = interface_name.substr(file_prefix.size());
        handle = pcap_open_offline(path.c_str(), errbuf);
        if (!handle) error = std::string("캡처 파일 열기 실패 · ") + errbuf;
    } else {
        handle = pcap_create(interface_name.c_str(), errbuf);
        if (!handle) {
            error = std::string("캡처 시작 실패 · ") + errbuf;
        } else {
            // snaplen 262144: 잘린 payload 로 재조립이 깨지지 않게 전체를 받는다. promisc 끔: Python tshark -p 와 같다.
            // immediate mode: tshark -l 처럼 버퍼에 모으지 않고 바로 넘겨 와치독 지연을 줄인다. 타임아웃 100ms 로 중지를 확인한다.
            // (개발지식을 위한 설명) promisc(무차별 모드)는 자기 MAC 이 아닌 프레임도 받는 모드. Pi 가 라우터라 필요 없다.
            pcap_set_snaplen(handle, 262144);
            pcap_set_promisc(handle, 0);
            pcap_set_timeout(handle, 100);
            pcap_set_immediate_mode(handle, 1);
            int status = pcap_activate(handle);  // (개발지식을 위한 설명) 여기서 실제로 장치를 연다. 권한이 없으면 여기서 실패한다.
            if (status < 0) {
                error = activate_error(status, interface_name, pcap_geterr(handle));
                pcap_close(handle);
                handle = nullptr;
            }
        }
    }
    if (handle) {
        bpf_program program{};
        std::string filter = capture_detail::capture_filter(server);
        // (개발지식을 위한 설명) pcap_compile: 필터 문자열 → BPF 바이트코드. pcap_setfilter: 커널에 설치.
        //   || 는 단락 평가라 compile 이 실패하면 setfilter 는 부르지 않는다.
        if (pcap_compile(handle, &program, filter.c_str(), 1, PCAP_NETMASK_UNKNOWN) != 0 ||
            pcap_setfilter(handle, &program) != 0) {
            error = std::string("캡처 필터 설정 실패 · ") + pcap_geterr(handle);
        }
        pcap_freecode(&program);  // (개발지식을 위한 설명) 커널에 설치한 뒤에는 사용자 공간의 바이트코드를 해제해도 된다.
    }
    if (handle && error.empty()) {
        {
            std::lock_guard lock(capture_mutex_);
            handle_ = handle;  // (개발지식을 위한 설명) 다른 스레드(request_stop)가 breakloop 할 수 있게 공개
            if (stop_requested_) pcap_breakloop(handle);
        }
        int linktype = pcap_datalink(handle);  // (개발지식을 위한 설명) 이 장치의 링크 헤더 종류(DLT_*). parse_tcp_frame 에 넘긴다.
        std::int64_t frame = 0;
        for (;;) {
            {
                std::lock_guard lock(capture_mutex_);
                if (stop_requested_) break;
            }
            pcap_pkthdr* header = nullptr;  // (개발지식을 위한 설명) 캡처 시각(ts)·캡처 길이(caplen)·원래 길이(len)
            const u_char* data = nullptr;   // (개발지식을 위한 설명) 프레임 바이트. 다음 pcap_next_ex 호출 전까지만 유효하다.
            int status = pcap_next_ex(handle, &header, &data);  // (언어/문법 설명) 출력 인자: 포인터의 주소를 넘겨 함수가 채운다
            if (status == 0) continue;  // 타임아웃: 중지 확인
            if (status == PCAP_ERROR_BREAK) break;  // 파일 끝 또는 pcap_breakloop
            if (status < 0) {
                error = std::string("캡처 오류 · ") + pcap_geterr(handle);
                break;
            }
            double captured_mono = steady_seconds();
            ++frame;  // tshark frame.number 처럼 필터를 통과한 프레임마다 센다
            auto segment = capture_detail::parse_tcp_frame(linktype, data, header->caplen);
            if (!segment) continue;
            double time_wall = static_cast<double>(header->ts.tv_sec) + static_cast<double>(header->ts.tv_usec) / 1e6;
            msg::CapturedPacket packet;
            packet.capture = capture;
            packet.frame = frame;
            packet.time_wall = time_wall;
            packet.captured_mono = captured_mono;
            packet.src = segment->src;  // (언어/문법 설명) optional 의 -> 는 안의 값의 멤버에 접근
            packet.dst = segment->dst;
            packet.sport = segment->sport;
            packet.dport = segment->dport;
            packet.seq = segment->seq;
            packet.ack = segment->ack;
            packet.flags = segment->flags;
            packet.payload = msg::make_bytes(segment->payload);
            {
                // 역압: 해석 계층이 확인하지 않은 패킷이 상한만큼이면 확인이나 중지를 기다린다(Python inbox.put 이 막히던 것).
                // 기다리는 동안 커널 버퍼가 차면 커널이 패킷을 버린다. Python tshark 도 같은 상황에서 같았다.
                std::unique_lock lock(capture_mutex_);
                backlog_wake_.wait(lock, [this] {
                    return stop_requested_ || sent_ - std::min(interpreted_, sent_) < msg::kCaptureBacklogLimit;
                });
                if (stop_requested_) break;
                ++sent_;
            }
            bus_.publish(std::move(packet));  // (개발지식을 위한 설명) 캡처 스레드에서 publish: 버스 큐에 넣기만 하고 엔진 스레드가 처리한다
        }
    }
    std::string reason;
    {
        std::lock_guard lock(capture_mutex_);
        handle_ = nullptr;
        if (handle) pcap_close(handle);
        // 사용자가 멈춘 뒤의 오류는 오류로 보지 않는다(Python control.stopped 검사와 같다).
        reason = stop_requested_ ? stop_reason_ : error;
        if (stop_requested_) error.clear();
        active_ = false;
    }
    if (!error.empty()) bus_.publish(msg::LogLine{"캡처 오류: " + error, "capture"});
    bus_.publish(msg::CaptureEnded{capture, reason});  // (앱으로서 설명) 상태 계층이 이것을 받아 Phase 를 Offline 으로 바꾼다.
}

}  // namespace pi::adapters
