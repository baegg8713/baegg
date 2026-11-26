// HID 시퀀스 실행기입니다(HID adapter 안쪽).
// 검증을 마친 시퀀스(common::CompiledStep)를 지정 CPU 에 고정된 전용 스레드에서 순서대로 보고서로 바꿔 Transport 로 보냅니다.
// 원본: legacy/native/hid_worker.hpp/.cpp(HidWorker). 옛 stdout JSON 대신 msg::SequenceFinished·msg::CursorCheckRequest 를 콜백으로 낸다.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "adapters/hid/transport.hpp"
#include "common/sequence.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"

namespace pi::adapters {

// native_cpu 는 호출한 스레드가 지금 실행 중인 논리 CPU 번호를 돌려줍니다.
// CPU 고정이 실제로 적용됐는지 결과(io_cpu, reports[].cpu)로 확인하려는 것입니다. 지원하지 않는 OS 에서는 -1.
int native_cpu();

// HidJob 은 실행기에 넘기는 시퀀스 하나와 실행 옵션입니다.
// 제출(엔진 스레드)과 실행(HID 스레드) 사이에 한 덩어리로 넘기고, 결과에 id·owner 를 그대로 되돌려 짝짓게 한다.
// seed 는 jitter 일 때만 쓰며 결과에 남아 같은 지터를 재현할 수 있게 한다.
struct HidJob {
    std::int64_t id = 0;
    msg::InputOwner owner = msg::InputOwner::Manual;
    std::vector<common::CompiledStep> steps;
    bool jitter = true;
    std::uint64_t seed = 0;
    bool verify_cursor = false;
};

// HidWorker 는 시퀀스 하나를 전용 스레드에서 순서대로 실행하는 실행기입니다.
// 입력 타이밍이 엔진·화면 판독 스레드에 흔들리지 않게 지정 CPU 에 고정된 스레드에서 대기·누름·해제를 하려고 존재합니다.
// 동시에 하나만 실행하고, 실행 중 들어온 submit 은 false(busy)를 돌려준다. 결과는 on_finished 로 제출마다 한 번 나간다.
// 어떤 경로로 끝나도(완료·취소·커서 미확인·전송 실패) 눌린 키·버튼을 해제한 뒤 결과를 낸다.
class HidWorker {
public:
    // FinishedFn·CursorCheckFn 은 결과와 커서 확인 요청을 밖으로 내는 콜백입니다(실행 스레드에서 불린다).
    // 실행기가 버스를 모르게 해 버스 없이도 단위 테스트하게 하고, adapter 가 bus.publish 로 잇는다.
    using FinishedFn = std::function<void(msg::SequenceFinished)>;
    using CursorCheckFn = std::function<void(msg::CursorCheckRequest)>;

    // HidWorker 는 실행 스레드를 띄우고 그 스레드가 CPU 고정을 마칠 때까지 기다립니다.
    // 고정 실패를 생성자 예외로 돌려, 조용히 고정 없이 돌지 않고 HID 시작 자체가 실패하게 한다.
    // cpu<0 이면 지금 허용된 CPU 중 번호가 가장 큰 것을 고른다. 두 콜백은 실행 스레드에서 불린다.
    HidWorker(Transport& transport, int cpu, FinishedFn on_finished, CursorCheckFn on_cursor_check);
    // ~HidWorker 는 실행 중인 시퀀스를 취소하고 실행 스레드가 끝날 때까지 기다립니다.
    // 종료 때 눌린 키·버튼이 남지 않게 해제 단계를 거치게 하려는 것이고, 취소된 결과도 on_finished 로 나간다.
    ~HidWorker();
    HidWorker(const HidWorker&) = delete;
    HidWorker& operator=(const HidWorker&) = delete;

    // submit 은 시퀀스를 실행 스레드에 넘기고 true, 이미 실행 중이면 아무것도 하지 않고 false 를 돌려줍니다.
    // 큐에 쌓지 않는 이유는 오래된 입력이 늦게 실행되어 현재 화면과 어긋나는 것을 막기 위해서다. 이전 cancel 표시를 지운다.
    bool submit(HidJob job);
    // cursor_result 는 기다리는 커서 확인 요청에 답을 기록합니다.
    // (id, step) 이 지금 기다리는 확인과 다르면 버려, 시간 초과로 지나간 이전 답이 다음 확인을 통과시키지 않게 한다.
    void cursor_result(std::int64_t id, int step, bool confirmed, std::string detail);
    // cancel 은 실행 중인 시퀀스에 취소를 표시하고 대기 중인 실행 스레드를 깨웁니다.
    // 다음 대기 지점에서 멈추게 해 해제를 execute 한 곳에서만 하려는 것이다. 실행 중인 것이 없으면 다음 submit 이 지운다.
    void cancel();
    // cpu 는 실행 스레드가 고정된 논리 CPU 번호입니다(생성 뒤 바뀌지 않는다).
    // 연결 탭과 판단 계층이 입력 CPU 를 HidStatus.io_cpu 로 보게 하려고 공개한다.
    int cpu() const { return cpu_; }

private:
    // Pending 은 넘겨받기를 기다리는 작업과 제출 시각(queue_ms 측정용)입니다.
    // submit 과 run 사이에 pending_ 으로 넘기려고 한데 묶는다.
    struct Pending {
        HidJob job;
        std::chrono::steady_clock::time_point queued;
    };
    // CursorCheck 는 답을 기다리는 커서 위치 확인 하나입니다.
    // 늦게 도착한 이전 확인 응답이 현재 확인을 통과시키지 않도록 (id, step) 으로 짝을 맞추려고 존재한다.
    // confirmed 가 비어 있으면 아직 답이 없다는 뜻이다.
    struct CursorCheck {
        std::int64_t id;
        int step;
        std::optional<bool> confirmed;
        std::string detail;
    };

    // run·execute·wait 는 실행 스레드에서만 불립니다(설명은 .cpp).
    // 고정 CPU 위에서 대기·전송을 모두 하게 하려고 공개하지 않는다.
    void run(int cpu, std::promise<int> ready);
    void execute(const Pending& pending);
    void wait(double milliseconds);

    Transport& transport_;
    FinishedFn on_finished_;
    CursorCheckFn on_cursor_check_;
    // 실제로 고정된 CPU 번호다. 생성자가 실행 스레드의 준비 결과로 한 번 채운 뒤 바뀌지 않는다.
    int cpu_ = -1;
    // 아래 pending_·cursor_check_·active_·cancelled_·stopping_ 을 지키는 락이다. wake_ 는 그 변화(새 작업, 취소,
    // 커서 확인 응답, 종료)를 실행 스레드에 알린다. wait() 도 이 조건 변수로 자므로 취소가 대기를 즉시 깬다.
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Pending> pending_;
    std::optional<CursorCheck> cursor_check_;
    // 실행 중이거나 넘겨받기를 기다리는 작업이 있으면 true 다. execute 끝에서 결과를 내기 직전에 false 가 된다.
    bool active_ = false;
    bool cancelled_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace pi::adapters
