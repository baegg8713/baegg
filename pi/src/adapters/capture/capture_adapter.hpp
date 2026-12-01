// 캡처 adapter: libpcap 으로 게임 TCP 를 받아 msg::CapturedPacket 으로 버스에 보냅니다.
// Python 판의 tshark 하위 프로세스(capture_packets)·CaptureService·CaptureControl·최근 패킷 저장을 대신합니다.
// 원본: legacy/pi_app/services.py, legacy/packet_monitor_core.py(capture_packets, interfaces), legacy/pi_app/packet_input.py.
/*
 * [파일 개요] adapters/capture/capture_adapter.hpp
 *
 * (앱으로서 설명)
 *   앱의 "입력 1 — 게임 패킷" 의 입구. UI 의 "캡처 시작" 버튼(msg::StartCapture)을 받으면 libpcap 으로
 *   네트워크 인터페이스(eth0)를 열고, 거상 포트(8000·4011)의 TCP 패킷을 msg::CapturedPacket 으로 버스에 흘린다.
 *   그 뒤 흐름: CapturedPacket → interpret/packet(PacketInterpreter) → state → decide.
 *   주고받는 메시지:
 *     받음: ListInterfaces·StartCapture·StopCapture·SaveRecentPackets(UI), PacketDecodeFailed·PacketsInterpreted(해석 계층)
 *     보냄: CaptureStarted·CapturedPacket·CaptureEnded·InterfacesListed·CommandReply·LogLine
 *
 * (개발지식을 위한 설명)
 *   - adapter(어댑터) = 외부 세계(OS·라이브러리·파일·네트워크)와 앱 내부를 잇는 경계. 내부 계층은 libpcap 을 전혀 모른다
 *     (헥사고날/포트-어댑터 아키텍처). 그래서 해석 계층은 실제 네트워크 없이 메시지만으로 테스트된다.
 *   - 스레드 3종: 엔진 스레드(버스 handler 실행), 캡처 스레드(pcap_next_ex 블로킹 루프), 작업 스레드(목록 조회·파일 저장).
 *     블로킹 I/O 를 엔진 스레드에서 하지 않는 것이 이 앱 전체의 규칙이다.
 *   - 역압(backpressure): 생산자(캡처)가 소비자(해석)보다 빠를 때 생산자를 멈춰 메모리가 무한히 늘지 않게 하는 기법.
 *
 * (언어/문법 설명)
 *   std::mutex·std::condition_variable·std::thread·std::atomic 은 C++11 표준 동시성 도구다.
 */
#pragma once

#include <atomic>              // (언어/문법 설명) std::atomic: 락 없이 여러 스레드가 안전하게 읽고 쓰는 변수
#include <condition_variable>  // (언어/문법 설명) 조건이 될 때까지 스레드를 재우고 깨우는 도구
#include <cstdint>
#include <deque>               // (언어/문법 설명) 양쪽 끝 삽입·삭제가 빠른 컨테이너(큐로 쓴다)
#include <functional>          // (언어/문법 설명) std::function: 함수·람다를 담는 타입 소거 래퍼
#include <mutex>               // (언어/문법 설명) std::mutex: 상호 배제 락
#include <string>
#include <thread>              // (언어/문법 설명) std::thread: OS 스레드
#include <vector>

#include "adapters/capture/frame_parse.hpp"
#include "bus/bus.hpp"
#include "messages/packet.hpp"
#include "messages/ui.hpp"

// (언어/문법 설명) 전방 선언(forward declaration). libpcap 헤더(<pcap.h>)를 여기서 include 하지 않고
//   "pcap_t 라는 타입이 있다" 고만 알린다. 포인터(pcap_t*)로만 쓰면 크기를 몰라도 되므로,
//   이 헤더를 include 하는 다른 파일(app 등)이 libpcap 헤더에 의존하지 않게 된다. typedef 는 C 식 타입 별칭이다.
typedef struct pcap pcap_t;

namespace pi::adapters {

// CaptureOptions 는 캡처 adapter 의 설정입니다.
// 저장 위치를 조립 지점이 정하게 해, 테스트가 임시 디렉터리를 쓰게 합니다.
// (개발지식을 위한 설명) 설정을 struct 로 받아 생성자에 주입하는 것은 의존성 주입(DI)의 간단한 형태다.
struct CaptureOptions {
    std::string snapshot_dir = "pi/logs/packet_snapshots";  // SaveRecentPackets 가 쓰는 디렉터리
};

// CaptureAdapter 는 캡처 시작·중지, 인터페이스 목록, 최근 게임 메시지 저장(현재 패킷저장)을 맡는 외부 경계입니다.
// 캡처는 자기 스레드에서 pcap_next_ex 로 받고, 결과는 모두 버스 메시지로만 내보내 해석 계층이 libpcap 을 모르게 합니다.
// 인터페이스 이름이 "file:<경로>" 면 pcap 파일을 오프라인으로 읽는다(테스트·재생용). 실제 인터페이스는 cap_net_raw 가 필요하다.
// 역압: 보낸 패킷이 해석 계층의 PacketsInterpreted 확인보다 msg::kCaptureBacklogLimit 개 앞서면 캡처 스레드가 다음 패킷을 보내기 전에 기다린다.
// 그래서 해석 계층 없이 붙이면 4096 개 뒤에 멈춘다. 중지·종료(request_stop)는 기다림을 바로 푼다.
/*
 * (앱으로서 설명) App 이 생성자에서 한 번 만들고 종료 때 stop() 한다. 사용자는 UI 의 캡처 탭으로 이 객체를 조작한다.
 *   "현재 패킷저장" 버튼은 이동 메시지를 뺀 최근 게임 메시지 100개를 JSONL 로 남겨 패킷 분석(새 opcode 찾기)에 쓴다.
 * (개발지식을 위한 설명)
 *   - 세대 번호(generation_): 캡처를 다시 시작하면 1 올린다. 이전 캡처의 늦은 메시지(CapturedPacket 등)에
 *     옛 번호가 붙어 있어 받는 쪽이 버릴 수 있다. 비동기 시스템에서 "늦게 도착한 결과" 를 거르는 흔한 기법이다.
 *   - 역압 프로토콜: sent_(보낸 수) - interpreted_(해석 확인 누적 수) >= 4096 이면 캡처 스레드가 condition_variable 로 잠든다.
 *     해석 계층이 256개마다 PacketsInterpreted 를 보내면 on_interpreted 가 interpreted_ 를 올리고 깨운다.
 *   - capability: 일반 사용자는 raw 소켓을 열 수 없어 실행 파일에 cap_net_raw·cap_net_admin 을 준다(start_pi.sh 의 setcap).
 * (언어/문법 설명)
 *   - "= delete" 로 복사 생성자·복사 대입을 금지한다. 스레드·mutex·pcap 핸들을 가진 객체를 복사하면 소유권이 꼬이기 때문이다.
 *   - 소멸자(~CaptureAdapter)에서 stop() 을 불러 RAII(자원 획득은 초기화, 해제는 소멸) 원칙으로 스레드를 정리한다.
 */
class CaptureAdapter {
public:
    // CaptureAdapter 는 버스에 캡처 명령 handler 를 등록하고 명령 작업 스레드를 띄웁니다.
    // 인터페이스 목록 조회·파일 저장은 엔진 스레드를 막지 않게 작업 스레드에서 한다.
    CaptureAdapter(bus::Bus& bus, CaptureOptions options);  // (언어/문법 설명) bus::Bus& 는 참조: 버스를 복사하지 않고 같은 객체를 가리킨다.
    ~CaptureAdapter();
    CaptureAdapter(const CaptureAdapter&) = delete;
    CaptureAdapter& operator=(const CaptureAdapter&) = delete;

    // stop 은 진행 중인 캡처를 멈추고 모든 스레드를 join 합니다. 여러 번 불러도 된다.
    // 앱 종료 때 pcap 핸들과 스레드가 남지 않게 한다.
    void stop();

private:
    // (개발지식을 위한 설명) on_* 함수는 버스 handler 다. 모두 엔진 스레드에서 불리므로 오래 막으면 안 된다.
    void on_list(const msg::ListInterfaces& request);
    void on_start(const msg::StartCapture& request);
    void on_stop(const msg::StopCapture& request);
    void on_save(const msg::SaveRecentPackets& request);
    // on_record 는 해석 계층이 낸 게임 메시지 하나를 최근 목록에 넣습니다(이동처럼 잦은 메시지는 세기만 한다).
    // TCP 세그먼트 하나에 여러 메시지가 섞여 오므로, 메시지 단위로 받아야 이동 메시지만 골라 뺄 수 있다.
    void on_record(const msg::PacketEvent& event);
    void on_decode_failed(const msg::PacketDecodeFailed& failed);
    void on_interpreted(const msg::PacketsInterpreted& interpreted);

    void request_stop(const std::string& reason);
    // (앱으로서 설명) 캡처 스레드 본체. 값으로 받은 인자(string)는 스레드가 자기 복사본을 갖게 해 수명 문제를 없앤다.
    void run_capture(std::uint64_t capture, std::string interface_name, std::string server);
    void post(std::function<void()> task);  // (개발지식을 위한 설명) 작업 스레드 큐에 일을 넣는다(producer)
    void work();                            // (개발지식을 위한 설명) 작업 스레드 본체(consumer 루프)

    // (언어/문법 설명) 멤버 이름 끝의 '_' 는 멤버 변수임을 표시하는 관례(Google 스타일).
    bus::Bus& bus_;
    CaptureOptions options_;

    // 캡처 상태. 엔진 스레드(명령)와 캡처 스레드가 함께 쓴다.
    // (개발지식을 위한 설명) 두 스레드가 공유하는 값은 반드시 같은 mutex 를 잡고 읽고 써야 데이터 경쟁(data race)이 없다.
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

    // 최근 게임 메시지 100개(이동 메시지 제외)와 그 사이 뺀 이동 메시지 수. 새 캡처가 시작되면 비운다.
    // recent_capture_ 는 지금 캡처 번호로, 이전 캡처의 늦은 메시지가 새 목록에 섞이지 않게 한다.
    // (개발지식을 위한 설명) 캡처 상태와 다른 mutex 를 써서, 저장(작업 스레드)이 캡처 상태 락을 오래 잡지 않게 한다(락 분리).
    std::mutex recent_mutex_;
    std::deque<msg::PacketEvent> recent_;
    std::uint64_t recent_skipped_ = 0;
    std::uint64_t recent_capture_ = 0;

    // 명령 작업 스레드(목록 조회·파일 저장).
    // (개발지식을 위한 설명) mutex + condition_variable + deque 조합은 가장 기본적인 "작업 큐(work queue)" 구현이다.
    std::mutex task_mutex_;
    std::condition_variable task_wake_;
    std::deque<std::function<void()>> tasks_;
    bool closing_ = false;
    std::thread worker_;
};

namespace capture_detail {

// kRecentLimit 은 "현재 패킷저장" 이 보관·저장하는 최근 게임 메시지 수입니다.
// 이동 메시지를 빼고 세므로 100개면 보통 수십 초 분량의 의미 있는 메시지가 남는다.
// (언어/문법 설명) inline constexpr 변수(C++17): 헤더에 정의해도 여러 .cpp 에서 include 할 때 중복 정의 링크 오류가 나지 않는다.
inline constexpr std::size_t kRecentLimit = 100;

// is_frequent_record 는 최근 목록에서 빼는 잦은 메시지(객체 위치 갱신·이동 격자·클라이언트 이동)인지 돌려줍니다.
// 이 메시지들은 초당 수십 개씩 와서 넣으면 100개가 1~2초 만에 이동으로만 채워져, 분석할 메시지가 밀려난다.
bool is_frequent_record(const std::string& kind);

// capture_filter 는 libpcap BPF 필터 문자열입니다(Python capture_packets 의 -f 값).
// 게임 포트만 커널에서 걸러 Pi CPU 를 아끼려는 것이다. server 가 있으면 그 호스트로 더 좁힌다.
/*
 * (개발지식을 위한 설명) BPF(Berkeley Packet Filter): "ip and tcp and (port 8000 or port 4011)" 같은 문자열을
 *   pcap_compile 이 작은 바이트코드로 바꾸고, 커널이 패킷마다 그 프로그램을 실행해 맞는 것만 사용자 공간으로 올린다.
 *   필요 없는 패킷을 복사하지 않으므로 CPU·메모리를 크게 아낀다. tcpdump·Wireshark 의 캡처 필터가 같은 문법이다.
 */
std::string capture_filter(const std::string& server);

// local_time 은 epoch 초를 로컬 시간대 ISO8601(밀리초) 문자열로 바꿉니다(Python packet_monitor_core.local_time).
// 저장 파일의 time 필드를 Python 판과 같은 형식으로 남겨, 사람이 읽고 기존 도구가 읽게 한다. 예: 2026-06-01T12:00:00.123+09:00
std::string local_time(double epoch);

}  // namespace capture_detail

}  // namespace pi::adapters
