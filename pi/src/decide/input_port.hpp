// 판단 부품이 HID 입력을 내는 통로의 형태입니다.
// Hunter 같은 순수 부품이 버스·메시지 id 를 모른 채 "제출·취소"만 하게 하고, 테스트가 가짜 통로를 넣게 하려고 둡니다.
#pragma once

#include <cstdint>

#include <nlohmann/json.hpp>

#include "messages/hid.hpp"

namespace pi::decide {

// HidReadiness 는 BLE HID 상태 중 판단이 쓰는 값입니다(Python ble_status dict 의 running·keyboard·absolute_mouse).
// 입력 장치가 실제로 연결된 경우에만 그 장치를 쓰는 입력을 내려고 둔다.
struct HidReadiness {
    bool running = false;
    bool keyboard = false;
    bool absolute_mouse = false;
};

// InputPort 는 시퀀스 제출·취소 통로입니다.
// submit 은 검증에 실패하면 DecisionError 를 던지고(아무것도 보내지 않는다), 성공하면 결과를 짝지을 제출 id 를 돌려준다.
class InputPort {
public:
    virtual ~InputPort() = default;
    // submit 은 시퀀스를 검증해 제출하고 제출 id 를 돌려줍니다.
    // 검증을 제출 전에 끝내야 입력이 반쯤 나가는 일이 없어서, 실패면 예외만 던지고 아무것도 보내지 않는다.
    virtual std::int64_t submit(msg::InputOwner owner, const nlohmann::json& steps, bool jitter) = 0;
    // cancel 은 실행 중인 시퀀스를 취소합니다(결과는 cancelled 로 따로 온다).
    // HID 실행기는 한 번에 하나만 실행하므로 누가 낸 것인지와 상관없이 실행 중인 것을 멈춘다.
    virtual void cancel() = 0;
};

}  // namespace pi::decide
