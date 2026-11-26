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
using InboxItem = std::variant<msg::UiView, msg::LogLine, msg::InterfacesListed, msg::CommandReply, msg::LatestPreview,
                               msg::FeedStatus, msg::HidStatus, msg::BattleInputsView, msg::ConfigLoaded,
                               msg::JsonFileRead, msg::JsonFileWritten, msg::ConfigSaved, msg::Shutdown>;

// kInboxLimit 은 우편함에 쌓아 둘 최대 메시지 수입니다.
// 창이 가려져 렌더가 멈춰도 10Hz 화면 모델·미리보기가 끝없이 쌓여 메모리를 먹지 않게, 넘치면 가장 오래된 것부터 버린다.
inline constexpr std::size_t kInboxLimit = 5000;

// Inbox 는 UI 메시지 우편함입니다.
// 생성자에서 UI 가 받는 모든 메시지를 구독한다(조립 단계에서 만들어야 한다, bus 규칙).
class Inbox {
public:
    explicit Inbox(bus::Bus& bus);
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

    mutable std::mutex mutex_;
    std::vector<InboxItem> items_;
    std::size_t dropped_ = 0;
};

}  // namespace pi::ui
