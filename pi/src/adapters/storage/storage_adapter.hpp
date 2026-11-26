// 저장 adapter: 설정 파일·진단 기록·로그·외부 후처리 프로세스를 맡는 외부 경계입니다.
// 판단 계층이 파일을 직접 읽고 쓰지 않게 해(Python decision.py 의 load/save/subprocess), 판단을 디스크 없이 테스트하게 합니다.
// 원본: decision.py(설정 load/save·save_rejection_reason·archive_received_frame), battle_trace.py, mapping.py,
// corner_calibration.py, battle_inputs.py, sequence_editor.py 의 파일 I/O, ui.py 의 로그 파일 쓰기.
#pragma once

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "adapters/storage/trace_writer.hpp"
#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/storage.hpp"

namespace pi::adapters {

// default_config_dir 는 기본 설정 디렉터리(~/.config/pi-packet)입니다.
// Python 판과 같은 위치라 기존 설정을 그대로 읽는다. HOME 이 없으면 현재 디렉터리 아래 .config 를 쓴다.
std::string default_config_dir();

// StoragePaths 는 저장 adapter 가 쓰는 경로·외부 명령입니다.
// 조립 지점이 정하게 해, 테스트가 임시 디렉터리와 가짜 명령을 쓰게 합니다.
struct StoragePaths {
    std::string config_dir = default_config_dir();   // mapping.json 등
    std::string log_dir = "pi/logs";                  // application.log, battle_diagnostics/, video_rx/, 14/
    std::string satiety_sequence = "pi/포만감.json";  // 읽기 전용, 바뀌면 다시 읽는다
    std::vector<std::string> reason_command = {"/home/pi/stprocess/.venv/bin/python", "/home/pi/ocr_app/stprocess.py"};
    double reason_timeout_s = 60;                     // 넘으면 후처리 프로세스 그룹을 kill 한다
};

namespace storage_detail {

// kTraceQueue·kVideoQueue 는 진단·영상 기록 큐 크기입니다(Python BattleTrace 와 같다).
// 영상 기록은 20 FPS 로 들어와 더 크게 둔다. 디스크가 잠시 느려도 견딜 여유다.
inline constexpr std::size_t kTraceQueue = 64;
inline constexpr std::size_t kVideoQueue = 128;
// kSatietyPollS 는 포만감.json 변경을 확인하는 간격(초)입니다.
// 사용자가 실행 중에 파일을 고쳐도 1초 안에 반영되게 한다(Python 은 쓸 때마다 다시 읽었다).
inline constexpr double kSatietyPollS = 1.0;

// config_file_name 은 ConfigName 의 파일 이름입니다(SatietySequence 는 StoragePaths 가 정한다).
// Python 판과 같은 이름이라 기존 설정을 그대로 읽는다.
const char* config_file_name(msg::ConfigName name);

}  // namespace storage_detail

// StorageAdapter 는 파일 쓰기·읽기를 자기 스레드들에서 하고 결과를 버스 메시지로 돌려주는 외부 경계입니다.
// 스레드: 일반 I/O(설정·JSON 파일·application.log·포만감 감시), 전투 진단 기록, 영상 기록, 거절 사진 후처리.
// 거절 사진 후처리를 따로 두어 외부 프로세스가 늦어도 다른 저장이 멈추지 않게 한다(Python 은 판독 스레드가 무기한 멈췄다).
class StorageAdapter {
public:
    // StorageAdapter 는 handler 를 등록하고 디렉터리를 만든 뒤 작업 스레드를 띄웁니다.
    // 설정은 ReloadConfigs 를 받을 때 읽는다(조립이 끝난 뒤 한 번 보내 각 계층이 초기값을 받게).
    StorageAdapter(bus::Bus& bus, StoragePaths paths);
    ~StorageAdapter();
    StorageAdapter(const StorageAdapter&) = delete;
    StorageAdapter& operator=(const StorageAdapter&) = delete;

    // stop 은 큐에 남은 기록을 쓰고, 실행 중인 후처리 프로세스를 kill 한 뒤 모든 스레드를 join 합니다. 여러 번 불러도 된다.
    // 앱 종료 때 반쯤 쓴 기록·고아 프로세스가 남지 않게 한다.
    void stop();

private:
    void on_reload(const msg::ReloadConfigs&);
    void on_save_config(const msg::SaveConfig& request);
    void on_read_json(const msg::ReadJsonFile& request);
    void on_write_json(const msg::WriteJsonFile& request);
    void on_trace_open(const msg::TraceOpen& request);
    void on_trace_event(const msg::TraceEvent& event);
    void on_trace_close(const msg::TraceClose& request);
    void on_frame(const msg::FrameReceived& frame);
    void on_log(const msg::LogLine& line);
    void on_shutdown(const msg::Shutdown&);

    std::string config_path(msg::ConfigName name) const;
    msg::ConfigLoaded load_config(msg::ConfigName name);
    void watch_satiety();
    void post(std::function<void()> task);
    void work();
    void reason_work();
    void process_reason(const msg::Bytes& jpeg);
    void log(const std::string& text);

    bus::Bus& bus_;
    StoragePaths paths_;

    // 일반 I/O 스레드.
    std::mutex task_mutex_;
    std::condition_variable task_wake_;
    std::deque<std::function<void()>> tasks_;
    bool closing_ = false;
    std::thread worker_;

    // 포만감.json 감시 상태(일반 I/O 스레드만 쓴다).
    bool satiety_watching_ = false;
    bool satiety_exists_ = false;
    std::int64_t satiety_mtime_ns_ = 0;
    std::int64_t satiety_size_ = -1;

    // 진단 기록(엔진 스레드가 trace_id → 폴더를 관리한다).
    std::map<std::uint64_t, std::string> trace_dirs_;
    std::unique_ptr<storage_detail::TraceWriter> trace_;
    std::unique_ptr<storage_detail::TraceWriter> video_;

    // 거절 사진 후처리 스레드.
    std::mutex reason_mutex_;
    std::condition_variable reason_wake_;
    std::deque<msg::Bytes> reason_queue_;
    bool reason_closing_ = false;
    std::atomic<bool> stopping_{false};
    std::thread reason_thread_;
};

}  // namespace pi::adapters
