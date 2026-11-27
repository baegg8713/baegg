/*
 * [파일 개요] packet_interpreter.hpp — 패킷 해석 계층을 버스에 연결하는 클래스
 *
 * (앱으로서 설명) 계층 구조(ARCHITECTURE §3)에서 "interpret/packet" 계층의 유일한 버스 연결 클래스다.
 *   adapters/capture 가 보낸 CapturedPacket 을 받아 MonitorDecoder 로 해석하고, 그 결과 PacketEvent 를 state 계층에 보낸다.
 *   App(app/app.cpp)이 생성하며, 모든 handler 는 엔진 스레드(Bus::dispatch 를 부르는 스레드)에서 돈다.
 *
 * (개발지식을 위한 설명) 발행/구독(pub-sub) 패턴: 이 클래스는 캡처 adapter 도, 상태 계층도 모른다. 메시지 타입만 안다.
 *   그래서 테스트에서는 Bus 와 이 클래스만 만들고 CapturedPacket 을 publish 한 뒤 PacketEvent 를 Recorder 로 확인할 수 있다.
 *   역압(backpressure): 캡처가 해석보다 빠르면 버스 큐가 끝없이 커지므로, 256개마다 PacketsInterpreted(처리 누적 수)를 돌려보내
 *   캡처 쪽이 "아직 처리 안 된 패킷이 4096개 이상이면 기다리게" 한다.
 *   세대 번호(capture): 캡처를 껐다 켜면 번호가 바뀌어, 이전 캡처의 늦게 도착한 패킷을 버릴 수 있다.
 */
// 패킷 해석 계층입니다(Python legacy/pi_app/packet_input.py 의 PacketInterpretation 해석 스레드 역할).
// 캡처 adapter 가 보낸 TCP 세그먼트를 MonitorDecoder 로 재조립·해석해 PacketEvent 로 상태 계층에 넘기고,
// 게임 서버가 연결을 닫으면(FIN/RST) ConnectionClosed 로 따로 알린다. 다른 계층과는 버스로만 연결된다.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "bus/bus.hpp"
#include "game_lookup.hpp"
#include "messages/packet.hpp"
#include "monitor_decoder.hpp"

namespace pi::interpret {

// PacketInterpreter 는 캡처 한 번마다 디코더 하나를 두고 패킷을 원래 순서대로 해석합니다.
// TCP 재조립은 패킷 순서에 의존하므로 버스 FIFO 순서대로 엔진 스레드에서 바로 처리한다(해석은 가벼워 작업 스레드를 두지 않는다).
// 해석 중 예외(해석 오류로 기록하지 못하는 것)가 나면 디코더 상태가 깨졌을 수 있어 그 캡처의 이후 패킷은 무시하고 캡처를 멈추게 한다.
//
// 구독: CaptureStarted(새 디코더), CapturedPacket(현재 캡처만 해석), CaptureEnded(남은 버퍼를 조각으로 흘려보냄)
// 발행: PacketEvent(레코드마다), ConnectionClosed, PacketDecodeFailed, LogLine,
//       PacketsInterpreted(현재 캡처 패킷 kPacketsInterpretedEvery 개마다, 캡처 adapter 의 역압용)
class PacketInterpreter {
public:
    // PacketInterpreter 는 버스에 구독을 등록하고 이름표(gersang_lookup.json)를 읽습니다.
    // lookup_path 를 읽지 못하면 이름 없이 해석을 이어 가고(Python 과 같다) 로그 한 줄을 남긴다.
    PacketInterpreter(bus::Bus& bus, std::string lookup_path);

    // (언어/문법 설명) = delete: 복사 생성·복사 대입을 금지. 버스에 this 를 캡처한 람다를 등록했으므로 복사본이 생기면 안 된다.
    PacketInterpreter(const PacketInterpreter&) = delete;
    PacketInterpreter& operator=(const PacketInterpreter&) = delete;

private:
    // on_started 는 새 캡처의 디코더를 만들고 이전 캡처의 상태를 버립니다.
    // 이전 캡처의 늦은 패킷이 새 캡처의 재조립 상태를 바꾸지 못하게 캡처 번호를 기억한다.
    void on_started(const msg::CaptureStarted& started);

    // on_packet 은 현재 캡처의 세그먼트 하나를 디코더에 넣고, 서버 포트 8000 의 FIN/RST 를 알립니다.
    // Python 과 같이 해석이 성공한 뒤에만 연결 종료를 보내고, 해석 예외는 PacketDecodeFailed 로 바꾼다.
    void on_packet(const msg::CapturedPacket& captured);

    // on_ended 는 캡처가 끝났을 때 디코더에 남은 바이트를 조각 레코드로 흘려보내고 디코더를 버립니다.
    // 끝까지 오지 않은 메시지를 조용히 잃지 않기 위해서다(Python decoder.finish()).
    void on_ended(const msg::CaptureEnded& ended);

    // publish_record 는 디코더 레코드 하나를 PacketEvent 로 바꿔 보냅니다.
    // 상태 계층이 쓰는 타입 있는 사건(decoded)과 Python 과 같은 전체 해석(fields)을 함께 싣는다.
    void publish_record(packet::Record record);

    // fail 은 해석 예외를 로그·PacketDecodeFailed 로 알리고 이 캡처의 이후 패킷을 무시하게 합니다.
    // 예외를 계층 밖으로 넘기지 않기 위한 한 곳이다.
    void fail(const std::string& error);

    // count_interpreted 는 현재 캡처의 패킷 하나를 처리한 것으로 세고, 간격마다 PacketsInterpreted 를 보냅니다.
    // 캡처 adapter 가 앞서 보낸 패킷 수를 상한 안에 두게 하려는 것이다. 해석 오류 뒤 버린 패킷도 센다(버스에서 빠졌으므로).
    void count_interpreted(std::uint64_t capture);

    bus::Bus& bus_;  // (언어/문법 설명) 버스는 App 이 소유하고 이 객체는 참조만 들고 있다(App 이 이 객체보다 버스를 오래 살린다).
    packet::GameLookup lookup_;
    std::unique_ptr<packet::MonitorDecoder> decoder_;  // (개발지식을 위한 설명) 캡처 중일 때만 존재(CaptureStarted 에 만들고 CaptureEnded 에 reset). 없으면 nullptr 이라 "캡처 중인가" 표시도 겸한다.
    std::optional<std::uint64_t> capture_;
    bool failed_ = false;
    std::uint64_t interpreted_ = 0;  // 현재 캡처에서 처리한 CapturedPacket 수(CaptureStarted 때 0)
};

}  // namespace pi::interpret
