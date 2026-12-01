/*
 * [파일 개요] src/decide/input_port.hpp
 * (앱으로서 설명) 판단 부품(특히 필드 자동 사냥 Hunter)이 HID 입력(키·마우스 시퀀스)을 "제출"하고 "취소"하는 통로의 모양을 정한다.
 *   실제 구현은 DecisionEngine 안의 EnginePort 로, SubmitSequence·CancelSequence 메시지를 버스에 publish 한다.
 * (개발지식을 위한 설명) 포트(Port) 인터페이스 = 의존성 역전(DIP). Hunter 는 "버스"를 모르고 이 추상 클래스만 안다.
 *   테스트는 가짜 InputPort 를 넣어 무엇이 제출됐는지 기록할 수 있다(mock 라이브러리 없이 손으로 만든 대역).
 */
// 판단 부품이 HID 입력을 내는 통로의 형태입니다.
// Hunter 같은 순수 부품이 버스·메시지 id 를 모른 채 "제출·취소"만 하게 하고, 테스트가 가짜 통로를 넣게 하려고 둡니다.
#pragma once

#include <cstdint>

#include <nlohmann/json.hpp>

#include "common/input_settings.hpp"
#include "messages/hid.hpp"

namespace pi::decide {

// HidReadiness 는 BLE HID 상태 중 판단이 쓰는 값입니다(Python ble_status dict 의 running·keyboard·absolute_mouse).
// 입력 장치가 실제로 연결된 경우에만 그 장치를 쓰는 입력을 내려고 둔다.
/*
 * (앱으로서 설명) HidReadiness 는 블루투스 HID 가 켜졌는지(running), 노트북(Windows)이 키보드·절대좌표 마우스 보고서를
 *   구독했는지를 나타낸다. 예: 마우스만 연결됐으면 키 입력 시퀀스는 거부된다(input_arbiter.cpp check_run).
 * (개발지식을 위한 설명) 상태를 bool 세 개의 작은 값 객체로 넘겨, 판단 코드가 HID adapter 객체를 직접 읽지 않게 한다.
 * (언어/문법 설명) 멤버 기본 초기화(default member initializer) "= false" 로, HidReadiness{} 만 써도 모두 false 가 된다.
 */
struct HidReadiness {
    bool running = false;
    bool keyboard = false;
    bool absolute_mouse = false;
};

// InputPort 는 시퀀스 제출·취소 통로입니다.
// submit 은 검증에 실패하면 DecisionError 를 던지고(아무것도 보내지 않는다), 성공하면 결과를 짝지을 제출 id 를 돌려준다.
/*
 * (앱으로서 설명) InputPort 는 "입력을 한 건 보낸다 / 지금 실행 중인 것을 멈춘다" 두 동작만 가진 통로다.
 *   submit 의 반환 id 는 나중에 HID 가 보내는 SequenceFinished{id} 와 짝지을 때 쓴다.
 * (개발지식을 위한 설명) 비동기 요청-응답 짝짓기: 요청 시 id 를 받고, 결과 메시지가 같은 id 로 돌아오면 주인에게 배달한다.
 * (언어/문법 설명) 순수 가상 함수(= 0)가 있는 추상 클래스라 직접 만들 수 없고 상속해 구현해야 한다.
 *   가상 소멸자(virtual ~InputPort)는 부모 포인터로 자식을 지울 때 자식 소멸자가 불리게 하는 관례다.
 */
class InputPort {
public:
    virtual ~InputPort() = default;  // (언어/문법 설명) = default: 컴파일러가 만드는 기본 소멸자를 쓰되 virtual 로 선언한다.
    // submit 은 시퀀스를 검증해 제출하고 제출 id 를 돌려줍니다.
    // 검증을 제출 전에 끝내야 입력이 반쯤 나가는 일이 없어서, 실패면 예외만 던지고 아무것도 보내지 않는다.
    // kind 는 입력 종류이고, 우선순위(입력 설정)와 결과의 주인(owner)이 여기서 정해진다.
    virtual std::int64_t submit(common::InputKind kind, const nlohmann::json& steps, bool jitter) = 0;  // (언어/문법 설명) std::int64_t: <cstdint> 의 정확히 64비트 부호 있는 정수. nlohmann::json 은 JSON 값 하나를 담는 동적 타입.
    // cancel 은 실행 중인 시퀀스를 취소합니다(결과는 cancelled 로 따로 온다).
    // HID 실행기는 한 번에 하나만 실행하므로 누가 낸 것인지와 상관없이 실행 중인 것을 멈춘다.
    virtual void cancel() = 0;
};

}  // namespace pi::decide
