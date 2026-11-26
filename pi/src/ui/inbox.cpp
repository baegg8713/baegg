#include "ui/inbox.hpp"

#include <utility>

namespace pi::ui {

namespace {

// subscribe_into 는 메시지 M 을 받아 우편함에 넣는 handler 를 등록합니다.
template <class M>
void subscribe_into(bus::Bus& bus, std::function<void(InboxItem)> push) {
    bus.subscribe<M>([push](const M& message) { push(InboxItem{message}); });
}

}  // namespace

Inbox::Inbox(bus::Bus& bus) {
    auto push = [this](InboxItem item) { this->push(std::move(item)); };
    subscribe_into<msg::UiView>(bus, push);
    subscribe_into<msg::LogLine>(bus, push);
    subscribe_into<msg::InterfacesListed>(bus, push);
    subscribe_into<msg::CommandReply>(bus, push);
    subscribe_into<msg::LatestPreview>(bus, push);
    subscribe_into<msg::FeedStatus>(bus, push);
    subscribe_into<msg::HidStatus>(bus, push);
    subscribe_into<msg::BattleInputsView>(bus, push);
    // 설정 중 시퀀스 버튼 목록만 쓴다. 나머지(보정·전투 입력 원본 등)는 판단 계층 것이라 복사하지 않는다.
    bus.subscribe<msg::ConfigLoaded>([push](const msg::ConfigLoaded& message) {
        if (message.name == msg::ConfigName::SequenceButtons) push(InboxItem{message});
    });
    subscribe_into<msg::JsonFileRead>(bus, push);
    subscribe_into<msg::JsonFileWritten>(bus, push);
    bus.subscribe<msg::ConfigSaved>([push](const msg::ConfigSaved& message) {
        if (message.name == msg::ConfigName::SequenceButtons) push(InboxItem{message});
    });
    subscribe_into<msg::Shutdown>(bus, push);
}

void Inbox::push(InboxItem item) {
    std::lock_guard lock(mutex_);
    if (items_.size() >= kInboxLimit) {
        items_.erase(items_.begin());
        dropped_++;
    }
    items_.push_back(std::move(item));
}

std::vector<InboxItem> Inbox::drain() {
    std::lock_guard lock(mutex_);
    std::vector<InboxItem> out;
    out.swap(items_);
    return out;
}

std::size_t Inbox::dropped() const {
    std::lock_guard lock(mutex_);
    return dropped_;
}

}  // namespace pi::ui
