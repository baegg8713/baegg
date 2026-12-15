/*
 * [파일 개요] hid_worker.hpp
 * (앱으로서 설명) HidWorker 는 "입력 시퀀스를 실제로 연주하는 연주자" 다. 시퀀스는 JSON 단계 목록
 *   (예: goto(960,540) → click 1 → wait 300 → keyboard ESC) 이고, common::validate_sequence 가 미리 검증·변환한
 *   CompiledStep 목록을 받아 정해진 시간 간격으로 키보드/마우스 보고서를 Transport 에 보낸다.
 *   사냥 우클릭, 전투 공격·퇴각(Esc → 클릭 → Enter), 포만감 회복, 시퀀스 탭의 수동 실행이 모두 여기를 지난다.
 * (개발지식을 위한 설명) 핵심 설계 4가지
 *   1) 한 번에 하나: 실행 중 submit 은 큐에 쌓지 않고 거절(busy). 오래된 입력이 늦게 실행되어 바뀐 화면을 엉뚱하게 클릭하는 것을 막는다.
 *   2) 언제나 해제: 완료·취소·실패 어느 경로로 끝나도 눌린 키·버튼을 떼는 보고서를 보낸다(키가 눌린 채 남는 사고 방지).
 *   3) 취소 가능한 대기: sleep 대신 condition_variable 로 자서 cancel() 이 1시간짜리 wait 도 즉시 깨운다.
 *   4) 커서 확인: 절대좌표 이동(goto) 뒤 클릭 전에 화면 adapter 에게 "커서가 정말 거기 있나" 를 물어 본다(CursorCheckRequest).
 * (언어/문법 설명) 버스를 모르는 순수 클래스다. 결과는 std::function 콜백으로 내보내고, adapter 가 그 콜백 안에서 bus.publish 를 한다.
 *   그래서 tests/adapters/hid/test_hid_worker.cpp 가 버스 없이 실행기만 단위 테스트할 수 있다.
 */
// HID 시퀀스 실행기입니다(HID adapter 안쪽).
// 검증을 마친 시퀀스(common::CompiledStep)를 지정 CPU 에 고정된 전용 스레드에서 순서대로 보고서로 바꿔 Transport 로 보냅니다.
// 원본: legacy/native/hid_worker.hpp/.cpp(HidWorker). 옛 stdout JSON 대신 msg::SequenceFinished·msg::CursorCheckRequest 를 콜백으로 낸다.
#pragma once  // (언어/문법 설명) 헤더 중복 포함 방지.

#include <chrono>  // (언어/문법 설명) chrono: 시간 간격(duration)과 시각(time_point), 시계(steady_clock 등) 라이브러리.
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>  // (언어/문법 설명) future/promise: 한 스레드가 값(또는 예외)을 넣고 다른 스레드가 기다려 받는 일회용 채널.
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "adapters/hid/transport.hpp"
#include "common/sequence.hpp"  // (앱으로서 설명) CompiledStep·KeyCombo·absolute_axis 등 시퀀스 공용 정의(판단 계층과 HID 가 같은 검증 함수를 쓴다).
#include "messages/frame.hpp"
#include "messages/hid.hpp"

namespace pi::adapters {

// native_cpu 는 호출한 스레드가 지금 실행 중인 논리 CPU 번호를 돌려줍니다.
// CPU 고정이 실제로 적용됐는지 결과(io_cpu, reports[].cpu)로 확인하려는 것입니다. 지원하지 않는 OS 에서는 -1.
// (개발지식을 위한 설명) Linux 의 sched_getcpu() 를 감싼 것. 스레드는 OS 가 언제든 다른 코어로 옮길 수 있어 '지금' 의 번호다.
int native_cpu();

// HidJob 은 실행기에 넘기는 시퀀스 하나와 실행 옵션입니다.
// 제출(엔진 스레드)과 실행(HID 스레드) 사이에 한 덩어리로 넘기고, 결과에 id·owner 를 그대로 되돌려 짝짓게 한다.
// seed 는 jitter 일 때만 쓰며 결과에 남아 같은 지터를 재현할 수 있게 한다.
/*
 * (앱으로서 설명) HidAdapter::on_submit 이 SubmitSequence 메시지를 실행기용 작업 하나로 바꾼 것.
 *   id·owner(Manual/Hunting/Battle 등 누가 낸 입력인가)는 결과 SequenceFinished 에 그대로 돌아가 판단 계층이 주인에게 짝지어 준다.
 * (개발지식을 위한 설명) seed 를 결과에 남기는 이유: 지터(무작위 대기 증가)가 있는 실행도 같은 seed 로 재현해 디버깅할 수 있게.
 * (언어/문법 설명) 값 객체(struct)라 스레드 사이에 std::move 로 통째로 넘긴다. 공유가 아니라 소유권 이전이므로 락이 필요 없다.
 */
struct HidJob {
    std::int64_t id = 0;
    msg::InputOwner owner = msg::InputOwner::Manual;
    std::vector<common::CompiledStep> steps;  // (언어/문법 설명) vector: 크기가 바뀌는 연속 배열.
    bool jitter = true;
    std::uint64_t seed = 0;
    bool verify_cursor = false;
    bool confirm_final_goto = false;
};

// HidWorker 는 시퀀스 하나를 전용 스레드에서 순서대로 실행하는 실행기입니다.
// 입력 타이밍이 엔진·화면 판독 스레드에 흔들리지 않게 지정 CPU 에 고정된 스레드에서 대기·누름·해제를 하려고 존재합니다.
// 동시에 하나만 실행하고, 실행 중 들어온 submit 은 false(busy)를 돌려준다. 결과는 on_finished 로 제출마다 한 번 나간다.
// 어떤 경로로 끝나도(완료·취소·커서 미확인·전송 실패) 눌린 키·버튼을 해제한 뒤 결과를 낸다.
/*
 * (앱으로서 설명) HidAdapter 서비스 스레드가 HID 시작 때 만들고(start_service), 중지 때 지운다(stop_service).
 *   객체가 살아 있는 동안 전용 실행 스레드가 하나 있고, 그 스레드는 reserve_input_cpu 가 비워 둔 CPU 에 고정되어 있다.
 * (개발지식을 위한 설명) 스레드 간 통신 구조
 *   - 다른 스레드 → 실행 스레드: submit/cancel/cursor_result 가 mutex_ 아래에서 상태를 바꾸고 wake_ 로 깨운다.
 *   - 실행 스레드 → 밖: on_finished_/on_cursor_check_ 콜백(실행 스레드에서 직접 불린다).
 *   - 생성자 ↔ 실행 스레드: std::promise<int> 로 "CPU 고정 성공(번호) 또는 실패(예외)" 를 한 번 전달받는다.
 *   상태(pending_/active_/cancelled_ 등)는 모두 하나의 mutex_ 로 지키고 하나의 condition_variable 로 알린다. 단순함이 우선이다.
 * (언어/문법 설명) 스레드를 소유하므로 복사 금지. 소멸자가 cancel + join 하므로 객체를 지우면 실행 중 시퀀스도 안전하게 끝난다.
 */
class HidWorker {
public:
    // FinishedFn·CursorCheckFn 은 결과와 커서 확인 요청을 밖으로 내는 콜백입니다(실행 스레드에서 불린다).
    // 실행기가 버스를 모르게 해 버스 없이도 단위 테스트하게 하고, adapter 가 bus.publish 로 잇는다.
    // (언어/문법 설명) 클래스 안의 using 은 멤버 타입 별칭. 밖에서는 HidWorker::FinishedFn 으로 쓴다.
    using FinishedFn = std::function<void(msg::SequenceFinished)>;
    using CursorCheckFn = std::function<void(msg::CursorCheckRequest)>;

    // HidWorker 는 실행 스레드를 띄우고 그 스레드가 CPU 고정을 마칠 때까지 기다립니다.
    // 고정 실패를 생성자 예외로 돌려, 조용히 고정 없이 돌지 않고 HID 시작 자체가 실패하게 한다.
    // cpu<0 이면 지금 허용된 CPU 중 번호가 가장 큰 것을 고른다. 두 콜백은 실행 스레드에서 불린다.
    // (언어/문법 설명) Transport& 참조로 받는다. 실행기는 전송을 빌려 쓰고, 전송의 수명은 HidAdapter 가 관리한다(실행기를 먼저 지운다).
    HidWorker(Transport& transport, int cpu, FinishedFn on_finished, CursorCheckFn on_cursor_check);
    // ~HidWorker 는 실행 중인 시퀀스를 취소하고 실행 스레드가 끝날 때까지 기다립니다.
    // 종료 때 눌린 키·버튼이 남지 않게 해제 단계를 거치게 하려는 것이고, 취소된 결과도 on_finished 로 나간다.
    ~HidWorker();
    HidWorker(const HidWorker&) = delete;
    HidWorker& operator=(const HidWorker&) = delete;

    // submit 은 시퀀스를 실행 스레드에 넘기고 true, 이미 실행 중이면 아무것도 하지 않고 false 를 돌려줍니다.
    // 큐에 쌓지 않는 이유는 오래된 입력이 늦게 실행되어 현재 화면과 어긋나는 것을 막기 위해서다. 이전 cancel 표시를 지운다.
    // (언어/문법 설명) HidJob 을 값으로 받아 내부에서 move 한다(sink 인자 관용구). 호출자가 std::move 하면 복사가 0번이다.
    bool submit(HidJob job);
    // cursor_result 는 기다리는 커서 확인 요청에 답을 기록합니다.
    // (id, step) 이 지금 기다리는 확인과 다르면 버려, 시간 초과로 지나간 이전 답이 다음 확인을 통과시키지 않게 한다.
    void cursor_result(std::int64_t id, int step, bool confirmed, std::string detail);
    // cancel 은 실행 중인 시퀀스에 취소를 표시하고 대기 중인 실행 스레드를 깨웁니다.
    // 다음 대기 지점에서 멈추게 해 해제를 execute 한 곳에서만 하려는 것이다. 실행 중인 것이 없으면 다음 submit 이 지운다.
    // id 가 있으면 지금 작업의 id 와 같을 때만 취소한다. 늦게 온 취소가 다음 주인의 작업을 끊지 않게 하려는 것이다.
    void cancel(std::optional<std::int64_t> id = std::nullopt);
    // cpu 는 실행 스레드가 고정된 논리 CPU 번호입니다(생성 뒤 바뀌지 않는다).
    // 연결 탭과 판단 계층이 입력 CPU 를 HidStatus.io_cpu 로 보게 하려고 공개한다.
    // (언어/문법 설명) 클래스 안에서 정의한 멤버 함수는 암묵적으로 inline. const 멤버 함수는 객체 상태를 바꾸지 않는다고 약속한다.
    int cpu() const { return cpu_; }

private:
    // Pending 은 넘겨받기를 기다리는 작업과 제출 시각(queue_ms 측정용)입니다.
    // submit 과 run 사이에 pending_ 으로 넘기려고 한데 묶는다.
    // (언어/문법 설명) 중첩 struct: 바깥 클래스 안에서만 의미 있는 타입을 private 영역에 숨긴다.
    struct Pending {
        HidJob job;
        std::chrono::steady_clock::time_point queued;  // (언어/문법 설명) steady_clock::time_point: 단조 시계의 한 시각(시스템 시각 변경에 영향받지 않음).
    };
    // CursorCheck 는 답을 기다리는 커서 위치 확인 하나입니다.
    // 늦게 도착한 이전 확인 응답이 현재 확인을 통과시키지 않도록 (id, step) 으로 짝을 맞추려고 존재한다.
    // confirmed 가 비어 있으면 아직 답이 없다는 뜻이다.
    struct CursorCheck {
        std::int64_t id;
        int step;
        std::optional<bool> confirmed;  // (언어/문법 설명) optional<bool>: 세 상태(답 없음 / true / false)를 표현한다.
        std::string detail;
    };

    // run·execute·wait 는 실행 스레드에서만 불립니다(설명은 .cpp).
    // 고정 CPU 위에서 대기·전송을 모두 하게 하려고 공개하지 않는다.
    void run(int cpu, std::promise<int> ready);  // (언어/문법 설명) promise 를 값으로 받아 스레드로 이동시킨다(복사 불가, 이동만 가능한 타입).
    void execute(const Pending& pending);
    void wait(double milliseconds);  // (언어/문법 설명) double 밀리초: 지터가 곱해진 소수 대기 시간을 그대로 표현하려고.

    Transport& transport_;  // (언어/문법 설명) 참조 멤버: 생성자 초기화 목록에서만 묶을 수 있고 나중에 다른 객체로 바꿀 수 없다.
    FinishedFn on_finished_;
    CursorCheckFn on_cursor_check_;
    // 실제로 고정된 CPU 번호다. 생성자가 실행 스레드의 준비 결과로 한 번 채운 뒤 바뀌지 않는다.
    int cpu_ = -1;
    // 아래 pending_·cursor_check_·active_·cancelled_·stopping_ 을 지키는 락이다. wake_ 는 그 변화(새 작업, 취소,
    // 커서 확인 응답, 종료)를 실행 스레드에 알린다. wait() 도 이 조건 변수로 자므로 취소가 대기를 즉시 깬다.
    // (개발지식을 위한 설명) condition_variable 은 반드시 mutex 와 짝으로 쓴다. 조건 확인과 잠들기가 원자적으로 이어져야 깨움 신호를 놓치지 않는다(lost wakeup 방지).
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Pending> pending_;
    std::optional<CursorCheck> cursor_check_;
    // 실행 중이거나 넘겨받기를 기다리는 작업이 있으면 true 다. execute 끝에서 결과를 내기 직전에 false 가 된다.
    bool active_ = false;
    std::int64_t active_id_ = 0;   // active_ 일 때 그 작업의 제출 id(대상 지정 취소용)
    bool cancelled_ = false;
    bool stopping_ = false;
    std::thread thread_;  // (앱으로서 설명) 실행 스레드(고정 CPU). 생성자에서 시작, 소멸자에서 join.
};

}  // namespace pi::adapters
