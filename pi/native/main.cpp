#include "hid_worker.hpp"

#include <atomic>
#include <csignal>
#include <deque>
#include <iostream>
#include <stdexcept>

namespace {

class Replies {
public:
    Replies() : writer_([this] { write(); }) {}

    ~Replies() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        wake_.notify_one();
        writer_.join();
    }

    void push(pi::Json value) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(value));
        }
        wake_.notify_one();
    }

private:
    void write() {
        for (;;) {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closed_ || !queue_.empty(); });
            if (queue_.empty()) return;
            auto value = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            std::cout << value.dump(-1, ' ', false, pi::Json::error_handler_t::replace) << '\n' << std::flush;
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<pi::Json> queue_;
    bool closed_ = false;
    std::thread writer_;
};

class SimulatedTransport : public pi::Transport {
public:
    bool keyboard(const pi::Keyboard&) override { ++count_; return true; }
    bool mouse(const pi::Mouse&) override { ++count_; return true; }
    pi::Json status() override {
        return {{"running", true}, {"keyboard", true}, {"absolute_mouse", true},
                {"protocol_mode", "report"}, {"simulated", true}, {"reports_sent", count_.load()}};
    }

private:
    std::atomic<size_t> count_{0};
};

} // namespace

int main(int argc, char** argv) {
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    Replies replies;
    try {
        constexpr int width = 1920, height = 1080;
        int cpu = -1;
        bool simulate = false;
        std::string adapter = "hci0";
        for (int i = 1; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--simulate") simulate = true;
            else if (option == "--cpu" && i + 1 < argc) cpu = std::stoi(argv[++i]);
            else if (option == "--adapter" && i + 1 < argc) adapter = argv[++i];
            else throw std::invalid_argument("invalid argument: " + option);
        }
        std::unique_ptr<pi::Transport> transport;
        if (simulate) transport = std::make_unique<SimulatedTransport>();
        else {
#ifdef PI_BLUEZ
            transport = pi::bluez_transport(adapter, "Pi5-ABS-HID");
#else
            throw std::runtime_error("BlueZ backend is available on Linux");
#endif
        }
        pi::HidWorker worker(*transport, [&](pi::Json event) { replies.push(std::move(event)); }, cpu, width, height);
        replies.push({{"type", "ready"}, {"status", worker.status()}});
        for (std::string line; std::getline(std::cin, line);) {
            int64_t id = 0;
            size_t count = 0;
            try {
                const auto request = pi::Json::parse(line);
                const auto kind = request.at("type").get<std::string>();
                if (kind == "shutdown") break;
                if (kind == "cancel") worker.cancel();
                else if (kind == "cursor_result")
                    worker.cursor_result(request.at("id").get<int64_t>(), request.at("step").get<size_t>(),
                                         request.at("confirmed").get<bool>(), request.value("detail", ""));
                else if (kind == "status") replies.push({{"type", "status"}, {"status", worker.status()}});
                else if (kind == "submit") {
                    id = request.at("id").get<int64_t>();
                    count = request.at("steps").size();
                    worker.submit(id, pi::parse_steps(request.at("steps"), width, height),
                                  request.at("jitter").get<bool>(), request.at("seed").get<uint64_t>(),
                                  request.value("verify_cursor", false));
                } else throw std::invalid_argument("unknown IPC message");
            } catch (const std::exception& error) {
                replies.push({{"type", id ? "result" : "error"}, {"id", id}, {"status", "failed"},
                              {"steps_total", count}, {"error", error.what()}});
            }
        }
    } catch (const std::exception& error) {
        replies.push({{"type", "error"}, {"error", error.what()}});
        return 1;
    }
}
