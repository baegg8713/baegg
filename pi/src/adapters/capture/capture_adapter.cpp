#include "adapters/capture/capture_adapter.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <stdexcept>

#include <pcap/pcap.h>

#include <nlohmann/json.hpp>

#include "common/py_json.hpp"
#include "messages/storage.hpp"

namespace pi::adapters {

namespace capture_detail {

std::string capture_filter(const std::string& server) {
    std::string filter = "ip and tcp and (port 8000 or port 4011)";
    if (!server.empty()) filter += " and host " + server;
    return filter;
}

std::string local_time(double epoch) {
    // Python datetime.fromtimestamp 처럼 마이크로초로 짝수 반올림한 뒤 밀리초는 버린다(isoformat timespec='milliseconds').
    double whole = std::floor(epoch);
    auto seconds = static_cast<std::time_t>(whole);
    auto micros = static_cast<long>(std::nearbyint((epoch - whole) * 1e6));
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
    return out;
}

}  // namespace capture_detail

namespace {

// steady_seconds 는 지금의 steady_clock 초입니다.
// CapturedPacket.captured_mono 는 엔진 Tick.now_mono 와 같은 시계여야 전투 와치독 기준점이 맞는다.
double steady_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// file_stamp 는 저장 파일 이름에 넣을 로컬 시각 '%Y%m%d_%H%M%S_%f' 입니다.
// 마이크로초까지 넣어 연속 저장해도 파일명이 겹치지 않게 한다(Python 과 같은 형식).
std::string file_stamp() {
    auto now = std::chrono::system_clock::now();
    auto micros = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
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
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (auto b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 0x0F];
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

CaptureAdapter::CaptureAdapter(bus::Bus& bus, CaptureOptions options) : bus_(bus), options_(std::move(options)) {
    bus_.subscribe<msg::ListInterfaces>([this](const msg::ListInterfaces& m) { on_list(m); });
    bus_.subscribe<msg::StartCapture>([this](const msg::StartCapture& m) { on_start(m); });
    bus_.subscribe<msg::StopCapture>([this](const msg::StopCapture& m) { on_stop(m); });
    bus_.subscribe<msg::SaveRecentPackets>([this](const msg::SaveRecentPackets& m) { on_save(m); });
    bus_.subscribe<msg::PacketDecodeFailed>([this](const msg::PacketDecodeFailed& m) { on_decode_failed(m); });
    bus_.subscribe<msg::PacketsInterpreted>([this](const msg::PacketsInterpreted& m) { on_interpreted(m); });
    worker_ = std::thread([this] { work(); });
}

CaptureAdapter::~CaptureAdapter() { stop(); }

void CaptureAdapter::stop() {
    request_stop("");
    {
        std::lock_guard lock(task_mutex_);
        closing_ = true;
    }
    task_wake_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::thread capture;
    {
        std::lock_guard lock(capture_mutex_);
        capture = std::move(capture_thread_);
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
    task_wake_.notify_one();
}

// work 는 작업 스레드 본문으로, 받은 순서대로 일을 실행합니다.
// 예외가 스레드를 죽이지 않게 각 일이 스스로 잡아 CommandReply 로 바꾼다.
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
void CaptureAdapter::on_list(const msg::ListInterfaces& request) {
    post([this, id = request.request_id] {
        msg::InterfacesListed listed;
        char errbuf[PCAP_ERRBUF_SIZE] = {};
        pcap_if_t* devices = nullptr;
        if (pcap_findalldevs(&devices, errbuf) != 0) {
            listed.error = std::string("어댑터 목록 조회 실패: ") + errbuf;
        } else {
            for (pcap_if_t* d = devices; d; d = d->next) {
                listed.names.emplace_back(d->name ? d->name : "");
                listed.descriptions.emplace_back(d->description ? d->description : "");
            }
            pcap_freealldevs(devices);
            if (listed.names.empty())
                listed.error = "캡처 어댑터가 없습니다. libpcap 설치 상태와 캡처 권한(cap_net_raw)을 확인하세요.";
        }
        bool ok = listed.error.empty();
        std::string error = listed.error;
        if (!ok) bus_.publish(msg::LogLine{"어댑터 오류: " + error, "capture"});
        bus_.publish(std::move(listed));
        bus_.publish(msg::CommandReply{id, ok, error, ""});
    });
}

// on_start 는 새 캡처를 시작합니다(Python CaptureService.start).
// 이전 캡처가 CaptureEnded 로 끝나기 전에는 두 캡처가 겹치지 않게 거절한다. 장치 열기 오류는 캡처 스레드가 CaptureEnded 로 알린다.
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
            if (inet_pton(AF_INET, server.c_str(), &address) != 1)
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
    }
    bus_.publish(msg::CaptureStarted{capture, request.interface_name, server});
    bus_.publish(msg::CommandReply{request.request_id, true, "",
                                   "실시간 캡처 시작. 이미 접속 중이면 재접속하여 TCP 시작과 캐릭터 상태를 수집하세요."});
    std::lock_guard lock(capture_mutex_);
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
        if (!active_ || failed.capture != generation_) return;
    }
    request_stop("패킷 해석 오류 · " + failed.error);
}

// on_interpreted 는 해석 계층이 처리한 누적 개수를 받아 역압으로 기다리는 캡처 스레드를 깨웁니다.
// 이전 캡처의 늦은 알림이 새 캡처의 카운터를 바꾸지 않게 세대를 확인하고, 누적 값이라 큰 값만 받는다.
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
void CaptureAdapter::request_stop(const std::string& reason) {
    {
        std::lock_guard lock(capture_mutex_);
        if (!active_ || stop_requested_) return;
        stop_requested_ = true;
        stop_reason_ = reason;
        if (handle_) pcap_breakloop(handle_);
    }
    backlog_wake_.notify_all();
}

// on_save 는 최근 원본 패킷을 JSONL 로 저장합니다(Python PacketInterpretation.save_recent_packets).
// 보관 목록은 요청 순간에 복사하고 파일 쓰기만 작업 스레드에서 한다. 임시 파일 → rename 이라 반쯤 쓴 .jsonl 이 남지 않는다.
void CaptureAdapter::on_save(const msg::SaveRecentPackets& request) {
    std::vector<RecentPacket> packets;
    {
        std::lock_guard lock(recent_mutex_);
        packets.assign(recent_.begin(), recent_.end());
    }
    post([this, id = request.request_id, packets = std::move(packets)] {
        if (packets.empty()) {
            bus_.publish(msg::CommandReply{id, false, "저장할 패킷이 없습니다. 패킷 캡처를 먼저 시작하세요.", ""});
            return;
        }
        namespace fs = std::filesystem;
        fs::path directory(options_.snapshot_dir);
        std::string path;
        std::string temporary;
        try {
            fs::create_directories(directory);
            path = (directory / ("packets_" + file_stamp() + ".jsonl")).string();
            temporary = path.substr(0, path.size() - 6) + ".tmp";
            std::string text;
            for (const auto& packet : packets) {
                nlohmann::ordered_json row;
                row["schema"] = "gersang.raw_tcp/1";
                row["frame"] = packet.frame;
                row["time"] = capture_detail::local_time(packet.time_s);
                row["unix_s"] = packet.time_s;
                row["src"] = packet.segment.src;
                row["sport"] = packet.segment.sport;
                row["dst"] = packet.segment.dst;
                row["dport"] = packet.segment.dport;
                row["protocol"] = "TCP";
                row["tcp_seq"] = packet.segment.seq;
                row["tcp_ack"] = packet.segment.ack;
                row["tcp_flags"] = packet.segment.flags;
                row["payload_len"] = packet.segment.payload.size();
                row["payload_hex"] = hex(packet.segment.payload);
                text += common::py_dumps(row) + "\n";
            }
            // O_EXCL: 같은 이름의 임시 파일이 이미 있으면 덮어쓰지 않고 실패한다(Python 'x' 모드).
            int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd < 0) throw std::runtime_error(errno_text(errno, temporary));
            std::size_t written = 0;
            while (written < text.size()) {
                ssize_t n = ::write(fd, text.data() + written, text.size() - written);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    int error = errno;
                    ::close(fd);
                    ::unlink(temporary.c_str());
                    throw std::runtime_error(errno_text(error, temporary));
                }
                written += static_cast<std::size_t>(n);
            }
            ::close(fd);
            if (::rename(temporary.c_str(), path.c_str()) != 0) {
                int error = errno;
                ::unlink(temporary.c_str());
                throw std::runtime_error(errno_text(error, path));
            }
        } catch (const std::exception& error) {
            bus_.publish(msg::CommandReply{id, false, error.what(), ""});
            return;
        }
        bus_.publish(msg::CommandReply{id, true, "",
                                       "최근 패킷 " + std::to_string(packets.size()) + "개 저장 · " + path});
    });
}

// run_capture 는 캡처 스레드 본문입니다: pcap 을 열고 필터를 걸어 패킷마다 CapturedPacket 을 보냅니다.
// 어떤 경로로 끝나든 마지막에 CaptureEnded 를 정확히 한 번 보내 상태 계층이 OFFLINE 으로 바뀌게 한다.
void CaptureAdapter::run_capture(std::uint64_t capture, std::string interface_name, std::string server) {
    std::string error;
    char errbuf[PCAP_ERRBUF_SIZE] = {};
    pcap_t* handle = nullptr;
    const std::string file_prefix = "file:";
    bool offline = interface_name.rfind(file_prefix, 0) == 0;
    if (offline) {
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
            pcap_set_snaplen(handle, 262144);
            pcap_set_promisc(handle, 0);
            pcap_set_timeout(handle, 100);
            pcap_set_immediate_mode(handle, 1);
            int status = pcap_activate(handle);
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
        if (pcap_compile(handle, &program, filter.c_str(), 1, PCAP_NETMASK_UNKNOWN) != 0 ||
            pcap_setfilter(handle, &program) != 0) {
            error = std::string("캡처 필터 설정 실패 · ") + pcap_geterr(handle);
        }
        pcap_freecode(&program);
    }
    if (handle && error.empty()) {
        {
            std::lock_guard lock(capture_mutex_);
            handle_ = handle;
            if (stop_requested_) pcap_breakloop(handle);
        }
        int linktype = pcap_datalink(handle);
        std::int64_t frame = 0;
        for (;;) {
            {
                std::lock_guard lock(capture_mutex_);
                if (stop_requested_) break;
            }
            pcap_pkthdr* header = nullptr;
            const u_char* data = nullptr;
            int status = pcap_next_ex(handle, &header, &data);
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
            packet.src = segment->src;
            packet.dst = segment->dst;
            packet.sport = segment->sport;
            packet.dport = segment->dport;
            packet.seq = segment->seq;
            packet.ack = segment->ack;
            packet.flags = segment->flags;
            packet.payload = msg::make_bytes(segment->payload);
            {
                std::lock_guard lock(recent_mutex_);
                recent_.push_back(RecentPacket{frame, time_wall, std::move(*segment)});
                while (recent_.size() > capture_detail::kRecentLimit) recent_.pop_front();
            }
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
            bus_.publish(std::move(packet));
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
    bus_.publish(msg::CaptureEnded{capture, reason});
}

}  // namespace pi::adapters
