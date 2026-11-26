#include "adapters/storage/storage_adapter.hpp"

#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>

#include <opencv2/imgcodecs.hpp>

#include "adapters/storage/file_util.hpp"
#include "common/py_json.hpp"

extern char** environ;

namespace pi::adapters {

namespace fs = std::filesystem;
using storage_detail::steady_now;

std::string default_config_dir() {
    const char* home = std::getenv("HOME");
    return (fs::path(home && *home ? home : ".") / ".config" / "pi-packet").string();
}

namespace storage_detail {

const char* config_file_name(msg::ConfigName name) {
    switch (name) {
        case msg::ConfigName::Mapping: return "mapping.json";
        case msg::ConfigName::CornerRecords: return "corner_records.json";
        case msg::ConfigName::BattleInputs: return "battle_inputs.json";
        case msg::ConfigName::SequenceButtons: return "sequence_buttons.json";
        case msg::ConfigName::SatietySequence: return "포만감.json";
    }
    return "";
}

}  // namespace storage_detail

namespace {

// kAllConfigs 는 ReloadConfigs 가 읽는 설정 목록과 순서입니다.
// 받는 계층이 설정마다 ConfigLoaded 를 한 번씩 받게 한다.
constexpr msg::ConfigName kAllConfigs[] = {msg::ConfigName::Mapping, msg::ConfigName::CornerRecords,
                                           msg::ConfigName::BattleInputs, msg::ConfigName::SequenceButtons,
                                           msg::ConfigName::SatietySequence};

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
FileState stat_file(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return {};
    return FileState{true, static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec,
                     static_cast<std::int64_t>(st.st_size)};
}

// strip_bom 은 UTF-8 BOM 을 뗍니다(Python encoding='utf-8-sig').
// Windows 편집기가 붙인 BOM 이 있는 포만감.json 도 읽게 한다.
std::string strip_bom(std::string text) {
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    return text;
}

// seconds_text 는 초 값을 사람이 읽는 문구로 바꿉니다(정수면 소수점 없이).
// 타임아웃 로그를 "60초" 처럼 보이게 한다.
std::string seconds_text(double seconds) {
    char out[32];
    std::snprintf(out, sizeof out, "%g", seconds);
    return out;
}

}  // namespace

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
        if (task) {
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

std::string StorageAdapter::config_path(msg::ConfigName name) const {
    if (name == msg::ConfigName::SatietySequence) return paths_.satiety_sequence;
    return (fs::path(paths_.config_dir) / storage_detail::config_file_name(name)).string();
}

// load_config 는 설정 파일 하나를 읽어 ConfigLoaded 를 만듭니다(일반 I/O 스레드).
// 검증은 받는 계층이 한다. 파일이 없으면 exists=false, 읽기·JSON 오류면 error 를 채우고 data 는 null 이다.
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
void StorageAdapter::on_save_config(const msg::SaveConfig& request) {
    post([this, request] {
        msg::ConfigSaved saved{request.name, request.request_id, false, ""};
        std::string path = config_path(request.name);
        try {
            if (request.name == msg::ConfigName::SatietySequence)
                throw std::runtime_error("포만감.json 은 읽기 전용입니다.");
            if (request.data.is_null()) {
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
        if (request.request_id != 0) bus_.publish(std::move(saved));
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
void StorageAdapter::on_frame(const msg::FrameReceived& frame) {
    if (!frame.jpeg) return;
    if (frame.reason) {
        bool dropped = false;
        {
            std::lock_guard lock(reason_mutex_);
            if (reason_queue_.size() >= kReasonQueueLimit) {
                dropped = true;
            } else {
                reason_queue_.push_back(frame.jpeg);
            }
        }
        if (dropped) {
            log("전투 거절 14 사진 처리 대기열 초과 · 사진 생략");
        } else {
            reason_wake_.notify_one();
        }
        return;
    }
    if (!frame.recording) return;
    const auto& timing = frame.timing;
    char name[96];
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
void StorageAdapter::on_log(const msg::LogLine& line) {
    std::string text = storage_detail::clock_local_now() + " " + line.text + "\n";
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
void StorageAdapter::reason_work() {
    for (;;) {
        msg::Bytes jpeg;
        {
            std::unique_lock lock(reason_mutex_);
            reason_wake_.wait(lock, [this] { return reason_closing_ || !reason_queue_.empty(); });
            if (reason_closing_) return;
            jpeg = std::move(reason_queue_.front());
            reason_queue_.pop_front();
        }
        process_reason(jpeg);
    }
}

// process_reason 은 거절 14 사진을 logs/14/reason.png 로 원자적으로 저장하고 외부 후처리를 실행합니다(Python save_rejection_reason).
// 후처리(stprocess.py)가 항상 같은 경로의 마지막 사진을 읽으므로 임시 파일 → rename 으로 바꾼다.
// Python 은 후처리를 타임아웃 없이 기다렸다. 여기서는 reason_timeout_s 가 지나면 프로세스 그룹을 SIGKILL 한다.
void StorageAdapter::process_reason(const msg::Bytes& jpeg) {
    std::string path = (fs::path(paths_.log_dir) / "14" / "reason.png").string();
    try {
        cv::Mat encoded(1, static_cast<int>(jpeg->size()), CV_8U, const_cast<std::uint8_t*>(jpeg->data()));
        cv::Mat frame = cv::imdecode(encoded, cv::IMREAD_COLOR);
        if (frame.empty()) throw std::runtime_error("JPEG 해석 실패");
        std::vector<std::uint8_t> png;
        if (!cv::imencode(".png", frame, png)) throw std::runtime_error("PNG 저장 형식 변환 실패");
        storage_detail::write_atomic(path, std::string(png.begin(), png.end()));
        log("전투 거절 14 사진 저장 · " + path);
    } catch (const std::exception& error) {
        // 사진 저장에 실패하면 이전 사진으로 후처리하지 않도록 여기서 끝낸다.
        log(std::string("전투 거절 14 사진 저장 실패 · ") + error.what());
        return;
    }
    if (paths_.reason_command.empty()) return;
    std::vector<char*> argv;
    for (auto& argument : paths_.reason_command) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    // 새 프로세스 그룹: 타임아웃 때 후처리가 띄운 자식까지 한 번에 kill 하려는 것이다.
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attributes, 0);
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, argv[0], nullptr, &attributes, argv.data(), environ);
    posix_spawnattr_destroy(&attributes);
    if (rc != 0) {
        log("전투 거절 14 사진 후처리 시작 실패 · [Errno " + std::to_string(rc) + "] " + std::strerror(rc) + ": '" +
            paths_.reason_command.front() + "'");
        return;
    }
    double deadline = steady_now() + paths_.reason_timeout_s;
    int status = 0;
    bool killed_by_timeout = false;
    bool killed_by_stop = false;
    for (;;) {
        pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) break;
        if (done < 0 && errno != EINTR) {
            log(std::string("전투 거절 14 사진 후처리 상태 확인 실패 · ") + std::strerror(errno));
            return;
        }
        if (stopping_ || steady_now() >= deadline) {
            killed_by_stop = stopping_;
            killed_by_timeout = !killed_by_stop;
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        std::unique_lock lock(reason_mutex_);
        reason_wake_.wait_for(lock, std::chrono::duration<double>(kReasonPollS), [this] { return stopping_.load(); });
    }
    if (killed_by_timeout) {
        log("전투 거절 14 사진 후처리 시간 초과 · " + seconds_text(paths_.reason_timeout_s) + "초 뒤 강제 종료");
    } else if (killed_by_stop) {
        log("전투 거절 14 사진 후처리 중단 · 앱 종료");
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        log("전투 거절 14 사진 후처리 완료");
    } else {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;
        log("전투 거절 14 사진 후처리 실패 · 종료 코드 " + std::to_string(code));
    }
}

}  // namespace pi::adapters
