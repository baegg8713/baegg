/*
 * [파일 개요] adapters/storage/storage_adapter.cpp
 *
 * (앱으로서 설명)
 *   StorageAdapter 구현. 읽는 순서 추천:
 *     생성자(구독·스레드) → on_reload/load_config(설정 읽기) → on_save_config(원자적 저장)
 *     → on_trace_*(전투 진단 폴더) → on_frame(거절 사진·영상 기록) → process_reason(외부 프로세스) → on_log.
 *
 * (개발지식을 위한 설명)
 *   - 스레드 4종: 일반 I/O(work), 진단 TraceWriter, 영상 TraceWriter, 거절 후처리(reason_work).
 *   - work 는 "큐 대기 + 주기 작업(1초마다 포만감.json 감시)" 을 한 루프에서 한다: wait_for 의 시간 제한을
 *     다음 주기 작업 시각까지로 잡는 기법이다(별도 타이머 스레드가 필요 없다).
 *   - 외부 프로세스: posix_spawnp 로 띄우고(fork+exec 를 한 번에, 메모리 복사 비용이 적다), waitpid(WNOHANG) 로
 *     20ms 마다 끝났는지 확인하며, 제한 시간이 지나면 kill(-pid) 로 프로세스 그룹 전체를 죽인다.
 *   - OpenCV 로 JPEG → PNG 변환(cv::imdecode / cv::imencode).
 *
 * (언어/문법 설명)
 *   extern 선언, using 선언(using storage_detail::steady_now), 이니셜라이저 리스트 for, std::make_unique,
 *   const_cast(C API 가 const 가 아닌 포인터를 요구할 때) 등이 나온다.
 */
#include "adapters/storage/storage_adapter.hpp"

#include <signal.h>    // (개발지식을 위한 설명) kill, SIGKILL
#include <spawn.h>     // (개발지식을 위한 설명) posix_spawnp: 새 프로세스 실행
#include <sys/stat.h>  // (개발지식을 위한 설명) stat: 파일 정보(mtime·크기)
#include <sys/wait.h>  // (개발지식을 위한 설명) waitpid, WIFEXITED 등 자식 종료 상태 매크로
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ctime>
#include <stdexcept>

#include <opencv2/imgproc.hpp>
#include "common/screen_geometry.hpp"
#include <opencv2/imgcodecs.hpp>  // (개발지식을 위한 설명) OpenCV 이미지 인코딩·디코딩 모듈

#include "adapters/storage/file_util.hpp"
#include "common/py_json.hpp"

// (언어/문법 설명) extern: "이 변수는 다른 곳(C 런타임)에 정의되어 있다" 는 선언. environ 은 현재 프로세스의 환경 변수 배열이다.
//   자식 프로세스에 같은 환경 변수를 넘기려고 쓴다.
extern char** environ;

namespace pi::adapters {

namespace fs = std::filesystem;
using storage_detail::steady_now;  // (언어/문법 설명) using 선언: 이 파일 안에서 steady_now 를 네임스페이스 없이 부를 수 있게

// (언어/문법 설명) const char* home 이 nullptr 이 아니고(home) 빈 문자열도 아니면(*home) 그 값을, 아니면 "." 을 쓴다.
std::string default_config_dir() {
    const char* home = std::getenv("HOME");
    return (fs::path(home && *home ? home : ".") / ".config" / "pi-packet").string();
}

namespace storage_detail {

// (언어/문법 설명) enum class 의 모든 값을 switch 로 다루면, 값이 추가될 때 컴파일러가 빠진 case 를 경고해 준다(-Wswitch).
//   함수 끝의 return ""; 은 잘못된 값이 들어온 경우를 위한 안전장치다.
const char* config_file_name(msg::ConfigName name) {
    switch (name) {
        case msg::ConfigName::Mapping: return "mapping.json";
        case msg::ConfigName::CornerRecords: return "corner_records.json";
        case msg::ConfigName::BattleInputs: return "battle_inputs.json";
        case msg::ConfigName::SequenceButtons: return "sequence_buttons.json";
        case msg::ConfigName::SatietySequence: return "포만감.json";
        case msg::ConfigName::InputSettings: return "input_settings.json";
        case msg::ConfigName::Reconnect: return "reconnect.json";
        case msg::ConfigName::MobileSlots: return "mobile_slots.json";
        case msg::ConfigName::CameraProfiles: return "camera_profiles.json";
    }
    return "";
}

}  // namespace storage_detail

namespace {

// kAllConfigs 는 ReloadConfigs 가 읽는 설정 목록과 순서입니다.
// 받는 계층이 설정마다 ConfigLoaded 를 한 번씩 받게 한다.
// (언어/문법 설명) constexpr C 배열. 크기 [] 를 비우면 초기화 목록 개수(8)로 정해진다.
constexpr msg::ConfigName kAllConfigs[] = {msg::ConfigName::Mapping, msg::ConfigName::CornerRecords,
                                           msg::ConfigName::BattleInputs, msg::ConfigName::SequenceButtons,
                                           msg::ConfigName::SatietySequence, msg::ConfigName::InputSettings,
                                           msg::ConfigName::Reconnect, msg::ConfigName::MobileSlots,
                                           msg::ConfigName::CameraProfiles};

// kReasonQueueLimit 은 처리를 기다리는 거절 사진 수의 상한입니다.
// 후처리가 늦을 때 사진이 끝없이 쌓이지 않게 한다(거절 14 는 드물어 보통 하나다).
constexpr std::size_t kReasonQueueLimit = 4;

// kReasonPollS 는 후처리 프로세스 종료를 확인하는 간격(초)입니다.
// 타임아웃·앱 종료에 빨리 반응하면서 CPU 를 거의 쓰지 않는 값이다.
constexpr double kReasonPollS = 0.02;

// FileState 는 파일의 (있음, mtime ns, 크기) 입니다.
// 포만감.json 이 바뀌었는지 mtime 과 크기로 판단한다(같은 초 안의 수정도 ns 로 잡는다).
struct FileState {
    bool exists = false;
    std::int64_t mtime_ns = 0;
    std::int64_t size = -1;
};

// stat_file 은 path 의 FileState 를 읽습니다.
// 읽을 수 없으면 없는 파일로 본다.
// (언어/문법 설명) struct stat st {}; 의 struct 키워드는 같은 이름의 함수 stat() 과 구분하려고 붙인다(C 이름 충돌).
//   return {}; 는 반환형(FileState)의 기본값을 돌려준다.
FileState stat_file(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return {};
    return FileState{true, static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec,
                     static_cast<std::int64_t>(st.st_size)};
}

// strip_bom 은 UTF-8 BOM 을 뗍니다(Python encoding='utf-8-sig').
// Windows 편집기가 붙인 BOM 이 있는 포만감.json 도 읽게 한다.
// (개발지식을 위한 설명) BOM(Byte Order Mark) EF BB BF: 일부 Windows 편집기가 UTF-8 파일 맨 앞에 붙이는 표시. JSON 파서는 이를 거부한다.
std::string strip_bom(std::string text) {
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    return text;
}

// seconds_text 는 초 값을 사람이 읽는 문구로 바꿉니다(정수면 소수점 없이).
// 타임아웃 로그를 "60초" 처럼 보이게 한다.
std::string seconds_text(double seconds) {
    char out[32];
    std::snprintf(out, sizeof out, "%g", seconds);  // (언어/문법 설명) %g: 불필요한 0 을 빼는 실수 서식(60.0 → "60")
    return out;
}

}  // namespace

/*
 * (앱으로서 설명) 구독 10개 → 설정·로그 디렉터리 생성 → TraceWriter 2개(진단·영상) → 일반 I/O·거절 후처리 스레드.
 *   진단 기록을 버리면 TraceStats 로 판단 계층에 알리고(진단 'end' 에 남김), 영상 기록을 버리면 처음 한 번만 로그.
 * (언어/문법 설명)
 *   - for (const auto& directory : {a, b}) 는 중괄호 목록(std::initializer_list)을 바로 순회한다.
 *   - std::make_unique<T>(인자...) 는 T 를 만들어 unique_ptr 로 돌려준다(new 를 직접 쓰지 않는 권장 방식).
 *   - 람다를 std::function 매개변수에 넘기면 자동으로 감싸진다.
 */
StorageAdapter::StorageAdapter(bus::Bus& bus, StoragePaths paths) : bus_(bus), paths_(std::move(paths)) {
    bus_.subscribe<msg::ReloadConfigs>([this](const msg::ReloadConfigs& m) { on_reload(m); });
    bus_.subscribe<msg::SaveConfig>([this](const msg::SaveConfig& m) { on_save_config(m); });
    bus_.subscribe<msg::ReadJsonFile>([this](const msg::ReadJsonFile& m) { on_read_json(m); });
    bus_.subscribe<msg::WriteJsonFile>([this](const msg::WriteJsonFile& m) { on_write_json(m); });
    bus_.subscribe<msg::TraceOpen>([this](const msg::TraceOpen& m) { on_trace_open(m); });
    bus_.subscribe<msg::TraceEvent>([this](const msg::TraceEvent& m) { on_trace_event(m); });
    bus_.subscribe<msg::TraceClose>([this](const msg::TraceClose& m) { on_trace_close(m); });
    bus_.subscribe<msg::FrameReceived>([this](const msg::FrameReceived& m) { on_frame(m); });
    bus_.subscribe<msg::LogLine>([this](const msg::LogLine& m) { on_log(m); });
    bus_.subscribe<msg::ProcessReconnectFrame>([this](const msg::ProcessReconnectFrame& m) {
        std::lock_guard lock(reason_mutex_);
        reason_queue_.push_back([this, m] {
            bool ok = false;
            try {
                const auto dir = fs::path(paths_.log_dir) / "reconnect";
                storage_detail::make_directories(dir.string());
                const auto path = dir / (storage_detail::stamp_local_now() + ".jpg");
                storage_detail::write_atomic(path.string(), std::string(m.jpeg->begin(), m.jpeg->end()));
                log("재접속 화면 저장 · " + path.string());
                ok = run_command(m.command, "재접속 스크립트", "재접속 스크립트", 0).ok;
            } catch (const std::exception& e) { log(std::string("재접속 처리 실패 · ") + e.what()); }
            bus_.publish(msg::ReconnectScriptFinished{m.id, ok});
        });
        reason_wake_.notify_one();
    });
    bus_.subscribe<msg::HuntingSessionEnded>([this](const msg::HuntingSessionEnded& session) {
        post([this, session] {
            try {
                auto clock_text = [](double wall, const char* format) {
                    auto time = static_cast<std::time_t>(wall);
                    std::tm tm{};
                    localtime_r(&time, &tm);
                    char buffer[32]{};
                    std::strftime(buffer, sizeof(buffer), format, &tm);
                    return std::string(buffer);
                };
                const auto date = clock_text(session.start_wall, "%y.%m.%d");
                const auto path = fs::path(paths_.log_dir) / ("전투집계_" + date + ".log");
                std::ifstream prior(path);
                unsigned number = 1;
                for (std::string line; std::getline(prior, line);) ++number;
                auto summary = date + " " + std::to_string(number) + "번 기록 · 시각 " +
                    clock_text(session.start_wall, "%H:%M") + " ~ " + clock_text(session.end_wall, "%H:%M") +
                    " · 정상전투 " + std::to_string(session.normal) + "회 · 비정상 전투 " +
                    std::to_string(session.abnormal) + "회";
                storage_detail::append_file(path.string(), summary + "\n");
                log(summary);
            } catch (const std::exception& error) { log(std::string("전투 집계 저장 실패 · ") + error.what()); }
        });
    });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown& m) { on_shutdown(m); });

    // Python ui.Application 이 기동 때 설정·로그 디렉터리를 만들던 것과 같다. 실패해도 앱은 뜨게 로그만 남긴다.
    for (const auto& directory : {paths_.config_dir, paths_.log_dir}) {
        try {
            storage_detail::make_directories(directory);
        } catch (const std::exception& error) {
            log(std::string("디렉터리 만들기 실패 · ") + error.what());
        }
    }
    trace_ = std::make_unique<storage_detail::TraceWriter>(
        "trace.jsonl", storage_detail::kTraceQueue, [this](const std::string& text) { log(text); },
        [this](std::uint64_t dropped) { bus_.publish(msg::TraceStats{dropped}); });
    video_ = std::make_unique<storage_detail::TraceWriter>(
        "frames.jsonl", storage_detail::kVideoQueue, [this](const std::string& text) { log(text); },
        [this](std::uint64_t dropped) {
            // 버릴 때마다 알리면 로그가 넘치므로 처음 버렸을 때 한 번만 알린다.
            if (dropped == 1) log("영상 저장 대기열 초과 · 일부 수신 JPG 생략");
        });
    worker_ = std::thread([this] { work(); });
    reason_thread_ = std::thread([this] { reason_work(); });
}

StorageAdapter::~StorageAdapter() { stop(); }

/*
 * (앱으로서 설명) 종료 순서가 의미 있다: 진단·영상 기록을 먼저 다 쓰고 → 후처리 프로세스를 끊고 →
 *   마지막에 일반 I/O 스레드(application.log 포함)를 닫는다. 그래야 다른 단계가 남긴 로그 줄까지 파일에 남는다.
 * (언어/문법 설명) trace_->join() 의 -> 는 포인터(unique_ptr)가 가리키는 객체의 멤버 호출.
 */
void StorageAdapter::stop() {
    stopping_ = true;
    if (trace_) trace_->join();
    if (video_) video_->join();
    {
        std::lock_guard lock(reason_mutex_);
        reason_closing_ = true;
    }
    reason_wake_.notify_all();
    if (reason_thread_.joinable()) reason_thread_.join();
    {
        std::lock_guard lock(task_mutex_);
        closing_ = true;
    }
    task_wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

// log 는 저장 adapter 의 알림을 LogLine 으로 보냅니다.
// 이 adapter 도 LogLine 을 받아 application.log 에 쓰므로 자기 알림도 파일에 남는다.
void StorageAdapter::log(const std::string& text) { bus_.publish(msg::LogLine{text, "storage"}); }

// post 는 일반 I/O 스레드에 일을 넘깁니다.
// 설정·파일 I/O 로 엔진 스레드를 막지 않게 한다. 닫힌 뒤에는 버린다.
void StorageAdapter::post(std::function<void()> task) {
    {
        std::lock_guard lock(task_mutex_);
        if (closing_) return;
        tasks_.push_back(std::move(task));
    }
    task_wake_.notify_one();
}

// work 는 일반 I/O 스레드 본문입니다. 받은 순서대로 일을 하고, 1초마다 포만감.json 변경을 확인한다.
// 순서를 지켜야 같은 설정의 저장·읽기가 뒤바뀌지 않는다. 닫힐 때 남은 일은 다 하고 끝난다.
/*
 * (개발지식을 위한 설명) wait_for 의 시간 제한 = "다음 감시 시각까지 남은 시간". 일이 오면 바로 깨고,
 *   안 오면 시간이 되어 깨서 watch_satiety 를 한다. 일 하나가 예외를 던져도 스레드가 죽지 않게 try/catch 로 감싼다.
 */
void StorageAdapter::work() {
    double next_watch = steady_now() + storage_detail::kSatietyPollS;
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(task_mutex_);
            double wait = std::max(0.0, next_watch - steady_now());
            task_wake_.wait_for(lock, std::chrono::duration<double>(wait),
                                [this] { return closing_ || !tasks_.empty(); });
            if (!tasks_.empty()) {
                task = std::move(tasks_.front());
                tasks_.pop_front();
            } else if (closing_) {
                return;
            }
        }
        if (task) {  // (언어/문법 설명) std::function 은 bool 로 변환되어 "담긴 함수가 있는가" 를 알려 준다
            try {
                task();
            } catch (const std::exception& error) {
                log(std::string("저장 작업 오류 · ") + error.what());
            }
        }
        if (steady_now() >= next_watch) {
            watch_satiety();
            next_watch = steady_now() + storage_detail::kSatietyPollS;
        }
    }
}

// (앱으로서 설명) 포만감.json·reconnect.json 은 pi/ 디렉터리(예전부터 사용자가 직접 고치던 파일)에 있고 나머지는 ~/.config/pi-packet/ 에 있다.
// (언어/문법 설명) 멤버 함수 끝의 const: 이 함수 안에서 멤버를 바꾸지 않는다.
std::string StorageAdapter::config_path(msg::ConfigName name) const {
    if (name == msg::ConfigName::SatietySequence) return paths_.satiety_sequence;
    if (name == msg::ConfigName::Reconnect) return paths_.reconnect;
    return (fs::path(paths_.config_dir) / storage_detail::config_file_name(name)).string();
}

// load_config 는 설정 파일 하나를 읽어 ConfigLoaded 를 만듭니다(일반 I/O 스레드).
// 검증은 받는 계층이 한다. 파일이 없으면 exists=false, 읽기·JSON 오류면 error 를 채우고 data 는 null 이다.
/*
 * (앱으로서 설명) "설정이 깨져도 앱은 뜬다" 의 핵심: 오류를 예외로 던지지 않고 ConfigLoaded.error 에 담아 보낸다.
 *   받는 계층(판단·UI)은 기본값을 쓰고 로그를 남긴다.
 * (언어/문법 설명) msg::Json::parse(text) 는 nlohmann::json 의 정적 함수로 문자열을 JSON 값으로 파싱한다(실패 시 예외).
 *   loaded.data = nullptr; 은 JSON null 값을 넣는다.
 */
msg::ConfigLoaded StorageAdapter::load_config(msg::ConfigName name) {
    msg::ConfigLoaded loaded;
    loaded.name = name;
    std::string path = config_path(name);
    FileState state = stat_file(path);
    if (name == msg::ConfigName::SatietySequence) {
        satiety_watching_ = true;
        satiety_exists_ = state.exists;
        satiety_mtime_ns_ = state.mtime_ns;
        satiety_size_ = state.size;
    }
    if (!state.exists) return loaded;
    loaded.exists = true;
    try {
        std::string text = storage_detail::read_file(path);
        if (name == msg::ConfigName::SatietySequence) text = strip_bom(std::move(text));
        loaded.data = msg::Json::parse(text);
    } catch (const std::exception& error) {
        loaded.data = nullptr;
        loaded.error = error.what();
    }
    return loaded;
}

// watch_satiety 는 포만감.json 의 mtime·크기가 바뀌었으면 다시 읽어 ConfigLoaded 로 보냅니다.
// 실행 중 사용자가 파일을 고쳐도 판단 계층이 새 시퀀스를 쓰게 한다. ReloadConfigs 전에는 감시하지 않는다.
void StorageAdapter::watch_satiety() {
    if (!satiety_watching_) return;
    FileState state = stat_file(paths_.satiety_sequence);
    if (state.exists == satiety_exists_ && state.mtime_ns == satiety_mtime_ns_ && state.size == satiety_size_) return;
    bus_.publish(load_config(msg::ConfigName::SatietySequence));
}

// on_reload 는 모든 설정을 읽어 ConfigLoaded 로 보냅니다.
// 조립 직후 한 번 받아 각 계층이 초기값을 받게 한다.
void StorageAdapter::on_reload(const msg::ReloadConfigs&) {
    post([this] {
        for (auto name : kAllConfigs) bus_.publish(load_config(name));
    });
}

// on_save_config 는 설정을 원자적으로 저장하거나(data 가 null 이면) 지웁니다.
// Python 의 mapping·corner_records 는 덮어쓰기였지만 여기서는 모두 임시 파일 → rename 이다.
// 형식은 Python json.dumps(indent=2, ensure_ascii=False) 이고 battle_inputs.json 만 끝에 줄바꿈을 붙인다(Python 과 같다).
/*
 * (앱으로서 설명) 보낸 쪽: 판단 계층(Mapping·CornerRecords·BattleInputs, request_id 0 = 답 필요 없음),
 *   UI(SequenceButtons·MobileSlots)·휴대폰 패널(MobileSlots), request_id ≠ 0 = ConfigSaved 로 답. request_id 0 인데 실패하면 로그로만 알린다.
 *   SequenceButtons·MobileSlots 는 저장에 성공하면 파일을 다시 읽어 ConfigLoaded 로도 알린다(두 화면이 같은 내용을 보게).
 * (언어/문법 설명) [this, request] 는 request 를 값으로 복사 캡처한다(handler 가 끝나도 작업 스레드에서 쓸 수 있게).
 */
void StorageAdapter::on_save_config(const msg::SaveConfig& request) {
    post([this, request] {
        msg::ConfigSaved saved{request.name, request.request_id, false, ""};
        std::string path = config_path(request.name);
        try {
            if (request.data.is_null()) {
                // (개발지식을 위한 설명) ENOENT(파일 없음)는 "이미 지워진 것" 이라 성공으로 본다(멱등 삭제).
                if (::unlink(path.c_str()) != 0 && errno != ENOENT)
                    throw std::runtime_error("[Errno " + std::to_string(errno) + "] " + std::strerror(errno) + ": '" +
                                             path + "'");
            } else {
                std::string text = common::py_dumps(request.data, 2);
                if (request.name == msg::ConfigName::BattleInputs) text += "\n";
                storage_detail::write_atomic(path, text);
            }
            saved.ok = true;
        } catch (const std::exception& error) {
            saved.error = error.what();
            if (request.request_id == 0)
                log(std::string("설정 저장 실패 · ") + storage_detail::config_file_name(request.name) + " · " +
                    saved.error);
        }
        const bool ok = saved.ok;
        if (request.request_id != 0) bus_.publish(std::move(saved));
        // 시퀀스 버튼과 휴대폰 배정은 UI 와 휴대폰 패널이 함께 본다. 한쪽이 저장하면 다른 쪽도 새 내용을 받게 다시 읽어 알린다.
        if (ok && (request.name == msg::ConfigName::SequenceButtons || request.name == msg::ConfigName::MobileSlots))
            bus_.publish(load_config(request.name));
    });
}

// on_read_json 은 임의 JSON 파일을 읽습니다(시퀀스 편집기 열기).
// 검증은 요청한 계층이 한다.
void StorageAdapter::on_read_json(const msg::ReadJsonFile& request) {
    post([this, request] {
        msg::JsonFileRead result{request.request_id, request.path, false, nullptr, ""};
        try {
            result.data = msg::Json::parse(storage_detail::read_file(request.path));
            result.ok = true;
        } catch (const std::exception& error) {
            result.data = nullptr;
            result.error = error.what();
        }
        bus_.publish(std::move(result));
    });
}

// on_write_json 은 임의 JSON 파일을 원자적으로 씁니다(시퀀스 편집기 저장, Python json.dump(indent=2)).
// Python 은 덮어쓰기였지만 반쯤 쓴 파일이 남지 않게 임시 파일 → rename 으로 바꿨다.
void StorageAdapter::on_write_json(const msg::WriteJsonFile& request) {
    post([this, request] {
        msg::JsonFileWritten result{request.request_id, request.path, false, ""};
        try {
            storage_detail::write_atomic(request.path, common::py_dumps(request.data, 2));
            result.ok = true;
        } catch (const std::exception& error) {
            result.error = error.what();
        }
        bus_.publish(std::move(result));
    });
}

// on_trace_open 은 전투 하나의 진단 폴더 경로를 정합니다(Python BattleTrace.new_battle).
// 시각을 앞에 두어 이름순 정렬이 곧 시간순이고, 같은 번호의 전투가 반복돼도 겹치지 않는다. 폴더는 첫 기록 때 만든다.
// (앱으로서 설명) 판단 계층(BattleTraceRecorder)이 전투 시작 때 보낸다. trace_id → 폴더 경로를 map 에 기억한다.
// (언어/문법 설명) trace_dirs_[key] = value; map 의 [] 는 키가 없으면 새로 만들고 값을 대입한다.
void StorageAdapter::on_trace_open(const msg::TraceOpen& request) {
    std::string path = (fs::path(paths_.log_dir) / "battle_diagnostics" /
                        (storage_detail::stamp_local_now() + "_battle_" + std::to_string(request.battle_number)))
                           .string();
    trace_dirs_[request.trace_id] = path;
    bus_.publish(msg::TraceOpened{request.trace_id, path});
    bus_.publish(msg::TraceStats{trace_->dropped()});
}

// on_trace_event 는 trace.jsonl 한 줄을 기록 큐에 넣습니다(Python BattleTrace.record).
// time·monotonic 은 받은 순간의 값이고 필드는 그 뒤에 이어 붙인다. 닫힌·모르는 trace_id 는 버린다.
/*
 * (언어/문법 설명)
 *   - auto it = map.find(key); if (it == map.end()) ... : 키 검색의 표준 관용구. it->second 가 값이다.
 *   - JSON 객체 반복자: field.key() 로 키, field.value() 로 값. 순서를 지키는 ordered_json 으로 옮기려고 dump→parse 로 복사한다.
 */
void StorageAdapter::on_trace_event(const msg::TraceEvent& event) {
    auto it = trace_dirs_.find(event.trace_id);
    if (it == trace_dirs_.end()) return;
    nlohmann::ordered_json entry;
    entry["event"] = event.event;
    entry["time"] = storage_detail::iso_local_now();
    entry["monotonic"] = steady_now();
    if (event.fields.is_object())
        for (auto field = event.fields.begin(); field != event.fields.end(); ++field)
            entry[field.key()] = nlohmann::ordered_json::parse(field.value().dump());
    trace_->push(storage_detail::TraceWriter::Item{it->second, std::move(entry), event.image, ""});
}

// on_trace_close 는 진단 폴더를 닫습니다. 이후 같은 trace_id 의 기록은 버린다.
// 닫힌 전투에 늦게 온 기록이 다음 전투 폴더와 섞이지 않게 한다.
void StorageAdapter::on_trace_close(const msg::TraceClose& request) { trace_dirs_.erase(request.trace_id); }

// on_frame 은 받은 프레임 가운데 보관할 것을 처리합니다.
// 거절 14 사진(reason)은 PNG 저장·후처리 스레드로, 전투 불가 기록 구간 프레임은 video_rx/rejection_<ID>/ 로 보낸다
// (Python archive_received_frame: 파일명에 노트북 시퀀스·송신 시각을 넣어 노트북 쪽 기록과 1:1 대조한다).
/*
 * (앱으로서 설명) 화면 adapter 가 보낸 모든 FrameReceived 가 여기 오지만 대부분은 바로 return 된다.
 *   보관 대상은 둘뿐: (1) 거절 14 증거 사진, (2) 14번 공지의 어두운 픽셀 판정 뒤 18초 기록 구간의 프레임.
 * (언어/문법 설명) 삼항으로 JSON null 만들기: nlohmann::ordered_json() 기본 생성은 null 값이다.
 *   std::llround 는 가장 가까운 정수(long long)로 반올림한다.
 */
void StorageAdapter::on_frame(const msg::FrameReceived& frame) {
    if (!frame.jpeg) return;
    if (frame.reason) {
        bool dropped = false;
        {
            std::lock_guard lock(reason_mutex_);
            if (reason_queue_.size() >= kReasonQueueLimit) {
                dropped = true;
            } else {
                reason_queue_.push_back([this, frame] { process_reason(frame); });
            }
        }
        if (dropped) {
            log("전투 거절 14 사진 처리 대기열 초과 · 사진 생략");
        } else {
            reason_wake_.notify_one();
        }
        return;
    }
    if (frame.recording) archive_frame(frame);
}

void StorageAdapter::archive_frame(const msg::FrameReceived& frame) {
    const auto& timing = frame.timing;
    char name[96];
    // (개발지식을 위한 설명) %08lld: 8자리 0 채움이라 파일 이름순 정렬이 시퀀스 순서와 같다.
    std::snprintf(name, sizeof name, "%08lld_%lld.jpg", static_cast<long long>(timing.sequence),
                  static_cast<long long>(timing.sender_ns));
    std::string directory =
        (fs::path(paths_.log_dir) / "video_rx" / ("rejection_" + std::to_string(*frame.recording))).string();
    nlohmann::ordered_json entry;
    entry["event"] = "received";
    entry["time"] = storage_detail::iso_local_now();
    entry["monotonic"] = steady_now();
    entry["frame_id"] = timing.frame_id;
    entry["sequence"] = timing.sequence;
    entry["sender_ns"] = timing.sender_ns;
    entry["bytes"] = timing.bytes;
    // Python 은 요청 FPS 를 정수로 담았다.
    entry["expected_fps"] = static_cast<std::int64_t>(std::llround(timing.expected_fps));
    entry["scheduled_at"] = timing.scheduled_at;
    entry["received_at"] = timing.received_at;
    entry["request_wall_ns"] = timing.request_wall_ns;
    entry["received_wall_ns"] = timing.received_wall_ns;
    // 수신 순간에 보관하므로 판독 시각은 아직 없다(Python None).
    entry["ready_at"] = timing.ready_at != 0 ? nlohmann::ordered_json(timing.ready_at) : nlohmann::ordered_json();
    entry["analyzed_wall_ns"] =
        timing.analyzed_wall_ns != 0 ? nlohmann::ordered_json(timing.analyzed_wall_ns) : nlohmann::ordered_json();
    entry["frame_request"] = timing.frame_request;
    video_->push(storage_detail::TraceWriter::Item{directory, std::move(entry), frame.jpeg, name});
}

// on_log 는 로그 한 줄을 application.log 에 시각과 함께 덧붙입니다(Python Application.log 의 파일 쓰기).
// 시각은 받은 순간의 로컬 시각이다. 파일 쓰기 실패는 로그로 다시 알리지 않는다(무한 반복 방지).
// (개발지식을 위한 설명) 로그 쓰기 실패를 다시 LogLine 으로 보내면 그것도 실패해 끝없이 되풀이된다. 그래서 stderr 로만 남긴다.
void StorageAdapter::on_log(const msg::LogLine& line) {
    std::string text = storage_detail::clock_local_now() + " " + line.text + "\n";
    if (line.text.starts_with("셔플") || line.text.starts_with("거절 분기 픽셀"))
        std::fprintf(stderr, "[shuffle_live] %s", text.c_str());
    post([this, text = std::move(text)] {
        try {
            storage_detail::append_file((fs::path(paths_.log_dir) / "application.log").string(), text);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "application.log 쓰기 실패 · %s\n", error.what());
        }
    });
}

// on_shutdown 은 진단·영상 기록을 닫습니다(Python close_logs 의 trace.close·video_trace.close).
// 이후 기록은 받지 않고, 쓰기 스레드는 남은 큐를 다 쓰고 끝난다. join 은 stop() 이 한다.
void StorageAdapter::on_shutdown(const msg::Shutdown&) {
    trace_->close();
    video_->close();
}

// reason_work 는 거절 사진 후처리 스레드 본문입니다.
// 외부 프로세스를 기다리는 동안 다른 저장이 멈추지 않게 따로 둔다.
// (개발지식을 위한 설명) 다른 작업 루프와 달리 닫히면 남은 사진을 처리하지 않고 바로 끝난다(종료가 60초씩 늦어지지 않게).
void StorageAdapter::reason_work() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(reason_mutex_);
            reason_wake_.wait(lock, [this] { return reason_closing_ || !reason_queue_.empty(); });
            if (reason_closing_) return;
            task = std::move(reason_queue_.front());
            reason_queue_.pop_front();
        }
        task();
    }
}

// process_reason 은 거절 14 사진을 logs/14/reason.png 로 원자적으로 저장하고 외부 후처리를 실행합니다(Python save_rejection_reason).
// 후처리(stprocess.py)가 항상 같은 경로의 마지막 사진을 읽으므로 임시 파일 → rename 으로 바꾼다.
// Python 은 후처리를 타임아웃 없이 기다렸다. 여기서는 reason_timeout_s 가 지나면 프로세스 그룹을 SIGKILL 한다.
/*
 * (앱으로서 설명) 서버가 "전투 거절 코드 14" 를 보내면 판단 계층이 모든 자동 입력을 멈추고 화면 사진을 요청한다.
 *   그 사진을 PNG 로 저장하고 외부 OCR 프로그램(stprocess.py)으로 화면 문구를 읽게 한다.
 * (개발지식을 위한 설명)
 *   1) JPEG → cv::imdecode → cv::Mat(픽셀 행렬) → cv::imencode(".png") → write_atomic.
 *   2) posix_spawnp: PATH 에서 실행 파일을 찾아 새 프로세스로 실행. POSIX_SPAWN_SETPGROUP + pgroup 0 으로
 *      자식이 새 프로세스 그룹의 리더가 되게 한다(그룹 id = 자식 pid).
 *   3) waitpid(pid, &status, WNOHANG): 기다리지 않고 "끝났나?" 만 확인(폴링). 끝났으면 status 에 종료 정보.
 *   4) 시간 초과/앱 종료면 kill(-pid, SIGKILL): 음수 pid 는 "그 프로세스 그룹 전체" 를 뜻한다(손자 프로세스까지).
 *      죽인 뒤 waitpid 로 회수(reap)해야 좀비 프로세스가 남지 않는다.
 *   5) WIFEXITED/WEXITSTATUS(정상 종료와 종료 코드), WIFSIGNALED/WTERMSIG(시그널로 죽음) 매크로로 결과를 해석한다.
 * (언어/문법 설명)
 *   - cv::Mat encoded(1, n, CV_8U, ptr): 기존 버퍼를 복사 없이 1×n 바이트 행렬로 감싼다. OpenCV 가 non-const 포인터를
 *     요구해 const_cast 로 const 를 뗀다(실제로 쓰지는 않으므로 안전).
 *   - argv 는 C 식 "char* 배열 + 끝 nullptr" 이어야 해 vector<char*> 를 만들고 .data() 로 넘긴다.
 *   - while (...) { } 의 빈 본문: EINTR 이면 다시 waitpid 를 부르는 것만 반복한다.
 */
void StorageAdapter::process_reason(msg::FrameReceived photo) {
    const auto& jpeg = photo.jpeg;
    auto finished = [this](bool ok, std::string error = {}) {
        bus_.publish(msg::ReasonFrameProcessed{ok, std::move(error)});
    };
    std::string path = (fs::path(paths_.log_dir) / "14" / "reason.png").string();
    try {
        cv::Mat encoded(1, static_cast<int>(jpeg->size()), CV_8U, const_cast<std::uint8_t*>(jpeg->data()));
        cv::Mat frame = cv::imdecode(encoded, cv::IMREAD_COLOR);
        if (frame.empty()) throw std::runtime_error("JPEG 해석 실패");
        const int x = 890 * frame.cols / common::kDesktopFrameWidth;
        const int y = 250 * frame.rows / common::kDesktopFrameHeight;
        cv::Mat gray;
        cv::cvtColor(frame(cv::Rect(x, y, 1, 1)), gray, cv::COLOR_BGR2GRAY);
        const int value = gray.at<std::uint8_t>(0, 0);
        const bool start_shuffle = value <= 100;
        bus_.publish(msg::NoticeClassified{start_shuffle});
        log("거절 분기 픽셀 (" + std::to_string(x) + "," + std::to_string(y) + ") = " +
            std::to_string(value) + (start_shuffle ? " · 셔플" : " · 공지"));
        if (start_shuffle) {
            photo.recording = photo.timing.received_wall_ns;
            bus_.publish(msg::ReasonFrameProcessed{true, {}, true, *photo.recording});
            archive_frame(photo);
        }
        std::vector<std::uint8_t> png;
        if (!cv::imencode(".png", frame, png)) throw std::runtime_error("PNG 저장 형식 변환 실패");
        storage_detail::write_atomic(path, std::string(png.begin(), png.end()));
        log("전투 거절 14 사진 저장 · " + path);
        if (start_shuffle) return;
    } catch (const std::exception& error) {
        // 사진 저장에 실패하면 이전 사진으로 후처리하지 않도록 여기서 끝낸다.
        log(std::string("전투 거절 14 사진 저장 실패 · ") + error.what());
        if (!photo.recording) finished(false, std::string("사진 저장 실패 · ") + error.what());
        return;
    }
    finish_reason_commands(path);
}

StorageAdapter::CommandResult StorageAdapter::run_command(std::vector<std::string> arguments,
        const std::string& log_prefix, const std::string& error_prefix, double timeout_s) {
        CommandResult result;
        if (arguments.empty()) return result;
        std::vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);

        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        // 새 프로세스 그룹: 타임아웃 때 스크립트가 띄운 자식까지 한 번에 kill 하려는 것이다.
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attributes, 0);
        pid_t pid = 0;
        const int rc = posix_spawnp(&pid, argv[0], nullptr, &attributes, argv.data(), environ);
        posix_spawnattr_destroy(&attributes);
        if (rc != 0) {
            const std::string detail = "[Errno " + std::to_string(rc) + "] " + std::strerror(rc) + ": '" +
                                       arguments.front() + "'";
            log(log_prefix + " 시작 실패 · " + detail);
            return CommandResult{false, false, error_prefix + " 시작 실패 · " + detail};
        }

        const double deadline = timeout_s > 0 ? steady_now() + timeout_s : 0;
        int status = 0;
        bool killed_by_timeout = false;
        bool killed_by_stop = false;
        for (;;) {
            const pid_t done = ::waitpid(pid, &status, WNOHANG);
            if (done == pid) break;
            if (done < 0 && errno != EINTR) {
                const std::string detail = std::strerror(errno);
                log(log_prefix + " 상태 확인 실패 · " + detail);
                return CommandResult{false, false, error_prefix + " 상태 확인 실패 · " + detail};
            }
            if (stopping_ || (timeout_s > 0 && steady_now() >= deadline)) {
                killed_by_stop = stopping_;
                killed_by_timeout = !killed_by_stop;
                ::kill(-pid, SIGKILL);
                ::kill(pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                break;
            }
            // sleep 대신 condition_variable 로 20ms 대기한다. 앱 종료면 즉시 깬다.
            std::unique_lock lock(reason_mutex_);
            reason_wake_.wait_for(lock, std::chrono::duration<double>(kReasonPollS), [this] { return stopping_.load(); });
        }

        if (killed_by_timeout) {
            log(log_prefix + " 시간 초과 · " + seconds_text(timeout_s) + "초 뒤 강제 종료");
            return CommandResult{false, false, error_prefix + " 시간 초과"};
        }
        if (killed_by_stop) {
            log(log_prefix + " 중단 · 앱 종료");
            return CommandResult{false, true, "앱 종료로 " + error_prefix + " 중단"};
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            log(log_prefix + " 완료");
            return result;
        }
        // 정상 종료면 종료 코드, 시그널로 죽었으면 -시그널 번호, 그 밖은 -1.
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;
        log(log_prefix + " 실패 · 종료 코드 " + std::to_string(code));
        return CommandResult{false, false, error_prefix + " 종료 코드 " + std::to_string(code)};
}

void StorageAdapter::finish_reason_commands(const std::string& path) {
    auto finished = [this](bool ok, std::string error) {
        bus_.publish(msg::ReasonFrameProcessed{ok, std::move(error)});
    };
    auto arguments = paths_.reason_command;
    if (!arguments.empty()) arguments.push_back(path);
    const CommandResult photo =
        run_command(std::move(arguments), "전투 거절 14 사진 후처리", "후처리", paths_.reason_timeout_s);
    if (photo.stopped) {
        finished(false, photo.error);
        return;
    }
    if (!photo.ok && !paths_.notice_command.empty())
        log("전투 거절 14 사진 후처리 경고 · " + photo.error + " · 공지글 스크립트는 계속 실행합니다.");

    if (paths_.notice_command.empty()) {
        finished(photo.ok, photo.error);
        return;
    }
    log("카페 공지글 스크립트 실행 시작");
    // 사용자가 의도한 블로킹 단계라 시간 제한은 두지 않는다. 앱 종료 요청 때는 위 루프가 프로세스 그룹을 중단한다.
    const CommandResult notice = run_command(paths_.notice_command, "카페 공지글 스크립트", "공지글 스크립트", 0);
    if (!notice.ok) {
        finished(false, notice.error);
        return;
    }
    // ok=true이면서 error가 있으면 사진 후처리만 실패했고, 공지글 파일 생성은 성공했다는 뜻이다.
    finished(true, photo.ok ? std::string{} : photo.error);
}

}  // namespace pi::adapters
