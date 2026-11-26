// 캡처 adapter: libpcap 으로 게임 TCP 를 받아 msg::CapturedPacket 으로 버스에 보냅니다.
// Python 판의 tshark 하위 프로세스(capture_packets)·CaptureService·CaptureControl·최근 패킷 저장을 대신합니다.
// 원본: legacy/pi_app/services.py, legacy/packet_monitor_core.py(capture_packets, interfaces), legacy/pi_app/packet_input.py.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "adapters/capture/frame_parse.hpp"
#include "bus/bus.hpp"
#include "messages/packet.hpp"
#include "messages/ui.hpp"

typedef struct pcap pcap_t;

namespace pi::adapters {

// CaptureOptions 는 캡처 adapter 의 설정입니다.
// 저장 위치를 조립 지점이 정하게 해, 테스트가 임시 디렉터리를 쓰게 합니다.
struct CaptureOptions {
    std::string snapshot_dir = "pi/logs/packet_snapshots";  // SaveRecentPackets 가 쓰는 디렉터리
};

// CaptureAdapter 는 캡처 시작·중지, 인터페이스 목록, 최근 원본 패킷 저장을 맡는 외부 경계입니다.
// 캡처는 자기 스레드에서 pcap_next_ex 로 받고, 결과는 모두 버스 메시지로만 내보내 해석 계층이 libpcap 을 모르게 합니다.
// 인터페이스 이름이 "file:<경로>" 면 pcap 파일을 오프라인으로 읽는다(테스트·재생용). 실제 인터페이스는 cap_net_raw 가 필요하다.
// 역압: 보낸 패킷이 해석 계층의 PacketsInterpreted 확인보다 msg::kCaptureBacklogLimit 개 앞서면 캡처 스레드가 다음 패킷을 보내기 전에 기다린다.
// 그래서 해석 계층 없이 붙이면 4096 개 뒤에 멈춘다. 중지·종료(request_stop)는 기다림을 바로 푼다.
class CaptureAdapter {
public:
    // CaptureAdapter 는 버스에 캡처 명령 handler 를 등록하고 명령 작업 스레드를 띄웁니다.
    // 인터페이스 목록 조회·파일 저장은 엔진 스레드를 막지 않게 작업 스레드에서 한다.
    CaptureAdapter(bus::Bus& bus, CaptureOptions options);
    ~CaptureAdapter();
    CaptureAdapter(const CaptureAdapter&) = delete;
    CaptureAdapter& operator=(const CaptureAdapter&) = delete;

    // stop 은 진행 중인 캡처를 멈추고 모든 스레드를 join 합니다. 여러 번 불러도 된다.
    // 앱 종료 때 pcap 핸들과 스레드가 남지 않게 한다.
    void stop();

private:
    // RecentPacket 은 최근 원본 패킷 보관 항목입니다(Python Packet 의 저장 필드).
    // "현재 패킷저장" 이 해석 전 원본을 남기려고 캡처 스레드가 채운다.
    struct RecentPacket {
        std::int64_t frame = 0;
        double time_s = 0;
        capture_detail::TcpSegment segment;
    };

    void on_list(const msg::ListInterfaces& request);
    void on_start(const msg::StartCapture& request);
    void on_stop(const msg::StopCapture& request);
    void on_save(const msg::SaveRecentPackets& request);
    void on_decode_failed(const msg::PacketDecodeFailed& failed);
    void on_interpreted(const msg::PacketsInterpreted& interpreted);

    void request_stop(const std::string& reason);
    void run_capture(std::uint64_t capture, std::string interface_name, std::string server);
    void post(std::function<void()> task);
    void work();

    bus::Bus& bus_;
    CaptureOptions options_;

    // 캡처 상태. 엔진 스레드(명령)와 캡처 스레드가 함께 쓴다.
    std::mutex capture_mutex_;
    bool active_ = false;            // Python control 이 None 이 아닌 동안(CaptureEnded 전)
    std::uint64_t generation_ = 0;   // 캡처마다 1씩 오른다
    pcap_t* handle_ = nullptr;       // 열려 있는 동안만. 다른 스레드가 pcap_breakloop 를 부른다
    bool stop_requested_ = false;
    std::string stop_reason_;        // 사용자 중지면 빈 값, 해석 오류면 사유
    std::thread capture_thread_;

    // 역압 카운터(capture_mutex_ 로 보호). 캡처마다 0 으로 돌린다.
    std::uint64_t sent_ = 0;          // 이 캡처에서 버스에 보낸 CapturedPacket 수(캡처 스레드가 올린다)
    std::uint64_t interpreted_ = 0;   // 해석 계층이 처리했다고 알린 누적 수(엔진 스레드가 올린다)
    std::condition_variable backlog_wake_;  // 확인이 오거나 중지되면 기다리는 캡처 스레드를 깨운다

    // 최근 원본 패킷 50개(Python deque(maxlen=50)). 새 캡처가 시작되면 비운다.
    std::mutex recent_mutex_;
    std::deque<RecentPacket> recent_;

    // 명령 작업 스레드(목록 조회·파일 저장).
    std::mutex task_mutex_;
    std::condition_variable task_wake_;
    std::deque<std::function<void()>> tasks_;
    bool closing_ = false;
    std::thread worker_;
};

namespace capture_detail {

// kRecentLimit 은 보관하는 최근 원본 패킷 수입니다.
// README 의 "현재 패킷저장" 계약(최근 TCP 패킷 최대 50개)과 같다.
inline constexpr std::size_t kRecentLimit = 50;

// capture_filter 는 libpcap BPF 필터 문자열입니다(Python capture_packets 의 -f 값).
// 게임 포트만 커널에서 걸러 Pi CPU 를 아끼려는 것이다. server 가 있으면 그 호스트로 더 좁힌다.
std::string capture_filter(const std::string& server);

// local_time 은 epoch 초를 로컬 시간대 ISO8601(밀리초) 문자열로 바꿉니다(Python packet_monitor_core.local_time).
// 저장 파일의 time 필드를 Python 판과 같은 형식으로 남겨, 사람이 읽고 기존 도구가 읽게 한다. 예: 2026-06-01T12:00:00.123+09:00
std::string local_time(double epoch);

}  // namespace capture_detail

}  // namespace pi::adapters
