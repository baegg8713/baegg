// pi_hid 의 공용 선언입니다(HID 계층).
// Transport(보고서를 실제로 내보내는 추상 경계), 시퀀스 단계(Step)·명령(Command), 시퀀스 실행기(HidWorker)를 선언한다.
// main.cpp 가 Transport 를 고르고 HidWorker 를 만들며, hid_worker.cpp 가 파싱·실행을, bluez.cpp 가 BLE 전송을 구현한다.
// 보고서 바이트 배치는 bluez.cpp 의 Report Map 과 맞아야 한다(키보드 Report ID 1, 절대좌표 마우스 Report ID 3).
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

// Json 은 IPC 메시지와 결과 기록에 쓰는 nlohmann::json 별칭입니다.
// Python 과 주고받는 형식이 한 줄 JSON 이라 파싱·생성을 같은 타입으로 통일하려는 것입니다.
using Json = nlohmann::json;
// Clock 은 대기·측정에 쓰는 단조 시계입니다.
// 시스템 시각 변경(NTP 보정)에 대기 시간이 흔들리지 않게 하려고 steady_clock 을 씁니다.
// completed_monotonic(초)도 이 시계 기준이며, Python 의 time.monotonic 과 같은 CLOCK_MONOTONIC 으로 보인다.
using Clock = std::chrono::steady_clock;
// Emit 은 HidWorker 가 결과·cursor_check 이벤트를 밖으로 내보내는 콜백입니다.
// 실행기가 stdout·IPC 형식을 모르게 하려고 함수로 주입받습니다(main.cpp 의 Replies::push 로 이어진다).
using Emit = std::function<void(Json)>;
// Keyboard 는 HID 부트 키보드 형식의 8바이트 보고서입니다.
// [0]=modifier 비트(LCtrl..RGUI), [1]=예약 0, [2..7]=눌린 키 사용 코드 최대 6개. Report Map 의 Report ID 1 과 같은 배치다.
using Keyboard = std::array<uint8_t, 8>;
// Mouse 는 절대좌표 마우스 5바이트 보고서입니다.
// [0]=버튼 비트(1=왼쪽, 2=오른쪽, 4=가운데), [1..2]=X, [3..4]=Y(각 little-endian uint16, 0..32767). Report ID 3 과 같다.
using Mouse = std::array<uint8_t, 5>;

// Transport 는 완성된 보고서를 노트북으로 보내는 경계입니다.
// 실행기(HidWorker)를 BLE 구현과 떼어 놓아 --simulate 모의 전송으로 같은 실행 흐름을 시험하려고 존재합니다.
// keyboard·mouse 는 HID 실행 스레드에서, status 는 main 스레드에서 불린다. 반환 false 는 "전송이 받지 않음"이다.
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool keyboard(const Keyboard& report) = 0;
    virtual bool mouse(const Mouse& report) = 0;
    virtual Json status() = 0;
};

// bluez_transport 는 BlueZ GATT HID(HOGP) 주변기기 전송을 만듭니다.
// 생성이 끝나면 광고·GATT 등록까지 마친 상태이고, 실패하면 예외를 던집니다(Linux + PI_BLUEZ 빌드에만 있음).
std::unique_ptr<Transport> bluez_transport(const std::string& adapter, const std::string& name);

// Combo 는 한 번에 누르는 modifier 비트와 키 사용 코드 묶음입니다.
// 단축키(Ctrl+C 등)와 한 글자의 한 타건을 같은 형태로 다루려고 존재합니다. keys 는 최대 6개, 1..101 이다.
struct Combo {
    uint8_t modifiers{};
    std::vector<uint8_t> keys;
};

// Command 는 시퀀스 단계의 종류입니다.
// 이름 문자열(goto·wait·click·keyboard·keyboard_string·keydown·keyup·mousedown·mouseup·release)을 파싱 때 한 번만
// 해석하고 실행 중에는 switch 로 분기하려고 enum 으로 둡니다. 대응표는 hid_worker.cpp 의 commands 다.
enum class Command { Go, Wait, Click, Key, Text, Down, Up, MouseDown, MouseUp, Release };

// Step 은 검증을 마친 시퀀스 단계 하나입니다.
// 실행 중 다시 검증하지 않도록 파싱 단계에서 값 범위를 확인한 결과를 담습니다.
// first/second 의 의미는 명령마다 다르다: Go=(x, y) 데스크톱 픽셀, Wait=밀리초, Click·MouseDown·MouseUp=버튼 비트,
// Text=글자 사이 기본 간격(ms). combo 는 Key·Down·Up, text 는 Text 의 글자별 타건 목록이다. name 은 결과 기록용 원래 이름.
struct Step {
    Command command;
    std::string name;
    int first{};
    int second{};
    Combo combo;
    std::vector<std::vector<Combo>> text;
};

// parse_steps 는 IPC 의 steps 배열을 검증해 Step 목록으로 바꿉니다.
// 실행 도중 잘못된 값으로 실패해 키가 눌린 채 멈추는 일을 막으려고, 실행 전에 전체를 검사합니다. 실패하면 invalid_argument.
std::vector<Step> parse_steps(const Json& source, int width, int height);
// native_cpu 는 호출한 스레드가 지금 실행 중인 논리 CPU 번호를 돌려줍니다.
// CPU 고정이 실제로 적용됐는지 결과(io_cpu, reports[].cpu)로 확인하려는 것입니다. 지원하지 않는 OS 에서는 -1.
int native_cpu();

// HidWorker 는 시퀀스 하나를 전용 스레드에서 순서대로 실행하는 실행기입니다.
// 입력 타이밍이 Python GIL·화면 처리에 흔들리지 않게 지정 CPU 에 고정된 스레드에서 대기·누름·해제를 하려고 존재합니다.
// 동시에 하나만 실행하고, 실행 중 들어온 submit 은 즉시 busy 결과로 답한다. 결과는 Emit 으로 한 번 나간다.
class HidWorker {
public:
    HidWorker(Transport& transport, Emit emit, int cpu, int width, int height);
    ~HidWorker();

    void submit(std::int64_t id, std::vector<Step> steps, bool jitter, uint64_t seed, bool verify_cursor);
    void cursor_result(std::int64_t id, size_t step, bool confirmed, std::string detail);
    void cancel();
    Json status();

private:
    // Job 은 제출된 시퀀스 하나와 실행 옵션입니다.
    // submit(main 스레드)과 run(실행 스레드) 사이에 pending_ 으로 넘기려고 한데 묶습니다. queued 는 queue_ms 측정용이다.
    struct Job {
        std::int64_t id;
        std::vector<Step> steps;
        bool jitter;
        uint64_t seed;
        bool verify_cursor;
        Clock::time_point queued;
    };
    // CursorCheck 는 응답을 기다리는 커서 위치 확인 요청 하나입니다.
    // 늦게 도착한 이전 확인 응답이 현재 확인을 통과시키지 않도록 (id, step) 으로 짝을 맞추려고 존재합니다.
    // confirmed 가 비어 있으면 아직 답이 없다는 뜻이다.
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
    // 실제로 고정된 CPU 번호다. 생성자가 실행 스레드의 준비 결과로 한 번 채운 뒤 바뀌지 않는다.
    int cpu_ = -1;
    // 아래 pending_·cursor_check_·active_·cancelled_·stopping_ 을 지키는 락이다. wake_ 는 그 변화(새 작업, 취소,
    // 커서 확인 응답, 종료)를 실행 스레드에 알린다. wait() 도 이 조건 변수로 자므로 취소가 대기를 즉시 깬다.
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Job> pending_;
    std::optional<CursorCheck> cursor_check_;
    // 실행 중이거나 넘겨받기를 기다리는 작업이 있으면 true 다. execute 끝에서 결과를 내기 직전에 false 가 된다.
    bool active_ = false;
    bool cancelled_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace pi
