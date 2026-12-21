/*
 * [파일 개요] ui/inbox.hpp
 * (앱으로서 설명) UI 가 화면에 보여 줄 재료(10Hz UiView, 로그 한 줄, 명령 응답, 노트북 화면 미리보기, HID 상태 등)가
 *   버스에서 도착하면 일단 여기에 쌓인다. 렌더 루프(application.cpp apply_inbox)가 프레임마다 꺼내 UiModel 에 넘긴다.
 * (개발지식을 위한 설명) 생산자-소비자(producer-consumer) 패턴. 생산자는 엔진 스레드(버스 handler), 소비자는 메인(렌더) 스레드.
 *   두 스레드가 같은 vector 를 만지므로 mutex 로 보호하고, 소비자는 목록을 통째로 swap 해 락 구간을 아주 짧게 만든다.
 *   상한(kInboxLimit)으로 창이 멈춰 있어도 메모리가 무한히 늘지 않게 한다(넘치면 가장 오래된 것 버림 = 최신 우선).
 */
// UI 가 버스에서 받는 메시지를 렌더 스레드로 넘기는 우편함입니다.
// handler 는 엔진 스레드에서 불리고 ImGui·화면 모델은 메인 스레드 것이라, 메시지를 뮤텍스로 보호한 목록에 복사해 두고 렌더 루프가 꺼내 쓰게 합니다.
#pragma once

#include <cstddef>
#include <mutex>
#include <variant>
#include <vector>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

namespace pi::ui {

// InboxItem 은 UI 가 구독하는 메시지 하나입니다.
// 종류가 정해져 있어 variant 로 두면, 렌더 루프가 std::visit 한 번으로 화면 모델에 넘길 수 있다.
/*
 * (언어/문법 설명) std::variant<A, B, C...> 는 '여러 타입 중 정확히 하나'를 담는 타입 안전 공용체(tagged union)다.
 *   어떤 타입이 들어 있는지 기억하고, std::visit 나 std::get_if 로 꺼낸다. 상속·가상 함수 없이 메시지 종류를 하나의 목록에 담을 수 있다.
 *   'using 새이름 = 타입;' 은 타입 별칭(typedef 의 현대식 표기).
 */
using InboxItem = std::variant<msg::UiView, msg::LogLine, msg::InterfacesListed, msg::CommandReply,
                               msg::FeedStatus, msg::HidStatus, msg::BattleInputsView, msg::InputSettingsView,
                               msg::ReconnectSettingsView, msg::CameraProfilesView,
                               msg::ConfigLoaded, msg::JsonFileRead, msg::JsonFileWritten, msg::ConfigSaved,
                               msg::MobilePanelStatus, msg::Shutdown>;

// kInboxLimit 은 우편함에 쌓아 둘 최대 메시지 수입니다.
// 창이 가려져 렌더가 멈춰도 10Hz 화면 모델·미리보기가 끝없이 쌓여 메모리를 먹지 않게, 넘치면 가장 오래된 것부터 버린다.
inline constexpr std::size_t kInboxLimit = 5000;  // (언어/문법 설명) 헤더의 inline constexpr 변수: 여러 .cpp 가 include 해도 하나의 정의로 취급된다(C++17).

// Inbox 는 UI 메시지 우편함입니다.
// 생성자에서 UI 가 받는 모든 메시지를 구독한다(조립 단계에서 만들어야 한다, bus 규칙).
/*
 * (앱으로서 설명) UI 쪽 버스 구독을 한곳에 모은 클래스. 무엇을 구독하는지 보면 UI 가 받는 메시지 목록을 알 수 있다(ARCHITECTURE §5 '받는 곳: ui').
 * (개발지식을 위한 설명) Bus 규칙상 subscribe 는 dispatch 시작 전에만 해야 하므로, 생성자에서 전부 등록한다.
 */
class Inbox {
public:
    explicit Inbox(bus::Bus& bus);  // (언어/문법 설명) explicit: 인자 하나짜리 생성자가 암묵적 형변환에 쓰이지 않게 막는다.
    Inbox(const Inbox&) = delete;
    Inbox& operator=(const Inbox&) = delete;

    // drain 은 쌓인 메시지를 도착 순서대로 모두 꺼냅니다(렌더 스레드에서 프레임마다 부른다).
    // 락을 잡는 시간을 줄이려고 목록을 통째로 바꿔 꺼낸다.
    std::vector<InboxItem> drain();

    // dropped 는 넘쳐서 버린 메시지 수입니다(진단용).
    // 렌더가 멈춘 동안 메시지를 버렸는지 확인할 수 있게 센다.
    std::size_t dropped() const;

private:
    // push 는 엔진 스레드에서 메시지를 복사해 넣습니다.
    // 엔진 스레드를 오래 막지 않게 복사만 하고 화면 모델은 건드리지 않는다.
    void push(InboxItem item);

    mutable std::mutex mutex_;  // (언어/문법 설명) mutable: const 멤버 함수(dropped() const)에서도 잠글 수 있게 한다. 락은 논리적 상태가 아니기 때문.
    std::vector<InboxItem> items_;
    std::size_t dropped_ = 0;
};

}  // namespace pi::ui
