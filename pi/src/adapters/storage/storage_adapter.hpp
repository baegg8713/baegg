// 저장 adapter: 설정 파일·진단 기록·로그·외부 후처리 프로세스를 맡는 외부 경계입니다.
// 판단 계층이 파일을 직접 읽고 쓰지 않게 해(Python decision.py 의 load/save/subprocess), 판단을 디스크 없이 테스트하게 합니다.
// 원본: decision.py(설정 load/save·save_rejection_reason·archive_received_frame), battle_trace.py, mapping.py,
// corner_calibration.py, battle_inputs.py, sequence_editor.py 의 파일 I/O, ui.py 의 로그 파일 쓰기.
/*
 * [파일 개요] adapters/storage/storage_adapter.hpp
 *
 * (앱으로서 설명)
 *   앱의 "디스크 창구". 다른 계층은 파일을 직접 만지지 않고 이 adapter 에 메시지를 보낸다.
 *     - 설정: ReloadConfigs(시작 때) → 각 설정 파일을 읽어 ConfigLoaded 발행. SaveConfig → 원자적 저장 → ConfigSaved.
 *       설정 종류: mapping.json(좌표 보정), corner_records.json(보정 기록), battle_inputs.json(전투 입력),
 *       sequence_buttons.json(시퀀스 버튼), 포만감.json(포만감 회복 시퀀스, 1초마다 변경 감시).
 *     - 시퀀스 편집기: ReadJsonFile/WriteJsonFile → JsonFileRead/JsonFileWritten.
 *     - 전투 진단: TraceOpen/TraceEvent/TraceClose → logs/battle_diagnostics/<전투>/.
 *     - 영상 기록: FrameReceived(recording 표시) → logs/video_rx/rejection_<ID>/.
 *     - 거절 14 사진: FrameReceived(reason) → logs/14/reason.png 저장 → 외부 OCR 후처리 프로세스 실행.
 *     - 로그: LogLine → logs/application.log.
 *
 * (개발지식을 위한 설명)
 *   - I/O 를 경계로 몰아넣으면 판단 계층을 "순수" 하게 유지해 디스크 없이 테스트할 수 있다(관심사 분리).
 *   - 스레드를 용도별로 나눈다(일반 I/O, 진단, 영상, 거절 후처리). 느린 작업 하나가 다른 저장을 막지 않게 하는 격리(bulkhead) 설계다.
 *   - 외부 프로세스는 fork/exec 로 띄우고 제한 시간(60초)을 넘으면 프로세스 그룹째 SIGKILL 한다(자식의 자식까지 정리).
 *
 * (언어/문법 설명)
 *   std::unique_ptr: 단독 소유 스마트 포인터. TraceWriter 처럼 복사 불가·지연 생성이 필요한 객체를 멤버로 둘 때 쓴다.
 *   std::map: 키 정렬 트리 기반 연관 컨테이너.
 */
#pragma once

#include <sys/types.h>  // (개발지식을 위한 설명) pid_t 등 POSIX 기본 타입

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
// (개발지식을 위한 설명) ~/.config/<앱> 은 XDG Base Directory 관례의 사용자 설정 위치다.
std::string default_config_dir();

// StoragePaths 는 저장 adapter 가 쓰는 경로·외부 명령입니다.
// 조립 지점이 정하게 해, 테스트가 임시 디렉터리와 가짜 명령을 쓰게 합니다.
// (언어/문법 설명) 멤버 기본값에 함수 호출(default_config_dir())이나 중괄호 목록(vector)도 쓸 수 있다.
struct StoragePaths {
    std::string config_dir = default_config_dir();   // mapping.json 등
    std::string log_dir = "pi/logs";                  // application.log, battle_diagnostics/, video_rx/, 14/
    std::string satiety_sequence = "pi/포만감.json";  // 바뀌면 다시 읽는다(입력 설정 탭에서도 저장)
    std::string reconnect = "pi/reconnect.json";      // 주기적 재접속 설정(재접속 탭에서 저장)
    // (앱으로서 설명) 거절 14 사진을 처리하는 외부 Python OCR 프로그램. 이 저장소 밖의 도구다. 마지막 인자로 사진 경로가 붙는다.
    std::vector<std::string> reason_command = {"/home/pi/stprocess/venv_new/bin/python", "/home/pi/stprocess/stprocess.py"};
    // 사진 후처리 다음에 결과.txt를 만드는 카페 공지글 수집 프로그램. 사진 경로는 붙이지 않는다.
    std::vector<std::string> notice_command = {"/home/pi/stprocess/venv_new/bin/python", "/home/pi/stprocess/stprocess.py"};
    double reason_timeout_s = 60;                     // 사진 후처리만 제한한다. 공지글 수집은 완료까지 기다린다
};

namespace storage_detail {

// kTraceQueue·kVideoQueue 는 진단·영상 기록 큐 크기입니다(Python BattleTrace 와 같다).
// 영상 기록은 20 FPS 로 들어와 더 크게 둔다. 디스크가 잠시 느려도 견딜 여유다.
inline constexpr std::size_t kTraceQueue = 64;
inline constexpr std::size_t kVideoQueue = 128;
// kSatietyPollS 는 포만감.json 변경을 확인하는 간격(초)입니다.
// 사용자가 실행 중에 파일을 고쳐도 1초 안에 반영되게 한다(Python 은 쓸 때마다 다시 읽었다).
// (개발지식을 위한 설명) inotify 같은 OS 알림 대신 mtime·크기를 주기적으로 비교하는 폴링(polling) 방식. 단순하고 이식성이 좋다.
inline constexpr double kSatietyPollS = 1.0;

// config_file_name 은 ConfigName 의 파일 이름입니다(SatietySequence 는 StoragePaths 가 정한다).
// Python 판과 같은 이름이라 기존 설정을 그대로 읽는다.
// (언어/문법 설명) const char* 반환: 문자열 리터럴(프로그램 내내 살아 있는 정적 저장소)의 주소를 돌려준다.
const char* config_file_name(msg::ConfigName name);

}  // namespace storage_detail

// StorageAdapter 는 파일 쓰기·읽기를 자기 스레드들에서 하고 결과를 버스 메시지로 돌려주는 외부 경계입니다.
// 스레드: 일반 I/O(설정·JSON 파일·application.log·포만감 감시), 전투 진단 기록, 영상 기록, 거절 사진 후처리.
// 거절 사진 후처리를 따로 두어 외부 프로세스가 늦어도 다른 저장이 멈추지 않게 한다(Python 은 판독 스레드가 무기한 멈췄다).
/*
 * (앱으로서 설명) App 이 가장 먼저 만드는 adapter 중 하나(다른 계층이 시작 로그를 남길 수 있게). 기동 순서:
 *   생성(구독·디렉터리·스레드) → App::start 가 ReloadConfigs 발행 → 설정을 읽어 각 계층에 ConfigLoaded 로 나눠 줌.
 *   종료 때 stop(): 진단 큐를 다 쓰고, 후처리 프로세스를 죽이고, 로그를 다 쓴 뒤 스레드를 join.
 * (개발지식을 위한 설명) handler(on_*)는 엔진 스레드에서 돈다. 그래서 trace_dirs_ 처럼 엔진 스레드만 쓰는 값은 락이 없고,
 *   작업 스레드와 공유하는 큐들만 mutex 로 지킨다.
 * (언어/문법 설명) on_reload(const msg::ReloadConfigs&) 처럼 매개변수 이름이 없는 것은 내용을 쓰지 않는다는 표시다.
 */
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
    void process_reason(msg::FrameReceived photo);
    void archive_frame(const msg::FrameReceived& frame);
    void finish_reason_commands(const std::string& path);
    struct CommandResult { bool ok = true; bool stopped = false; std::string error; };
    CommandResult run_command(std::vector<std::string> arguments, const std::string& log_prefix,
                              const std::string& error_prefix, double timeout_s);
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
    std::unique_ptr<storage_detail::TraceWriter> trace_;  // (언어/문법 설명) unique_ptr: 소멸 시 자동 delete. 복사 불가, 이동만 가능
    std::unique_ptr<storage_detail::TraceWriter> video_;

    // 거절 사진 후처리 스레드.
    std::mutex reason_mutex_;
    std::condition_variable reason_wake_;
    std::deque<std::function<void()>> reason_queue_;
    bool reason_closing_ = false;
    std::atomic<bool> stopping_{false};
    std::thread reason_thread_;
};

}  // namespace pi::adapters
