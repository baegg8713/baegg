/*
 * [파일 개요] src/messages/storage.hpp — 파일·로그·진단 기록 메시지 (StorageAdapter 가 처리)
 *
 * (앱으로서 설명)
 *   앱이 디스크에 남기는 모든 것(설정 json, application.log, 전투 진단 trace.jsonl + JPEG, 시퀀스 편집기 파일)은
 *   StorageAdapter(src/adapters/storage/)의 작업 스레드만 쓴다. 다른 계층은 이 메시지들을 publish 해서 부탁만 한다.
 *   - LogLine: 사람이 읽는 로그 → application.log 와 UI 로그 창.
 *   - ConfigLoaded/SaveConfig: 화면 좌표 보정(mapping.json), 보정 기록, 전투 입력 설정, 시퀀스 버튼, 포만감.json.
 *   - Trace*: 전투 하나마다 logs/battle_diagnostics/<전투>/ 폴더에 판단 기록을 남긴다(나중에 원인 분석).
 *
 * (개발지식을 위한 설명)
 *   - I/O 를 경계(adapter)로 몰아내는 "헥사고날/포트-어댑터" 사고방식. 판단 계층은 디스크 없이 메시지만으로 테스트된다.
 *   - 느린 디스크 쓰기를 엔진 스레드에서 하지 않아 10ms Tick 이 밀리지 않는다.
 *   - 원자적 저장(임시 파일 → rename): 쓰는 도중 전원이 꺼져도 반쯤 쓴 설정 파일이 남지 않는다.
 *   - 요청/응답을 request_id 로 짝짓는다(0 이면 답장 불필요).
 *
 * (언어/문법 설명) 단순 값 struct 들뿐이다. Json 은 messages/common.hpp 의 nlohmann::json 별칭.
 */
// 파일·로그·외부 프로세스(저장 adapter) 경로의 메시지입니다.
// 판단 계층이 파일을 직접 읽고 쓰지 않게 해(Python decision.py 의 save/load/subprocess), 판단을 디스크 없이 테스트하게 합니다.
// 설정 파일 형식은 Python 판과 같다(~/.config/pi-packet/*.json). 기존 설정을 그대로 읽는다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "messages/common.hpp"

namespace pi::msg {

// ---------------------------------------------------------------- 로그

// (앱으로서 설명) 예: bus.publish(msg::LogLine{"캡처 시작", "capture"}); 처럼 어느 스레드에서든 보낸다. UI 없는 빌드에서는 App 이 stdout 에 찍는다.
// LogLine 은 사람이 읽는 로그 한 줄입니다.
// 저장 adapter 가 application.log 에, UI 가 로그 창에 쓴다. 어느 계층이든 보낼 수 있다.
struct LogLine {
    std::string text;
    std::string source;   // 보낸 계층·부품 이름(선택)
};

// ReasonFrameProcessed 는 거절 14 사진 저장, 사진 후처리, 공지글 수집이 모두 끝났음을 판단 계층에 알립니다.
// ok=false 면 필수 단계가 실패한 것이고, ok=true인데 error가 있으면 사진 후처리만 실패했지만 공지글은 준비된 것이다.
struct NoticeClassified { bool shuffle; };

struct ReasonFrameProcessed {
    bool ok = false;
    std::string error;
    bool start_shuffle = false;
    std::int64_t recording_id = 0;
};

struct HuntingSessionEnded {
    double start_wall, end_wall;
    int normal, abnormal;
};

struct ReconnectScriptFinished { std::int64_t id; bool ok; };
struct ProcessReconnectFrame { std::int64_t id; Bytes jpeg; std::vector<std::string> command; };

// ---------------------------------------------------------------- 설정 (시작 때 한 번 읽고, 판단이 바꾸면 저장)

// (앱으로서 설명) 설정 파일의 종류. 실제 파일 이름 대응은 storage adapter 의 config_file_name 에 한 곳만 있다.
// ConfigName 은 저장 adapter 가 관리하는 설정 파일입니다.
// Mapping=mapping.json, CornerRecords=corner_records.json, BattleInputs=battle_inputs.json,
// SequenceButtons=sequence_buttons.json, SatietySequence=pi/포만감.json(입력 설정 탭에서 저장, 밖에서 바뀌어도 다시 읽음), InputSettings=input_settings.json, Reconnect=pi/reconnect.json(재접속 탭에서 저장),
// MobileSlots=mobile_slots.json(휴대폰 패널 1~5번 버튼 배정, 휴대폰 탭과 휴대폰 패널이 저장),
// CameraProfiles=camera_profiles.json(색상 식별 모드의 패턴별 이동 시간 표, 판단 계층이 학습·화면 수정 때 저장).
enum class ConfigName { Mapping, CornerRecords, BattleInputs, SequenceButtons, SatietySequence, InputSettings, Reconnect, MobileSlots, CameraProfiles };

// (앱으로서 설명) App::start 가 ReloadConfigs 를 보내면 StorageAdapter 가 각 파일을 읽어 ConfigLoaded 로 뿌리고,
// (앱으로서 설명) DecisionEngine·UI 가 받아 자기 기본값을 저장된 값으로 바꾼다. 포만감.json 은 1초마다 바뀌었는지 감시해 다시 보낸다.
// ConfigLoaded 는 설정 파일 내용을 알립니다(시작할 때, 그리고 파일이 바뀌어 다시 읽었을 때).
// 파일이 없으면 exists=false, 읽기 실패면 error 가 있고 data 는 null 이다. 받는 쪽이 기본값을 정한다.
struct ConfigLoaded {
    ConfigName name = ConfigName::Mapping;
    bool exists = false;
    Json data;
    std::string error;
};

// SaveConfig 는 설정 파일을 원자적으로(임시 파일 → rename) 저장합니다.
// data 가 null 이면 파일을 지운다(Python reset_mapping 의 unlink).
struct SaveConfig {
    ConfigName name = ConfigName::Mapping;
    Json data;
    std::uint64_t request_id = 0;   // 0 이 아니면 ConfigSaved 로 결과를 알린다
};

// ConfigSaved 는 SaveConfig 결과입니다.
// SequenceButtons·MobileSlots 는 저장에 성공하면 저장 adapter 가 ConfigLoaded 도 다시 보낸다.
// 두 파일은 UI 와 휴대폰 패널이 함께 보므로, 한쪽이 저장한 내용을 다른 쪽이 재시작 없이 받게 하려는 것이다.
struct ConfigSaved {
    ConfigName name = ConfigName::Mapping;
    std::uint64_t request_id = 0;
    bool ok = false;
    std::string error;
};

// ReloadConfigs 는 모든 설정을 다시 읽어 ConfigLoaded 로 보내라는 요청입니다.
// 조립이 끝난 뒤 한 번 보내 각 계층이 초기값을 받게 한다.
struct ReloadConfigs {};

// ---------------------------------------------------------------- 임의 JSON 파일 (시퀀스 편집기 열기·저장)

// (앱으로서 설명) 아래 네 struct 는 UI 의 시퀀스 편집기가 임의 경로의 JSON 시퀀스를 열고(Read→Read 결과) 저장(Write→Written)할 때 쓴다.
// (개발지식을 위한 설명) UI 스레드가 파일 I/O 로 멈추지 않도록 저장 adapter 에 맡기고 결과를 비동기로 받는다.
struct ReadJsonFile {
    std::uint64_t request_id = 0;
    std::string path;
};
struct JsonFileRead {
    std::uint64_t request_id = 0;
    std::string path;
    bool ok = false;
    Json data;
    std::string error;
};
struct WriteJsonFile {
    std::uint64_t request_id = 0;
    std::string path;
    Json data;
};
struct JsonFileWritten {
    std::uint64_t request_id = 0;
    std::string path;
    bool ok = false;
    std::string error;
};

// ---------------------------------------------------------------- 전투 진단 기록 (pi/logs/battle_diagnostics)

// (개발지식을 위한 설명) 진단 기록은 "관측 가능성(observability)" 장치다. 실제 게임에서 왜 그런 입력을 했는지 나중에 재구성할 수 있게 한다.
// TraceOpen 은 전투 하나의 진단 폴더를 엽니다(Python BattleTrace.new_battle).
// trace_id 는 판단 계층이 정하는 번호이고, 이후 TraceEvent 가 같은 id 로 그 폴더에 쓴다.
struct TraceOpen {
    std::uint64_t trace_id = 0;
    int battle_number = 0;
};

// TraceOpened 는 열린 폴더 경로를 알립니다(로그 표시용).
struct TraceOpened {
    std::uint64_t trace_id = 0;
    std::string path;
};

// (개발지식을 위한 설명) 큐가 차면 기다리지 않고 버린다(load shedding). 진단 때문에 엔진이 느려지면 본말전도이기 때문이다.
// TraceEvent 는 trace.jsonl 한 줄(+ 선택 JPEG)입니다(Python BattleTrace.record).
// 쓰기는 저장 adapter 의 작업 스레드가 하고, 밀리면 버리고 dropped 를 센다.
struct TraceEvent {
    std::uint64_t trace_id = 0;
    std::string event;   // 'start'·'frame'·'input'·'input_result'·'watchdog'·'end' …
    Json fields = Json::object();
    Bytes image;         // 있으면 JPEG 로 저장(폴더당 240장까지)
};

// TraceClose 는 진단 폴더를 닫습니다. 이후 같은 trace_id 의 TraceEvent 는 버린다.
struct TraceClose {
    std::uint64_t trace_id = 0;
};

// TraceStats 는 진단 기록기 상태입니다(버린 개수). 'end' 기록에 dropped 를 넣는 데 쓴다.
struct TraceStats {
    std::uint64_t dropped = 0;
};

}  // namespace pi::msg
