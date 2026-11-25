#include "hid_worker.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <random>
#include <stdexcept>
#include <system_error>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#elif defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#endif

namespace pi {
namespace {

constexpr int key_hold_ms = 100;
constexpr int mouse_hold_ms = 120;
constexpr int release_gap_ms = 35;
constexpr int cursor_settle_ms = 40;
constexpr auto cursor_timeout = std::chrono::milliseconds(1200);

const std::map<std::string, Command> commands{
    {"goto", Command::Go}, {"wait", Command::Wait}, {"click", Command::Click},
    {"keyboard", Command::Key}, {"keyboard_string", Command::Text},
    {"keydown", Command::Down}, {"keyup", Command::Up}, {"mousedown", Command::MouseDown},
    {"mouseup", Command::MouseUp}, {"release", Command::Release},
};

class Cancelled : public std::runtime_error {
public:
    Cancelled() : std::runtime_error("sequence cancelled") {}
};

class CursorUnconfirmed : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

int bounded(const Json& value, int low, int high) {
    if (!value.is_number_integer() || value.get<double>() < low || value.get<double>() > high)
        throw std::invalid_argument("integer argument out of range");
    return value.get<int>();
}

Combo read_combo(const Json& value) {
    Combo combo{static_cast<uint8_t>(bounded(value.at(0), 0, 255)), {}};
    const auto& keys = value.at(1);
    if (!keys.is_array() || keys.size() > 6)
        throw std::invalid_argument("invalid keyboard report");
    for (const auto& key : keys)
        combo.keys.push_back(static_cast<uint8_t>(bounded(key, 1, 101)));
    return combo;
}

int pin_thread(int selected) {
#ifdef __linux__
    if (selected < 0) {
        cpu_set_t allowed;
        const int error = pthread_getaffinity_np(pthread_self(), sizeof allowed, &allowed);
        if (error) throw std::system_error(error, std::generic_category(), "read HID affinity");
        for (int cpu = CPU_SETSIZE - 1; cpu >= 0; --cpu) {
            if (CPU_ISSET(cpu, &allowed)) { selected = cpu; break; }
        }
    }
    if (selected < 0 || selected >= CPU_SETSIZE) throw std::invalid_argument("invalid HID CPU");
    cpu_set_t target;
    CPU_ZERO(&target);
    CPU_SET(selected, &target);
    const int error = pthread_setaffinity_np(pthread_self(), sizeof target, &target);
    if (error) throw std::system_error(error, std::generic_category(), "pin HID thread to CPU " + std::to_string(selected));
#elif defined(_WIN32)
    DWORD_PTR allowed = 0, system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system))
        throw std::runtime_error("read HID affinity failed");
    constexpr int count = sizeof(DWORD_PTR) * 8;
    if (selected < 0) {
        for (int cpu = count - 1; cpu >= 0; --cpu) {
            if (allowed & (DWORD_PTR(1) << cpu)) { selected = cpu; break; }
        }
    }
    if (selected < 0 || selected >= count || !(allowed & (DWORD_PTR(1) << selected)) ||
        !SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << selected))
        throw std::runtime_error("pin HID thread failed");
#else
    throw std::runtime_error("thread affinity is unavailable on this OS");
#endif
    if (native_cpu() != selected) throw std::runtime_error("HID CPU pin verification failed");
    return selected;
}

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

} // namespace

int native_cpu() {
#ifdef __linux__
    return sched_getcpu();
#elif defined(_WIN32)
    return static_cast<int>(GetCurrentProcessorNumber());
#else
    return -1;
#endif
}

std::vector<Step> parse_steps(const Json& source, int width, int height) {
    if (!source.is_array() || source.empty() || source.size() > 10000)
        throw std::invalid_argument("invalid sequence length");
    std::vector<Step> steps;
    bool seen_position = false;
    bool action = false;
    for (const auto& entry : source) {
        const auto name = entry.at(0).get<std::string>();
        const auto& value = entry.at(1);
        Step step{commands.at(name), name, 0, 0, {}, {}};
        if (step.command == Command::Wait) action = false;
        else if (action) throw std::invalid_argument("explicit wait required between HID actions");
        else action = true;
        switch (step.command) {
        case Command::Go:
            step.first = bounded(value.at(0), 0, width - 1);
            step.second = bounded(value.at(1), 0, height - 1);
            seen_position = true;
            break;
        case Command::Wait:
            step.first = bounded(value, 1, 3600000);
            break;
        case Command::Click: case Command::MouseDown: case Command::MouseUp:
            step.first = bounded(value, 1, 4);
            if (!seen_position || step.first == 3) throw std::invalid_argument("invalid mouse button or missing goto");
            break;
        case Command::Key: case Command::Down: case Command::Up:
            step.combo = read_combo(value);
            break;
        case Command::Text:
            step.first = bounded(value.at(1), 1, 3600000);
            if (!value.at(0).is_array() || value.at(0).empty() || value.at(0).size() > 2000)
                throw std::invalid_argument("invalid keyboard string length");
            for (const auto& character : value.at(0)) {
                if (!character.is_array() || character.empty() || character.size() > 5)
                    throw std::invalid_argument("invalid character strokes");
                auto& strokes = step.text.emplace_back();
                for (const auto& stroke : character) strokes.push_back(read_combo(stroke));
            }
            break;
        case Command::Release:
            if (!value.is_null()) throw std::invalid_argument("release requires null");
            break;
        }
        steps.push_back(std::move(step));
    }
    return steps;
}

HidWorker::HidWorker(Transport& transport, Emit emit, int cpu, int width, int height)
    : transport_(transport), emit_(std::move(emit)), width_(width), height_(height) {
    std::promise<int> ready;
    auto result = ready.get_future();
    thread_ = std::thread(&HidWorker::run, this, cpu, std::move(ready));
    try { cpu_ = result.get(); }
    catch (...) { thread_.join(); throw; }
}

HidWorker::~HidWorker() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = cancelled_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

void HidWorker::submit(int64_t id, std::vector<Step> steps, bool jitter, uint64_t seed, bool verify_cursor) {
    {
        std::lock_guard lock(mutex_);
        if (!active_) {
            pending_ = Job{id, std::move(steps), jitter, seed, verify_cursor, Clock::now()};
            active_ = true;
            cancelled_ = false;
            wake_.notify_one();
            return;
        }
    }
    emit_({{"type", "result"}, {"id", id}, {"status", "busy"}, {"steps_total", steps.size()},
           {"error", "another sequence is running"}});
}

void HidWorker::cursor_result(int64_t id, size_t step, bool confirmed, std::string detail) {
    {
        std::lock_guard lock(mutex_);
        if (!cursor_check_ || cursor_check_->id != id || cursor_check_->step != step) return;
        cursor_check_->confirmed = confirmed;
        cursor_check_->detail = std::move(detail);
    }
    wake_.notify_all();
}

void HidWorker::cancel() {
    {
        std::lock_guard lock(mutex_);
        cancelled_ = true;
    }
    wake_.notify_all();
}

Json HidWorker::status() {
    auto status = transport_.status();
    status["io_cpu"] = cpu_;
    return status;
}

void HidWorker::run(int cpu, std::promise<int> ready) {
    try { ready.set_value(pin_thread(cpu)); }
    catch (...) { ready.set_exception(std::current_exception()); return; }
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return stopping_ || pending_.has_value(); });
        if (!pending_) return;
        auto job = std::move(*pending_);
        pending_.reset();
        lock.unlock();
        execute(job);
    }
}

void HidWorker::wait(double milliseconds) {
    std::unique_lock lock(mutex_);
    if (cancelled_) throw Cancelled();
    if (milliseconds <= 0) return;
    auto deadline = Clock::now() + std::chrono::duration<double, std::milli>(milliseconds);
    if (wake_.wait_until(lock, deadline, [&] { return cancelled_; })) throw Cancelled();
}

void HidWorker::execute(const Job& job) {
    const auto started = Clock::now();
    std::mt19937_64 random(job.seed);
    std::uniform_real_distribution<double> jitter_factor(.1, 1.0);
    Json reports = Json::array(), timings = Json::array(), waits = Json::array(), release_errors = Json::array();
    Json result{{"type", "result"}, {"id", job.id}, {"status", "completed"},
                {"steps_total", job.steps.size()}, {"seed", job.jitter ? Json(job.seed) : Json(nullptr)},
                {"error", nullptr}, {"failed_step", nullptr}, {"io_cpu", native_cpu()},
                {"queue_ms", elapsed_ms(job.queued)}};
    bool keyboard_held = false, mouse_held = false;
    uint8_t modifiers = 0;
    std::vector<uint8_t> held_keys;
    Mouse mouse{};
    std::optional<std::pair<int, int>> unconfirmed_cursor;
    size_t completed = 0;

    auto report = [&](const char* channel, bool pressed, auto send) {
        const auto start = elapsed_ms(started);
        const bool accepted = send();
        reports.push_back({{"step", result["failed_step"]}, {"channel", channel}, {"pressed", pressed},
                           {"start_ms", start}, {"end_ms", elapsed_ms(started)}, {"accepted", accepted},
                           {"cpu", native_cpu()}});
        if (!accepted) throw std::runtime_error(std::string(channel) + " HID report not accepted by transport");
    };
    auto keyboard_report = [&](const Combo& extra = {}) {
        Keyboard bytes{};
        bytes[0] = modifiers | extra.modifiers;
        auto keys = held_keys;
        for (auto key : extra.keys)
            if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
        if (keys.size() > 6) throw std::invalid_argument("too many held keys");
        std::copy(keys.begin(), keys.end(), bytes.begin() + 2);
        const bool pressed = bytes[0] || !keys.empty();
        keyboard_held |= pressed;
        report("keyboard", pressed, [&] { return transport_.keyboard(bytes); });
        keyboard_held = pressed;
    };
    auto mouse_report = [&](uint8_t buttons) {
        Mouse bytes = mouse;
        bytes[0] = buttons;
        mouse_held |= buttons != 0;
        report("absolute mouse", buttons != 0, [&] { return transport_.mouse(bytes); });
        mouse_held = buttons != 0;
    };
    auto release = [&] {
        modifiers = 0;
        held_keys.clear();
        mouse[0] = 0;
        if (keyboard_held) try { keyboard_report(); }
            catch (const std::exception& error) { release_errors.push_back(error.what()); }
        if (mouse_held) try { mouse_report(0); }
            catch (const std::exception& error) { release_errors.push_back(error.what()); }
    };
    auto key = [&](const Combo& combo) {
        keyboard_report(combo);
        wait(key_hold_ms);
        keyboard_report();
        wait(release_gap_ms);
    };
    auto timed_wait = [&](int base, Json character = nullptr) {
        const auto factor = job.jitter ? jitter_factor(random) : 0.0;
        const auto requested = base * (1.0 + factor / 10.0);
        const auto before = Clock::now();
        wait(requested);
        waits.push_back({{"step", completed}, {"char", character}, {"base_ms", base},
                         {"random_factor", factor}, {"actual_ms", requested},
                         {"measured_ms", elapsed_ms(before)}});
    };
    auto confirm_cursor = [&] {
        const auto [x, y] = *unconfirmed_cursor;
        const auto deadline = Clock::now() + cursor_timeout;
        {
            std::lock_guard lock(mutex_);
            if (cancelled_) throw Cancelled();
            cursor_check_ = CursorCheck{job.id, completed, std::nullopt, {}};
        }
        emit_({{"type", "cursor_check"}, {"id", job.id}, {"step", completed}, {"x", x}, {"y", y}});
        {
            std::unique_lock lock(mutex_);
            wake_.wait_until(lock, deadline, [&] { return cancelled_ || cursor_check_->confirmed.has_value(); });
            const bool confirmed = cursor_check_->confirmed.value_or(false);
            const auto detail = cursor_check_->confirmed ? cursor_check_->detail : "cursor check timed out";
            cursor_check_.reset();
            if (cancelled_) throw Cancelled();
            if (!confirmed) throw CursorUnconfirmed("desktop cursor not confirmed at (" +
                std::to_string(x) + "," + std::to_string(y) + ") · " + detail);
        }
        unconfirmed_cursor.reset();
        wait(cursor_settle_ms);
    };

    try {
        for (const auto& step : job.steps) {
            wait(0);
            result["failed_step"] = completed;
            const auto before = elapsed_ms(started);
            const auto command = step.command;
            const bool triggers_input = command == Command::Click || command == Command::MouseDown ||
                command == Command::Key || command == Command::Down || command == Command::Text;
            const bool cursor_required = unconfirmed_cursor.has_value() && triggers_input;
            if (cursor_required) confirm_cursor();
            const auto action_started = elapsed_ms(started);
            switch (step.command) {
            case Command::Go: {
                const auto x = static_cast<unsigned>(std::nearbyint(step.first * 32767.0 / (width_ - 1)));
                const auto y = static_cast<unsigned>(std::nearbyint(step.second * 32767.0 / (height_ - 1)));
                mouse[1] = x & 255; mouse[2] = x >> 8;
                mouse[3] = y & 255; mouse[4] = y >> 8;
                mouse_report(mouse[0]);
                if (job.verify_cursor) unconfirmed_cursor.emplace(step.first, step.second);
                break;
            }
            case Command::Wait: timed_wait(step.first); break;
            case Command::Click:
                mouse_report(mouse[0] | step.first);
                wait(mouse_hold_ms);
                mouse_report(mouse[0]);
                wait(release_gap_ms);
                break;
            case Command::Key: key(step.combo); break;
            case Command::Text:
                if (modifiers || !held_keys.empty()) throw std::invalid_argument("keyboard_string while keys held");
                for (size_t index = 0; index < step.text.size(); ++index) {
                    for (const auto& stroke : step.text[index]) key(stroke);
                    if (index + 1 < step.text.size()) timed_wait(step.first, index);
                }
                break;
            case Command::Down:
                modifiers |= step.combo.modifiers;
                for (auto usage : step.combo.keys)
                    if (std::find(held_keys.begin(), held_keys.end(), usage) == held_keys.end()) held_keys.push_back(usage);
                keyboard_report();
                break;
            case Command::Up:
                modifiers &= ~step.combo.modifiers;
                for (auto usage : step.combo.keys)
                    held_keys.erase(std::remove(held_keys.begin(), held_keys.end(), usage), held_keys.end());
                keyboard_report();
                break;
            case Command::MouseDown: mouse[0] |= step.first; mouse_report(mouse[0]); break;
            case Command::MouseUp: mouse[0] &= ~step.first; mouse_report(mouse[0]); break;
            case Command::Release:
                release();
                if (!release_errors.empty()) throw std::runtime_error("HID release failed");
                break;
            }
            timings.push_back({{"step", completed}, {"command", step.name},
                               {"start_ms", before}, {"end_ms", elapsed_ms(started)}});
            if (cursor_required) timings.back()["cursor_confirm_and_settle_ms"] = action_started - before;
            ++completed;
        }
        result["failed_step"] = nullptr;
    } catch (const Cancelled& error) {
        result["status"] = "cancelled";
        result["error"] = error.what();
    } catch (const CursorUnconfirmed& error) {
        result["status"] = "cursor_unconfirmed";
        result["error"] = error.what();
    } catch (const std::exception& error) {
        result["status"] = "failed";
        result["error"] = error.what();
    }
    release();
    if (!release_errors.empty() && (result["status"] == "completed" || result["status"] == "cursor_unconfirmed")) {
        result["status"] = "failed";
        result["error"] = "HID release failed";
    }
    result["steps_completed"] = completed;
    result["elapsed_ms"] = elapsed_ms(started);
    result["completed_monotonic"] = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    result["reports"] = std::move(reports);
    result["step_timings"] = std::move(timings);
    result["waits"] = std::move(waits);
    result["release_errors"] = std::move(release_errors);
    {
        std::lock_guard lock(mutex_);
        active_ = false;
    }
    emit_(std::move(result));
}

} // namespace pi
