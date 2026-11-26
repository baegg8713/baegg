// pi_hid 실행 파일의 진입점입니다(HID 계층, Python 과의 IPC 경계).
// pi_app/native_hid.py 의 NativeHidController 가 이 프로세스를 띄우고, 표준입력으로 한 줄에 JSON 하나씩
// 요청(submit·cancel·cursor_result·status·shutdown)을 보내며 표준출력으로 한 줄 JSON 응답
// (ready·status·result·cursor_check·error)을 받는다. 표준에러는 진단 로그(BLE PIN 등)로 Python 이 그대로 기록한다.
// 이 파일은 명령줄을 읽고 Transport(BlueZ 실제 전송 또는 --simulate 모의 전송)를 고른 뒤,
// HidWorker(hid_worker.cpp)에 시퀀스를 넘기고 결과를 Replies 로 직렬화해 내보내기만 한다.
// 스레드: main 스레드 = stdin 읽기, Replies 스레드 = stdout 쓰기, HidWorker 스레드 = 입력 실행(지정 CPU 고정),
// BlueZ 스레드 = GLib 메인 루프(bluez.cpp).
#include "hid_worker.hpp"

#include <atomic>
#include <csignal>
#include <deque>
#include <iostream>
#include <stdexcept>

namespace {

// Replies 는 stdout 으로 나가는 JSON 응답을 전용 스레드 하나가 순서대로 쓰게 하는 큐입니다.
// HidWorker 스레드·main 스레드가 동시에 응답을 내므로 한 줄이 섞이지 않게 하고, 파이프가 막혀도
// 입력 실행 스레드가 stdout 쓰기에서 멈추지 않게 하려고 존재합니다.
// 소멸 시 남은 응답을 모두 쓴 뒤 스레드를 끝낸다(종료 직전 result·error 가 버려지지 않는다).
class Replies {
public:
    // Replies 는 생성과 동시에 쓰기 스레드를 띄웁니다.
    // 첫 응답(ready) 전에 스레드가 준비되어 있어야 push 가 바로 소비되기 때문입니다.
    Replies() : writer_([this] { write(); }) {}

    // ~Replies 는 닫힘 표시를 하고 쓰기 스레드가 큐를 비울 때까지 기다립니다.
    // join 없이 끝나면 std::thread 소멸자가 terminate 를 부르고 마지막 응답이 사라지기 때문입니다.
    ~Replies() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        wake_.notify_one();
        writer_.join();
    }

    // push 는 응답 하나를 큐 뒤에 넣고 쓰기 스레드를 깨웁니다.
    // 호출한 스레드(특히 HID 실행 스레드)가 실제 I/O 를 하지 않고 바로 돌아가게 하려는 것입니다.
    void push(pi::Json value) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(value));
        }
        wake_.notify_one();
    }

private:
    // write 는 쓰기 스레드 본체로, 큐에서 하나씩 꺼내 한 줄 JSON 으로 stdout 에 씁니다.
    // 락을 풀고 쓰는 이유는 느린 파이프 쓰기 동안 push 가 막히지 않게 하려는 것입니다.
    // 닫힌 뒤에도 큐가 빌 때까지 계속 쓰고, 비었을 때만 끝난다.
    void write() {
        for (;;) {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closed_ || !queue_.empty(); });
            if (queue_.empty()) return;
            auto value = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            // indent=-1 은 한 줄 출력, error_handler_t::replace 는 잘못된 UTF-8(예: 예외 메시지)을
            // 대체 문자로 바꿔 dump 가 예외를 던지지 않게 한다. Python 쪽은 줄 단위로 json.loads 한다.
            std::cout << value.dump(-1, ' ', false, pi::Json::error_handler_t::replace) << '\n' << std::flush;
        }
    }

    // 큐·닫힘 표시를 지키는 락과, 새 응답·닫힘을 알리는 조건 변수다.
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<pi::Json> queue_;
    bool closed_ = false;
    // 마지막에 선언해 다른 멤버가 모두 만들어진 뒤 스레드가 시작되게 한다(멤버 초기화 순서).
    std::thread writer_;
};

// SimulatedTransport 는 BLE 없이 모든 보고서를 받아들였다고 답하는 모의 전송입니다.
// 하드웨어 없는 테스트(tests/, PI_HID_TEST_BINARY)와 BlueZ 가 없는 OS 에서 HidWorker 의 순서·취소·해제를
// 검증하려고 존재합니다. status 의 reports_sent 로 보낸 보고서 수를 확인할 수 있다.
class SimulatedTransport : public pi::Transport {
public:
    // keyboard 와 mouse 는 보고서 내용을 버리고 개수만 셉니다.
    // 실제 전송 대신 항상 true(수락)를 돌려 실행 흐름만 시험하게 하려는 것입니다.
    bool keyboard(const pi::Keyboard&) override { ++count_; return true; }
    bool mouse(const pi::Mouse&) override { ++count_; return true; }
    // status 는 실제 BlueZ 전송과 같은 키를 가진 상태를 돌려줍니다.
    // Python 쪽 상태 표시가 모의 모드에서도 같은 형태를 읽게 하고, simulated 키로 구분하게 하려는 것입니다.
    pi::Json status() override {
        return {{"running", true}, {"keyboard", true}, {"absolute_mouse", true},
                {"protocol_mode", "report"}, {"simulated", true}, {"reports_sent", count_.load()}};
    }

private:
    // HID 실행 스레드가 늘리고 main 스레드가 status 에서 읽으므로 atomic 이다.
    std::atomic<size_t> count_{0};
};

} // namespace

// main 은 명령줄을 해석해 전송과 HidWorker 를 만들고, stdin 의 IPC 요청을 처리하는 루프를 돕니다.
// 프로세스 하나가 시퀀스 실행 하나만 맡게 해 Python 이 보고서마다 개입하지 않게 하려는 것입니다(DEVELOPMENT.md).
// 옵션: --simulate(모의 전송), --cpu N(HID 스레드를 고정할 논리 CPU), --adapter hciN(기본 hci0).
// 반환: stdin 이 닫히거나 shutdown 을 받으면 0, 기동 실패(잘못된 옵션·BlueZ 실패·CPU 고정 실패)면 error 응답 후 1.
int main(int argc, char** argv) {
#ifdef SIGPIPE
    // Python 이 먼저 죽어 stdout 파이프가 끊겨도 SIGPIPE 로 즉사하지 않게 한다.
    // 즉사하면 HidWorker·BlueZ 정리(눌린 키 해제, 광고·GATT 등록 해제)를 건너뛰게 된다.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // try 밖에 두어 기동 실패의 error 응답까지 쓴 뒤에 소멸(드레인)되게 한다.
    Replies replies;
    try {
        // 노트북 화면 해상도(데스크톱 픽셀)로, goto 좌표 검증과 절대좌표 변환의 기준이다.
        // PI_APP_README.md 의 HID 계약(단일 모니터 1920×1080, 배율 100%)과 native_hid.py 의 validate_sequence 와 같아야 한다.
        constexpr int width = 1920, height = 1080;
        // -1 은 "지정 없음"으로, pin_thread 가 허용된 CPU 중 번호가 가장 큰 것을 고른다.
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
            // "Pi5-ABS-HID" 는 광고 LocalName 과 어댑터 Alias 로 쓰이는 장치 이름이다.
            // 노트북이 이미 이 이름으로 페어링해 두었으므로 바꾸지 않는다(PI_APP_README.md).
            transport = pi::bluez_transport(adapter, "Pi5-ABS-HID");
#else
            // CMake 가 Linux 에서만 bluez.cpp 를 넣고 PI_BLUEZ 를 정의한다. 다른 OS 는 --simulate 만 쓸 수 있다.
            throw std::runtime_error("BlueZ backend is available on Linux");
#endif
        }
        // emit 콜백은 HID 실행 스레드에서 불리므로 Replies 큐로만 넘긴다.
        // worker 가 replies 보다 먼저 소멸하므로(선언 순서) 참조 캡처가 안전하다.
        pi::HidWorker worker(*transport, [&](pi::Json event) { replies.push(std::move(event)); }, cpu, width, height);
        // ready 는 BLE 등록과 CPU 고정이 모두 끝났다는 신호다. Python 의 start() 가 이것을 기다린다.
        replies.push({{"type", "ready"}, {"status", worker.status()}});
        for (std::string line; std::getline(std::cin, line);) {
            // 오류 응답을 result 로 낼지 error 로 낼지 가르는 값이다. submit 의 id 를 읽은 뒤 실패하면
            // Python 의 대기 중인 Future 를 풀어야 하므로 result(failed)로, 그 전이면 error 로 낸다.
            int64_t id = 0;
            size_t count = 0;
            try {
                const auto request = pi::Json::parse(line);
                const auto kind = request.at("type").get<std::string>();
                // shutdown 은 루프만 빠져나간다. 실행 중 시퀀스의 취소·해제는 HidWorker 소멸자가 한다.
                if (kind == "shutdown") break;
                if (kind == "cancel") worker.cancel();
                else if (kind == "cursor_result")
                    // HidWorker 가 보낸 cursor_check 에 대한 Python(화면 판독)의 답이다. id·step 이 다르면 무시된다.
                    worker.cursor_result(request.at("id").get<int64_t>(), request.at("step").get<size_t>(),
                                         request.at("confirmed").get<bool>(), request.value("detail", ""));
                else if (kind == "status") replies.push({{"type", "status"}, {"status", worker.status()}});
                else if (kind == "submit") {
                    id = request.at("id").get<int64_t>();
                    count = request.at("steps").size();
                    // parse_steps 가 범위·순서를 검증하며 실패하면 예외 → 아래 catch 가 result(failed)로 답한다.
                    worker.submit(id, pi::parse_steps(request.at("steps"), width, height),
                                  request.at("jitter").get<bool>(), request.at("seed").get<uint64_t>(),
                                  request.value("verify_cursor", false));
                } else throw std::invalid_argument("unknown IPC message");
            } catch (const std::exception& error) {
                // 요청 한 줄의 오류는 프로세스를 끝내지 않는다. 다음 요청을 계속 받는다.
                replies.push({{"type", id ? "result" : "error"}, {"id", id}, {"status", "failed"},
                              {"steps_total", count}, {"error", error.what()}});
            }
        }
    } catch (const std::exception& error) {
        // 기동 단계 실패다. Python 은 ready 전 error 를 start() 의 예외로 바꾼다.
        replies.push({{"type", "error"}, {"error", error.what()}});
        return 1;
    }
}
