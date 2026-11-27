/*
 * [파일 개요] src/bus/bus.cpp — Bus 의 템플릿이 아닌 멤버 함수 구현
 *
 * (앱으로서 설명)
 *   엔진 스레드(App::start 의 루프)가 부르는 dispatch / wait 와 종료 때 부르는 close 가 여기 있다.
 *   템플릿인 subscribe / publish 는 헤더(bus.hpp)에 있다.
 *
 * (개발지식을 위한 설명)
 *   핵심은 "락은 큐를 만질 때만 짧게 잡고, handler 는 락 밖에서 부른다" 는 것이다.
 *   handler 안에서 다시 publish 해도 교착이 생기지 않고, 다른 스레드의 publish 도 handler 실행 시간 동안 막히지 않는다.
 *
 * (언어/문법 설명)
 *   템플릿은 사용하는 곳에서 코드가 만들어져야 하므로 헤더에 두고, 일반 함수는 .cpp 에 두어 한 번만 컴파일한다.
 */
#include "bus/bus.hpp"

namespace pi::bus {

/*
 * (앱으로서 설명)
 *   엔진 스레드가 10ms Tick 사이사이에 부른다. 큐에 있는 메시지(패킷, 프레임 판독, HID 결과, UI 명령 …)를
 *   하나씩 꺼내 그 타입을 구독한 모든 계층의 handler 를 순서대로 실행한다.
 *
 * (개발지식을 위한 설명)
 *   - 한 번에 limit 개까지만 처리: handler A 가 B 를 publish 하고 B 가 다시 A 를 publish 하는 무한 루프 실수가 있어도
 *     dispatch 가 영원히 돌지 않고 돌아와 엔진이 Tick 을 계속 낼 수 있다(안전장치).
 *   - 꺼낸 봉투(envelope)는 락 밖에서 처리한다. handler 가 publish 하면 큐 뒤에 붙어 같은 while 루프에서 처리된다.
 *
 * (언어/문법 설명)
 *   - Envelope envelope{std::type_index(typeid(void)), nullptr}: type_index 에는 기본 생성자가 없어서 임시 값(void)으로 먼저 채운다.
 *   - std::move(queue_.front()): 앞 원소의 shared_ptr 을 복사(참조 계수 증가) 대신 이동한다.
 *   - for (auto& handler : found->second): 범위 기반 for. found 는 반복자이고 ->second 가 vector<Handler>.
 *   - envelope.message.get(): shared_ptr 이 가진 날 포인터(void*)를 꺼낸다. 소유권은 envelope 가 계속 갖는다.
 */
std::size_t Bus::dispatch(std::size_t limit) {
    std::size_t handled = 0;
    while (handled < limit) {
        Envelope envelope{std::type_index(typeid(void)), nullptr};
        {
            std::lock_guard lock(mutex_);  // (개발지식을 위한 설명) 큐에서 하나 꺼내는 순간만 락을 잡는다.
            if (queue_.empty()) break;
            envelope = std::move(queue_.front());
            queue_.pop_front();
        }
        // handler 표는 조립 뒤 바뀌지 않으므로 락 없이 읽는다.
        auto found = handlers_.find(envelope.type);  // (언어/문법 설명) find 는 없으면 end() 반복자를 돌려준다. operator[] 와 달리 원소를 만들지 않는다.
        if (found != handlers_.end()) {
            for (auto& handler : found->second) handler(envelope.message.get());
        }
        handled++;
    }
    return handled;
}

/*
 * (앱으로서 설명)
 *   엔진 루프가 "다음 Tick 까지 남은 시간" 만큼 부른다. 그 사이 메시지가 오면 바로 깨어 처리하므로 반응이 빠르고,
 *   아무 일도 없으면 CPU 를 쓰지 않는다(Pi 의 발열·전력에 중요).
 *
 * (개발지식을 위한 설명)
 *   condition_variable 은 "가짜로 깨어남(spurious wakeup)" 이 있을 수 있어 조건(술어)을 함께 넘긴다.
 *   wait_for 는 술어가 참이 되거나 시간이 다 될 때까지 기다리고, 기다리는 동안 락을 풀어 둔다.
 *
 * (언어/문법 설명)
 *   - std::unique_lock: lock_guard 와 달리 중간에 풀었다 다시 잡을 수 있어 condition_variable 과 함께 써야 한다.
 *   - [this] { return closed_ || !queue_.empty(); } : 인자 없는 람다(술어). 락이 잡힌 상태에서 불린다.
 */
bool Bus::wait(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    wake_.wait_for(lock, timeout, [this] { return closed_ || !queue_.empty(); });
    return !queue_.empty();
}

/*
 * (앱으로서 설명) 종료(App::stop) 때 불려 엔진 스레드의 wait 를 즉시 깨운다.
 * (개발지식을 위한 설명) notify_all: 기다리는 스레드가 여럿일 수 있으니 모두 깨운다. 상태(closed_)는 락 안에서 바꿔야 깨어난 쪽이 확실히 본다.
 */
void Bus::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    wake_.notify_all();
}

bool Bus::closed() const {
    std::lock_guard lock(mutex_);  // (언어/문법 설명) mutex_ 가 mutable 이라 const 함수에서도 잠글 수 있다.
    return closed_;
}

std::size_t Bus::pending() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

}  // namespace pi::bus
