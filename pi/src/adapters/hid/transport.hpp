// HID 보고서 전송 경계입니다(HID adapter 안쪽).
// 실행기(HidWorker)를 BLE 구현과 떼어 놓아, BlueZ 가 없는 PC·테스트에서도 SimulatedTransport 로 같은 실행 흐름을 시험하게 합니다.
// 원본: legacy/native/hid_worker.hpp(Transport, Keyboard, Mouse), legacy/native/main.cpp(SimulatedTransport), legacy/native/bluez.cpp.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace pi::adapters {

// Json 은 전송 상태(status)를 담는 nlohmann::json 별칭입니다.
// BlueZ 상태 키(protocol_mode, boot_keyboard 등)가 전송마다 달라 고정 struct 대신 사전으로 둡니다.
using Json = nlohmann::json;

// Keyboard 는 HID 부트 키보드 형식의 8바이트 보고서입니다.
// Report Map 의 Report ID 1 과 같은 배치여야 Windows 가 키로 해석한다.
// [0]=modifier 비트(LCtrl..RGUI), [1]=예약 0, [2..7]=눌린 키 usage 최대 6개.
using Keyboard = std::array<std::uint8_t, 8>;

// Mouse 는 절대좌표 마우스 5바이트 보고서입니다.
// Report Map 의 Report ID 3 과 같은 배치여야 Windows 가 같은 픽셀로 되돌린다.
// [0]=버튼 비트(1=왼쪽, 2=오른쪽, 4=가운데), [1..2]=X, [3..4]=Y(각 little-endian uint16, 0..32767).
using Mouse = std::array<std::uint8_t, 5>;

// LogFn 은 전송이 남기는 진단 한 줄(BLE PIN·정리 실패 등)을 받는 함수입니다.
// 옛 pi_hid 는 stderr 로 썼고 Python 이 앱 로그로 옮겼다. 이제 adapter 가 msg::LogLine 으로 바꿔 버스에 낸다.
// 아무 스레드(GLib 루프 스레드 포함)에서 불릴 수 있다.
using LogFn = std::function<void(std::string)>;

// Transport 는 완성된 보고서를 노트북으로 보내는 경계입니다.
// 실행기를 BLE 구현과 떼어 놓아 모의 전송으로 같은 실행 흐름을 시험하려고 존재합니다.
// keyboard·mouse 는 HID 실행 스레드에서, status 는 adapter 서비스 스레드에서 불린다. 반환 false 는 "전송이 받지 않음"이다.
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool keyboard(const Keyboard& report) = 0;
    virtual bool mouse(const Mouse& report) = 0;
    virtual Json status() = 0;
};

// SimulatedTransport 는 BLE 없이 모든 보고서를 받아들였다고 답하는 모의 전송입니다.
// 하드웨어 없는 테스트와 BlueZ 가 없는 PC 에서 실행기의 순서·취소·해제를 검증하려고 존재합니다.
// status 의 reports_sent 로 보낸 보고서 수를 확인할 수 있다(옛 --simulate 와 같은 키).
class SimulatedTransport final : public Transport {
public:
    // keyboard·mouse 는 보고서 내용을 버리고 개수만 세며 항상 수락(true)합니다.
    // 실제 전송 없이 실행 흐름(순서·취소·해제)만 시험하게 하려는 것이다.
    bool keyboard(const Keyboard&) override {
        ++count_;
        return true;
    }
    bool mouse(const Mouse&) override {
        ++count_;
        return true;
    }
    // status 는 BlueZ 전송과 같은 키에 simulated·reports_sent 를 더해 돌려줍니다.
    // 상태 표시가 모의 모드에서도 같은 형태를 읽고, 테스트가 보낸 보고서 수를 확인하게 한다.
    Json status() override {
        return {{"running", true}, {"keyboard", true}, {"absolute_mouse", true},
                {"protocol_mode", "report"}, {"simulated", true}, {"reports_sent", count_.load()}};
    }

private:
    // HID 실행 스레드가 늘리고 서비스 스레드가 status 에서 읽으므로 atomic 이다.
    std::atomic<std::size_t> count_{0};
};

// make_bluez_transport 는 BlueZ GATT HID(HOGP) 주변기기 전송을 만듭니다.
// 생성이 끝나면 광고·GATT 등록까지 마친 상태이고, 실패하면(BlueZ 없음·권한 없음·어댑터 없음) 예외를 던집니다.
// adapter 는 "hci0" 같은 이름, name 은 광고 LocalName·어댑터 Alias(노트북이 이 이름으로 페어링해 두었으므로 바꾸지 않는다).
std::unique_ptr<Transport> make_bluez_transport(const std::string& adapter, const std::string& name, LogFn log);

}  // namespace pi::adapters
