/*
 * [파일 개요] ui/inbox.cpp
 * (앱으로서 설명) UI 가 받는 메시지 13종을 버스에 구독하고, 받은 메시지를 복사해 우편함에 넣는다.
 *   ConfigLoaded·ConfigSaved 는 시퀀스 버튼 목록(SequenceButtons)만 받는다. 다른 설정은 판단 계층의 일이다.
 * (개발지식을 위한 설명) 여기의 handler 들은 모두 엔진 스레드에서 실행된다. 화면 모델을 직접 건드리지 않고 '복사해서 넣기'만 한다.
 */
#include "ui/inbox.hpp"

#include <utility>

namespace pi::ui {

namespace {

// subscribe_into 는 메시지 M 을 받아 우편함에 넣는 handler 를 등록합니다.
/*
 * (언어/문법 설명) 함수 템플릿: M 자리에 메시지 타입을 넣어 같은 코드를 타입마다 찍어 낸다.
 *   subscribe_into<msg::UiView>(bus, push) 처럼 <> 로 타입을 명시해 부른다.
 *   람다 '[push](const M& message) { ... }' 의 [push] 는 캡처 목록: push 함수 객체를 값으로 복사해 람다 안에 보관한다.
 */
template <class M>
void subscribe_into(bus::Bus& bus, std::function<void(InboxItem)> push) {
    bus.subscribe<M>([push](const M& message) { push(InboxItem{message}); });
}

}  // namespace

// (앱으로서 설명) 여기 나열된 메시지 순서는 InboxItem variant 의 타입 목록과 같다. 새 메시지를 UI 가 받게 하려면 두 곳 모두 고친다(ARCHITECTURE §14).
Inbox::Inbox(bus::Bus& bus) {
    auto push = [this](InboxItem item) { this->push(std::move(item)); };  // (언어/문법 설명) [this] 캡처: 람다 안에서 이 Inbox 객체의 멤버 함수 push 를 부르려고 this 포인터를 잡는다.
    subscribe_into<msg::UiView>(bus, push);
    subscribe_into<msg::LogLine>(bus, push);
    subscribe_into<msg::InterfacesListed>(bus, push);
    subscribe_into<msg::CommandReply>(bus, push);
    subscribe_into<msg::FeedStatus>(bus, push);
    subscribe_into<msg::HidStatus>(bus, push);
    subscribe_into<msg::BattleInputsView>(bus, push);
    subscribe_into<msg::InputSettingsView>(bus, push);
    subscribe_into<msg::ReconnectSettingsView>(bus, push);
    subscribe_into<msg::CameraProfilesView>(bus, push);
    // 설정 중 시퀀스 버튼 목록과 휴대폰 배정만 쓴다. 나머지(보정·전투 입력 원본 등)는 판단 계층 것이라 복사하지 않는다.
    bus.subscribe<msg::ConfigLoaded>([push](const msg::ConfigLoaded& message) {
        if (message.name == msg::ConfigName::SequenceButtons || message.name == msg::ConfigName::MobileSlots)
            push(InboxItem{message});
    });
    subscribe_into<msg::JsonFileRead>(bus, push);
    subscribe_into<msg::JsonFileWritten>(bus, push);
    bus.subscribe<msg::ConfigSaved>([push](const msg::ConfigSaved& message) {
        if (message.name == msg::ConfigName::SequenceButtons || message.name == msg::ConfigName::MobileSlots)
            push(InboxItem{message});
    });
    subscribe_into<msg::MobilePanelStatus>(bus, push);
    subscribe_into<msg::Shutdown>(bus, push);
}

/*
 * (개발지식을 위한 설명) 엔진 스레드에서 불린다. 가득 차면 맨 앞(가장 오래된 것)을 지우고 센다.
 *   vector 앞 삭제는 O(n) 이지만 넘칠 때(렌더가 멈춘 비정상 상황)만 일어나므로 단순함을 택했다.
 * (언어/문법 설명) std::lock_guard lock(mutex_); 는 생성 때 잠그고 블록을 벗어날 때(소멸자) 자동으로 푼다(RAII).
 *   템플릿 인자 <std::mutex> 를 생략한 것은 C++17 클래스 템플릿 인자 추론(CTAD).
 */
void Inbox::push(InboxItem item) {
    std::lock_guard lock(mutex_);
    if (items_.size() >= kInboxLimit) {
        items_.erase(items_.begin());
        dropped_++;
    }
    items_.push_back(std::move(item));
}

// (개발지식을 위한 설명) 빈 vector 와 swap 해 O(1) 로 꺼낸다. 락은 swap 하는 순간만 잡히고, 실제 처리(model.apply)는 락 밖에서 한다.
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
