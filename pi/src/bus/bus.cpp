#include "bus/bus.hpp"

namespace pi::bus {

std::size_t Bus::dispatch(std::size_t limit) {
    std::size_t handled = 0;
    while (handled < limit) {
        Envelope envelope{std::type_index(typeid(void)), nullptr};
        {
            std::lock_guard lock(mutex_);
            if (queue_.empty()) break;
            envelope = std::move(queue_.front());
            queue_.pop_front();
        }
        // handler 표는 조립 뒤 바뀌지 않으므로 락 없이 읽는다.
        auto found = handlers_.find(envelope.type);
        if (found != handlers_.end()) {
            for (auto& handler : found->second) handler(envelope.message.get());
        }
        handled++;
    }
    return handled;
}

bool Bus::wait(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    wake_.wait_for(lock, timeout, [this] { return closed_ || !queue_.empty(); });
    return !queue_.empty();
}

void Bus::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    wake_.notify_all();
}

bool Bus::closed() const {
    std::lock_guard lock(mutex_);
    return closed_;
}

std::size_t Bus::pending() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

}  // namespace pi::bus
