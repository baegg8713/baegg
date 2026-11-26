// Bus 는 계층 사이를 잇는 유일한 통로인 타입별 메시지 버스입니다.
// 계층이 서로의 객체·멤버를 직접 부르지 않고 메시지만 주고받게 해, 한 계층을 바꾸거나 떼어 내도 다른 계층이 컴파일·동작에 영향을 받지 않게 합니다.
//
// 규칙
// - subscribe 는 조립(app) 단계에서만 부른다. dispatch 가 시작된 뒤 구독을 바꾸지 않는다(락 없이 handler 표를 읽는다).
// - publish 는 어느 스레드에서 불러도 된다(큐에 넣기만 한다). 메시지는 값으로 복사되어 들어간다.
// - handler 는 dispatch 를 부른 스레드(엔진 스레드 하나)에서만 실행된다. 그래서 계층 내부 상태에는 락이 필요 없다.
//   외부 경계(adapter)의 handler 는 오래 막지 말고 자기 스레드의 큐로 넘겨야 한다.
// - 처리 순서는 publish 순서(FIFO)다. handler 안에서 publish 한 메시지는 큐 뒤에 붙고 같은 dispatch 안에서 처리된다.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pi::bus {

class Bus {
public:
    Bus() = default;
    Bus(const Bus&) = delete;
    Bus& operator=(const Bus&) = delete;

    // subscribe 는 메시지 타입 M 의 handler 를 등록합니다.
    // 계층은 생성자에서 자기가 받을 메시지만 등록하므로, 무엇에 의존하는지가 생성자 한 곳에 드러납니다.
    template <class M>
    void subscribe(std::function<void(const M&)> handler) {
        handlers_[std::type_index(typeid(M))].push_back(
            [handler = std::move(handler)](const void* message) { handler(*static_cast<const M*>(message)); });
    }

    // publish 는 메시지를 큐 끝에 넣고 dispatch 를 기다리는 스레드를 깨웁니다.
    // 받는 쪽이 없어도 오류가 아니다(그 계층이 빠진 조립·테스트에서도 보내는 쪽이 그대로 동작하게).
    template <class M>
    void publish(M message) {
        auto holder = std::make_shared<M>(std::move(message));
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(Envelope{std::type_index(typeid(M)), std::move(holder)});
            published_++;
        }
        wake_.notify_one();
    }

    // dispatch 는 큐가 빌 때까지 메시지를 꺼내 handler 를 부르고, 처리한 개수를 돌려줍니다.
    // handler 가 끝없이 서로를 부르는 실수가 엔진을 멈추지 않게 한 번에 limit 개까지만 처리한다.
    std::size_t dispatch(std::size_t limit = 100000);

    // wait 는 큐에 메시지가 생기거나 timeout 이 지나거나 close 될 때까지 기다립니다.
    // 엔진 루프가 바쁜 대기 없이 잠들게 하려고 존재한다. 반환: 메시지가 있으면 true.
    bool wait(std::chrono::milliseconds timeout);

    // close 는 wait 중인 스레드를 깨우고 이후 wait 가 바로 돌아가게 합니다.
    // 종료할 때 엔진 루프가 timeout 까지 기다리지 않게 한다.
    void close();
    bool closed() const;

    // pending 은 아직 처리하지 않은 메시지 수입니다(테스트·진단용).
    std::size_t pending() const;

private:
    struct Envelope {
        std::type_index type;
        std::shared_ptr<void> message;
    };
    using Handler = std::function<void(const void*)>;

    std::unordered_map<std::type_index, std::vector<Handler>> handlers_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Envelope> queue_;
    std::size_t published_ = 0;
    bool closed_ = false;
};

// Recorder 는 테스트가 계층이 내보낸 메시지 M 을 모아 확인하게 하는 도구입니다.
// 계층을 버스에만 붙여 입력 메시지를 넣고 출력 메시지를 보는 방식으로, 다른 계층 없이 단위 테스트하게 한다.
template <class M>
class Recorder {
public:
    explicit Recorder(Bus& bus) {
        bus.subscribe<M>([this](const M& message) { messages.push_back(message); });
    }
    std::vector<M> messages;

    const M& last() const { return messages.back(); }
    bool empty() const { return messages.empty(); }
    std::size_t size() const { return messages.size(); }
    void clear() { messages.clear(); }
};

}  // namespace pi::bus
