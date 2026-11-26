// HidAdapter 구현입니다(hid_adapter.hpp).
// 엔진 스레드의 handler 는 검증·넘기기만 하고, BlueZ 시작·중지와 상태 폴링은 서비스 스레드가, 입력 실행은 HidWorker 스레드가 한다.
#include "adapters/hid/hid_adapter.hpp"

#include <chrono>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <utility>
#ifdef __linux__
#include <sched.h>
#endif

#include "adapters/hid/hid_worker.hpp"
#include "adapters/hid/transport.hpp"
#include "common/sequence.hpp"
#include "messages/storage.hpp"

namespace pi::adapters {
namespace {

// kStatusPeriod 는 HidStatus 를 다시 보내는 주기(0.5초)입니다.
// 명령이 없어도 주기적으로 보내야 판단 계층·연결 탭이 키보드·마우스 구독 변화를 알 수 있다(Python BluetoothService 와 같다).
constexpr auto kStatusPeriod = std::chrono::milliseconds(500);

// kLogSource 는 이 adapter 가 내는 LogLine 의 source 값입니다.
// 로그 화면·기록에서 HID 진단을 다른 부품과 구분하려고 둔다.
constexpr const char* kLogSource = "hid";

// finished 는 실행기에 넘기지 못한 제출의 결과(busy·검증 실패·서비스 없음)를 만듭니다.
// 제출마다 결과가 정확히 한 번 나가야 판단 계층이 기다림을 풀 수 있기 때문이다.
msg::SequenceFinished finished(const msg::SubmitSequence& message, msg::SequenceStatus status, int steps_total,
                               std::string error) {
    msg::SequenceFinished out;
    out.id = message.id;
    out.owner = message.owner;
    out.result.status = status;
    out.result.steps_total = steps_total;
    out.result.error = std::move(error);
    return out;
}

// resolve_cpu 는 실행 스레드를 고정할 CPU 를 정합니다: 옵션 → PI_HID_CPU → -1(허용 CPU 중 최대).
// reserve_input_cpu 가 앱 affinity 에서 그 CPU 를 뺀 뒤라 -1 로 고르면 다른 CPU 가 골라지므로 환경 변수를 먼저 본다.
int resolve_cpu(const HidOptions& options) {
    if (options.cpu) return *options.cpu;
    if (const char* text = std::getenv("PI_HID_CPU")) return std::stoi(text);
    return -1;
}

}  // namespace

int reserve_input_cpu() {
#ifdef __linux__
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof mask, &mask) != 0) throw std::runtime_error("read app CPU affinity failed");
    std::set<int> available;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        if (CPU_ISSET(cpu, &mask)) available.insert(cpu);
    if (available.empty()) throw std::runtime_error("app CPU affinity is empty");
    int chosen = *available.rbegin();
    if (const char* text = std::getenv("PI_HID_CPU")) chosen = std::stoi(text);
    if (!available.count(chosen)) {
        // Python 의 sorted(set) 표기([0, 1, 2])와 같게 쓴다.
        std::string list = "[";
        for (auto it = available.begin(); it != available.end(); ++it) {
            if (it != available.begin()) list += ", ";
            list += std::to_string(*it);
        }
        list += "]";
        throw std::invalid_argument("PI_HID_CPU=" + std::to_string(chosen) + " is outside the app CPU mask " + list);
    }
    setenv("PI_HID_CPU", std::to_string(chosen).c_str(), 1);
    if (available.size() > 1) {
        CPU_CLR(chosen, &mask);
        if (sched_setaffinity(0, sizeof mask, &mask) != 0) throw std::runtime_error("set app CPU affinity failed");
    }
    return chosen;
#else
    return -1;
#endif
}

HidAdapter::HidAdapter(bus::Bus& bus, HidOptions options) : bus_(bus), options_(std::move(options)) {
    bus_.subscribe<msg::HidControl>([this](const msg::HidControl& message) {
        push(message.action == msg::HidControl::Action::Start ? Command::Start : Command::Stop);
    });
    bus_.subscribe<msg::SubmitSequence>([this](const msg::SubmitSequence& message) { on_submit(message); });
    bus_.subscribe<msg::CancelSequence>([this](const msg::CancelSequence&) { on_cancel(); });
    bus_.subscribe<msg::CursorCheckResult>([this](const msg::CursorCheckResult& message) { on_cursor_result(message); });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) {
        // 엔진 스레드를 막지 않게 취소 표시와 종료 명령만 넘긴다. 해제·등록 해제는 서비스 스레드가 한다.
        on_cancel();
        push(Command::Quit);
    });
    service_ = std::thread(&HidAdapter::service_main, this);
}

HidAdapter::~HidAdapter() { stop(); }

void HidAdapter::stop() {
    push(Command::Quit);
    if (service_.joinable()) service_.join();
}

// on_submit 은 시퀀스를 검증해 실행기에 넘기고, 넘기지 못하면 그 자리에서 결과를 냅니다(엔진 스레드).
// 순서는 옛 경로와 같다: 검증(실패면 failed) → 서비스 확인 → 실행 중이면 busy.
// 검증은 순수 계산이라 엔진 스레드에서 해도 짧고, 잘못된 시퀀스가 실행 스레드까지 가지 않게 한다.
void HidAdapter::on_submit(const msg::SubmitSequence& message) {
    const int total = message.steps.is_array() ? static_cast<int>(message.steps.size()) : 0;
    std::vector<common::CompiledStep> steps;
    try {
        steps = common::validate_sequence(message.steps);
    } catch (const std::exception& error) {
        bus_.publish(finished(message, msg::SequenceStatus::Failed, total, error.what()));
        return;
    }
    std::lock_guard lock(worker_mutex_);
    if (!worker_) {
        bus_.publish(finished(message, msg::SequenceStatus::Failed, total, "HID 서비스가 실행 중이어야 합니다."));
        return;
    }
    HidJob job;
    job.id = message.id;
    job.owner = message.owner;
    job.steps = std::move(steps);
    job.jitter = message.jitter;
    // seed 는 옛 경로처럼 현재 epoch ns 다. jitter 가 꺼지면 결과의 seed 는 0 이다.
    job.seed = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    job.verify_cursor = options_.verify_cursor;
    if (!worker_->submit(std::move(job)))
        bus_.publish(finished(message, msg::SequenceStatus::Busy, total, "another sequence is running"));
}

void HidAdapter::on_cancel() {
    std::lock_guard lock(worker_mutex_);
    if (worker_) worker_->cancel();
}

void HidAdapter::on_cursor_result(const msg::CursorCheckResult& message) {
    std::lock_guard lock(worker_mutex_);
    if (worker_) worker_->cursor_result(message.sequence_id, message.step, message.confirmed, message.detail);
}

void HidAdapter::push(Command command) {
    {
        std::lock_guard lock(command_mutex_);
        if (quit_requested_) return;
        if (command == Command::Quit) quit_requested_ = true;
        commands_.push_back(command);
    }
    command_wake_.notify_one();
}

// service_main 은 서비스 스레드 본체로, 명령을 처리하고 0.5초마다 HidStatus 를 냅니다.
// 명령 대기와 상태 폴링 주기를 한 번의 timed wait 로 겸한다(Python BluetoothService.worker 와 같다).
// Quit 이면 HID 를 멈추고 마지막 상태(running=false)를 낸 뒤 끝난다.
void HidAdapter::service_main() {
    for (;;) {
        std::optional<Command> command;
        {
            std::unique_lock lock(command_mutex_);
            command_wake_.wait_for(lock, kStatusPeriod, [&] { return !commands_.empty(); });
            if (!commands_.empty()) {
                command = commands_.front();
                commands_.pop_front();
            }
        }
        try {
            if (command == Command::Start) start_service();
            else if (command == Command::Stop || command == Command::Quit) stop_service();
            publish_status();
        } catch (const std::exception& error) {
            log(std::string("BLE 오류: ") + error.what());
        }
        if (command == Command::Quit) return;
    }
}

// start_service 는 전송과 실행기를 만듭니다(서비스 스레드). 이미 실행 중이면 그대로 둔다.
// 전송이 죽어 있으면(bluetoothd 재시작 등으로 running=false) 정리 뒤 다시 만든다(Python start 명령과 같다).
// 실패하면 last_error_ 와 "BLE 오류" 로그로 알리고 HID 는 꺼진 채로 둔다.
void HidAdapter::start_service() {
    bool running = false;
    if (transport_ && worker_) running = transport_->status().value("running", false);
    if (!running) {
        stop_service();
        try {
            std::unique_ptr<Transport> transport;
            if (options_.simulate) transport = std::make_unique<SimulatedTransport>();
            else transport = make_bluez_transport(options_.adapter, options_.device_name,
                                                  [this](std::string line) { log(std::move(line)); });
            HidWorker::CursorCheckFn on_cursor_check;
            if (options_.verify_cursor)
                on_cursor_check = [this](msg::CursorCheckRequest request) { bus_.publish(std::move(request)); };
            auto worker = std::make_unique<HidWorker>(
                *transport, resolve_cpu(options_),
                [this](msg::SequenceFinished result) { bus_.publish(std::move(result)); }, std::move(on_cursor_check));
            std::lock_guard lock(worker_mutex_);
            transport_ = std::move(transport);
            worker_ = std::move(worker);
            last_error_.clear();
        } catch (const std::exception& error) {
            last_error_ = error.what();
            log(std::string("BLE 오류: ") + error.what());
            return;
        }
    }
    log("BLE 광고 시작: 노트북에서 " + options_.device_name + "를 페어링하세요.");
}

// stop_service 는 실행기와 전송을 없앱니다(서비스 스레드).
// 실행기를 먼저 없애야 실행 중 시퀀스가 취소·해제 보고서를 보낸 뒤(취소 결과가 나간 뒤) 전송이 사라진다.
// 포인터는 락 안에서 빼고 소멸은 락 밖에서 해, 엔진 스레드의 handler 가 소멸(수 초)을 기다리지 않게 한다.
void HidAdapter::stop_service() {
    std::unique_ptr<HidWorker> worker;
    std::unique_ptr<Transport> transport;
    {
        std::lock_guard lock(worker_mutex_);
        worker = std::move(worker_);
        transport = std::move(transport_);
    }
    worker.reset();
    transport.reset();
}

// publish_status 는 전송 상태를 HidStatus 로 바꿔 냅니다(서비스 스레드).
// running·keyboard·absolute_mouse 는 판단 계층이 입력 가능 여부에 쓰므로 필드로 두고, 나머지 키는 detail 에 그대로 담는다.
// 전송이 없으면 running=false 인 빈 상태다(Python 의 빈 dict).
void HidAdapter::publish_status() {
    msg::HidStatus status;
    status.adapter = options_.adapter;
    status.error = last_error_;
    // transport_·worker_ 는 이 스레드만 바꾸므로 읽을 때 락이 필요 없다.
    if (transport_ && worker_) {
        auto values = transport_->status();
        status.running = values.value("running", false);
        status.keyboard = values.value("keyboard", false);
        status.absolute_mouse = values.value("absolute_mouse", false);
        status.io_cpu = worker_->cpu();
        for (const char* key : {"running", "keyboard", "absolute_mouse"}) values.erase(key);
        status.detail = std::move(values);
    }
    bus_.publish(std::move(status));
}

void HidAdapter::log(std::string text) { bus_.publish(msg::LogLine{std::move(text), kLogSource}); }

}  // namespace pi::adapters
