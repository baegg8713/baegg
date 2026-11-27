/*
 * [파일 개요] transport.hpp
 * (앱으로서 설명) 이 앱은 Raspberry Pi 가 노트북에게 "블루투스 키보드 + 마우스" 인 척하며 거상 게임에 입력을 넣는다.
 *   판단 계층이 정한 입력 시퀀스는 HidAdapter → HidWorker(실행기) → Transport(전송) 순서로 내려와 실제 바이트가 된다.
 *   이 헤더는 그 마지막 단계, 즉 "완성된 HID 보고서(8바이트 키보드 / 5바이트 마우스)를 노트북으로 내보내는 구멍"의 모양을 정한다.
 *   실제 구현은 두 가지다: BlueZ 로 진짜 BLE 를 쓰는 Bluez(bluez_transport.cpp), 아무 데도 안 보내고 개수만 세는 SimulatedTransport(아래).
 * (개발지식을 위한 설명) HID(Human Interface Device) 는 키보드·마우스가 호스트에게 "보고서(report)" 라는 고정 형식 바이트 묶음을
 *   보내는 규격이다. 어떤 바이트가 무슨 뜻인지는 장치가 처음에 알려 주는 Report Map(서술자)이 정한다.
 *   여기 Keyboard·Mouse 배열의 바이트 배치는 bluez_transport.cpp 의 report_map() 과 한 바이트도 어긋나면 안 된다.
 *   또한 이 파일은 "포트와 어댑터(Ports and Adapters)" 패턴의 포트 역할을 한다: 실행기는 인터페이스만 알고,
 *   하드웨어 구현을 갈아 끼울 수 있어 BlueZ 없는 개발 PC·테스트에서도 같은 코드 경로를 돌릴 수 있다.
 * (언어/문법 설명) 헤더에는 선언(모양)만 두고 GIO 같은 무거운 의존은 .cpp 안에 숨긴다. 그래서 이 헤더를 include 하는 쪽은
 *   GLib 헤더를 몰라도 컴파일된다(컴파일 방화벽 효과).
 */
// HID 보고서 전송 경계입니다(HID adapter 안쪽).
// 실행기(HidWorker)를 BLE 구현과 떼어 놓아, BlueZ 가 없는 PC·테스트에서도 SimulatedTransport 로 같은 실행 흐름을 시험하게 합니다.
// 원본: legacy/native/hid_worker.hpp(Transport, Keyboard, Mouse), legacy/native/main.cpp(SimulatedTransport), legacy/native/bluez.cpp.
#pragma once  // (언어/문법 설명) #pragma once: 같은 번역 단위에서 이 헤더가 두 번 include 되어도 한 번만 처리하게 하는 include guard 대용.

#include <array>  // (언어/문법 설명) std::array: 크기가 컴파일 시간에 고정된 배열(C 배열 + 값 복사·비교·size() 지원).
#include <atomic>  // (언어/문법 설명) std::atomic: 락 없이 여러 스레드가 안전하게 읽고 쓸 수 있는 변수.
#include <cstddef>
#include <cstdint>  // (언어/문법 설명) std::uint8_t 등 크기가 정확한 정수 타입. 바이트 프로토콜에서는 int 대신 이것을 쓴다.
#include <functional>  // (언어/문법 설명) std::function: 함수·람다·함수 객체를 담는 타입 소거(type-erased) 호출 래퍼.
#include <memory>  // (언어/문법 설명) std::unique_ptr 등 스마트 포인터.
#include <string>

#include <nlohmann/json.hpp>  // (개발지식을 위한 설명) nlohmann/json: 헤더 전용 C++ JSON 라이브러리. Python dict 처럼 json 값을 다룬다.

namespace pi::adapters {  // (언어/문법 설명) C++17 중첩 네임스페이스 표기. namespace pi { namespace adapters { 와 같다.

// Json 은 전송 상태(status)를 담는 nlohmann::json 별칭입니다.
// BlueZ 상태 키(protocol_mode, boot_keyboard 등)가 전송마다 달라 고정 struct 대신 사전으로 둡니다.
using Json = nlohmann::json;  // (언어/문법 설명) using 별칭 = 타입; 은 typedef 의 현대식 표기다.

// Keyboard 는 HID 부트 키보드 형식의 8바이트 보고서입니다.
// Report Map 의 Report ID 1 과 같은 배치여야 Windows 가 키로 해석한다.
// [0]=modifier 비트(LCtrl..RGUI), [1]=예약 0, [2..7]=눌린 키 usage 최대 6개.
// (개발지식을 위한 설명) 표준 HID 키보드 보고서: 수정키 1바이트(비트마다 Ctrl/Shift/Alt/GUI 좌우) + 예약 + 키 코드 6칸.
// (개발지식을 위한 설명) 6칸이라 동시에 최대 6개 키만 누를 수 있다(이른바 6KRO, 6-key rollover). 0 은 "빈 칸" 이다.
using Keyboard = std::array<std::uint8_t, 8>;

// Mouse 는 절대좌표 마우스 5바이트 보고서입니다.
// Report Map 의 Report ID 3 과 같은 배치여야 Windows 가 같은 픽셀로 되돌린다.
// [0]=버튼 비트(1=왼쪽, 2=오른쪽, 4=가운데), [1..2]=X, [3..4]=Y(각 little-endian uint16, 0..32767).
// (개발지식을 위한 설명) 절대좌표 마우스는 "얼마나 움직였나(상대)" 가 아니라 "화면의 어디인가" 를 0..32767 범위로 보낸다.
// (앱으로서 설명) 그래서 Windows 의 마우스 가속·현재 커서 위치와 상관없이 desktop 1920×1080 의 원하는 픽셀로 바로 이동할 수 있다(게임 클릭 정확도의 핵심).
// (언어/문법 설명) little-endian: 16비트 값의 낮은 바이트를 먼저 놓는 순서. X=0x1234 면 [1]=0x34, [2]=0x12.
using Mouse = std::array<std::uint8_t, 5>;

// LogFn 은 전송이 남기는 진단 한 줄(BLE PIN·정리 실패 등)을 받는 함수입니다.
// 옛 pi_hid 는 stderr 로 썼고 Python 이 앱 로그로 옮겼다. 이제 adapter 가 msg::LogLine 으로 바꿔 버스에 낸다.
// 아무 스레드(GLib 루프 스레드 포함)에서 불릴 수 있다.
// (언어/문법 설명) std::function<void(std::string)> 은 "string 하나를 받고 아무것도 돌려주지 않는 호출 가능한 것" 이다.
// (언어/문법 설명) 인자를 값(std::string)으로 받으면 호출자가 std::move 로 넘길 때 복사 없이 소유권을 옮길 수 있다.
using LogFn = std::function<void(std::string)>;

// Transport 는 완성된 보고서를 노트북으로 보내는 경계입니다.
// 실행기를 BLE 구현과 떼어 놓아 모의 전송으로 같은 실행 흐름을 시험하려고 존재합니다.
// keyboard·mouse 는 HID 실행 스레드에서, status 는 adapter 서비스 스레드에서 불린다. 반환 false 는 "전송이 받지 않음"이다.
/*
 * (앱으로서 설명) Transport 는 HidWorker 가 "이 보고서 보내 줘" 라고 부르는 유일한 출구다.
 *   keyboard()/mouse() 는 HID 실행 스레드(고정 CPU)에서, status() 는 HidAdapter 서비스 스레드(0.5초 주기)에서 불린다.
 *   status() 의 JSON(running/keyboard/absolute_mouse/protocol_mode ...)이 HidStatus 메시지로 바뀌어 연결 탭과 판단 계층에 간다.
 * (개발지식을 위한 설명) 인터페이스(추상 클래스) + 구현 교체 = 의존성 역전. 테스트 대역(test double) 으로
 *   SimulatedTransport 를 넣으면 블루투스 하드웨어 없이 실행기 로직(순서·취소·해제)을 검증할 수 있다.
 *   반환 false 는 "전송 계층이 받지 않았다" 이고, 실행기는 이를 예외로 바꿔 시퀀스를 실패시키고 해제를 시도한다.
 * (언어/문법 설명) virtual ... = 0 은 순수 가상 함수(구현 없음)이고, 하나라도 있으면 그 클래스는 추상 클래스라 직접 만들 수 없다.
 *   다형적으로 쓰는 기반 클래스는 소멸자를 virtual 로 둬야 unique_ptr<Transport> 로 지울 때 파생 클래스 소멸자가 불린다.
 */
class Transport {
public:
    virtual ~Transport() = default;  // (언어/문법 설명) = default: 컴파일러가 만드는 기본 구현을 쓰라는 뜻. virtual 이라 파생 소멸자까지 호출된다.
    virtual bool keyboard(const Keyboard& report) = 0;  // (언어/문법 설명) const 참조(const Keyboard&)로 받아 8바이트 복사도 피하고 수정도 막는다.
    virtual bool mouse(const Mouse& report) = 0;
    virtual Json status() = 0;
};

// SimulatedTransport 는 BLE 없이 모든 보고서를 받아들였다고 답하는 모의 전송입니다.
// 하드웨어 없는 테스트와 BlueZ 가 없는 PC 에서 실행기의 순서·취소·해제를 검증하려고 존재합니다.
// status 의 reports_sent 로 보낸 보고서 수를 확인할 수 있다(옛 --simulate 와 같은 키).
/*
 * (앱으로서 설명) PI_HID_SIMULATE=1 또는 HidOptions.simulate 일 때 쓰는 가짜 전송이다. 통합 테스트(tests/app)와
 *   BlueZ 없는 개발 PC 에서 "블루투스 연결/광고" 버튼을 눌러도 실제 앱과 같은 흐름(SubmitSequence → SequenceFinished)이 돈다.
 * (개발지식을 위한 설명) 모든 보고서를 수락(true)하므로 실패 경로는 시험하지 못한다. 실패 주입이 필요하면 테스트에서
 *   별도 Transport 파생 클래스를 만든다(tests/adapters/hid 참고).
 * (언어/문법 설명) final: 이 클래스를 더 상속하지 못하게 막는다(컴파일러가 가상 호출을 직접 호출로 최적화할 여지도 생긴다).
 *   : public Transport 는 public 상속, 즉 "SimulatedTransport 는 Transport 이다(is-a)" 관계다.
 */
class SimulatedTransport final : public Transport {
public:
    // keyboard·mouse 는 보고서 내용을 버리고 개수만 세며 항상 수락(true)합니다.
    // 실제 전송 없이 실행 흐름(순서·취소·해제)만 시험하게 하려는 것이다.
    // (언어/문법 설명) override: 기반 클래스의 가상 함수를 재정의한다고 명시. 시그니처가 틀리면 컴파일 오류가 나 실수를 잡는다.
    // (언어/문법 설명) 매개변수 이름을 생략(const Keyboard&)하면 '안 쓰는 인자' 경고 없이 받기만 한다.
    bool keyboard(const Keyboard&) override {
        ++count_;  // (언어/문법 설명) atomic 의 ++ 는 원자적 fetch_add 라 두 스레드가 동시에 해도 개수가 빠지지 않는다.
        return true;
    }
    bool mouse(const Mouse&) override {
        ++count_;
        return true;
    }
    // status 는 BlueZ 전송과 같은 키에 simulated·reports_sent 를 더해 돌려줍니다.
    // 상태 표시가 모의 모드에서도 같은 형태를 읽고, 테스트가 보낸 보고서 수를 확인하게 한다.
    Json status() override {
        // (언어/문법 설명) {{"키", 값}, ...} 중괄호 초기화 목록을 nlohmann::json 이 객체(사전)로 해석한다.
        return {{"running", true}, {"keyboard", true}, {"absolute_mouse", true},
                {"protocol_mode", "report"}, {"simulated", true}, {"reports_sent", count_.load()}};  // (언어/문법 설명) load(): atomic 값을 원자적으로 읽는다.
    }

private:
    // HID 실행 스레드가 늘리고 서비스 스레드가 status 에서 읽으므로 atomic 이다.
    std::atomic<std::size_t> count_{0};  // (언어/문법 설명) {0} 은 중괄호(유니폼) 초기화. 멤버 선언에서 바로 초기값을 준다(default member initializer).
};

// make_bluez_transport 는 BlueZ GATT HID(HOGP) 주변기기 전송을 만듭니다.
// 생성이 끝나면 광고·GATT 등록까지 마친 상태이고, 실패하면(BlueZ 없음·권한 없음·어댑터 없음) 예외를 던집니다.
// adapter 는 "hci0" 같은 이름, name 은 광고 LocalName·어댑터 Alias(노트북이 이 이름으로 페어링해 두었으므로 바꾸지 않는다).
/*
 * (앱으로서 설명) HidAdapter::start_service 가 "블루투스 연결 / 광고" 버튼(HidControl Start)을 받으면 이 함수를 불러
 *   노트북이 페어링할 수 있는 BLE 장치 Pi5-ABS-HID 를 띄운다. 돌려받은 객체가 살아 있는 동안 광고·GATT 등록이 유지된다.
 * (개발지식을 위한 설명) 팩토리 함수: 구체 타입(Bluez)은 .cpp 의 익명 네임스페이스에 숨기고 추상 타입 포인터만 돌려준다.
 *   생성 실패는 nullptr 가 아니라 예외로 알린다(실패 사유 문자열이 HidStatus.error 로 화면에 보인다).
 * (언어/문법 설명) std::unique_ptr<Transport> 반환: 호출자가 단독 소유권을 갖고, 스코프를 벗어나거나 reset 하면 자동으로 delete 된다.
 */
std::unique_ptr<Transport> make_bluez_transport(const std::string& adapter, const std::string& name, LogFn log);

}  // namespace pi::adapters
