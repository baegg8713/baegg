#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>

namespace pi {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Emit = std::function<void(Json)>;
using Keyboard = std::array<uint8_t, 8>;
using Mouse = std::array<uint8_t, 5>;

class Transport {
public:
    virtual ~Transport() = default;
    virtual bool keyboard(const Keyboard& report) = 0;
    virtual bool mouse(const Mouse& report) = 0;
    virtual Json status() = 0;
};

std::unique_ptr<Transport> bluez_transport(const std::string& adapter, const std::string& name);

struct Combo {
    uint8_t modifiers{};
    std::vector<uint8_t> keys;
};

enum class Command { Go, Wait, Click, Key, Text, Down, Up, MouseDown, MouseUp, Release };

struct Step {
    Command command;
    std::string name;
    int first{};
    int second{};
    Combo combo;
    std::vector<std::vector<Combo>> text;
};

std::vector<Step> parse_steps(const Json& source, int width, int height);
int native_cpu();

class HidWorker {
public:
    HidWorker(Transport& transport, Emit emit, int cpu, int width, int height);
    ~HidWorker();

    void submit(std::int64_t id, std::vector<Step> steps, bool jitter, uint64_t seed, bool verify_cursor);
    void cursor_result(std::int64_t id, size_t step, bool confirmed, std::string detail);
    void cancel();
    Json status();

private:
    struct Job {
        std::int64_t id;
        std::vector<Step> steps;
        bool jitter;
        uint64_t seed;
        bool verify_cursor;
        Clock::time_point queued;
    };
    struct CursorCheck {
        std::int64_t id;
        size_t step;
        std::optional<bool> confirmed;
        std::string detail;
    };

    void run(int cpu, std::promise<int> ready);
    void execute(const Job& job);
    void wait(double milliseconds);

    Transport& transport_;
    Emit emit_;
    const int width_, height_;
    int cpu_ = -1;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Job> pending_;
    std::optional<CursorCheck> cursor_check_;
    bool active_ = false;
    bool cancelled_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace pi
