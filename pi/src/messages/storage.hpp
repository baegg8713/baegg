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

// LogLine 은 사람이 읽는 로그 한 줄입니다.
// 저장 adapter 가 application.log 에, UI 가 로그 창에 쓴다. 어느 계층이든 보낼 수 있다.
struct LogLine {
    std::string text;
    std::string source;   // 보낸 계층·부품 이름(선택)
};

// ---------------------------------------------------------------- 설정 (시작 때 한 번 읽고, 판단이 바꾸면 저장)

// ConfigName 은 저장 adapter 가 관리하는 설정 파일입니다.
// Mapping=mapping.json, CornerRecords=corner_records.json, BattleInputs=battle_inputs.json,
// SequenceButtons=sequence_buttons.json, SatietySequence=pi/포만감.json(읽기 전용, 바뀌면 다시 읽음).
enum class ConfigName { Mapping, CornerRecords, BattleInputs, SequenceButtons, SatietySequence };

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
