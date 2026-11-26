// 화면(UI) ↔ 엔진 메시지입니다: UI 가 보내는 명령과, 판단 계층이 UI 에 보내는 표시용 요약.
// UI 가 판단·상태 객체를 직접 읽거나 고치지 않고(Python ui.py 가 decision.state.dead 를 뒤집던 것 등) 명령과 화면 모델만 주고받게 합니다.
// 명령마다 request_id 가 있고, 처리한 계층이 CommandReply 로 결과(실패 사유)를 돌려준다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "messages/common.hpp"

namespace pi::msg {

// CommandReply 는 UI 명령의 처리 결과입니다.
// Python 에서 ValueError 메시지로 오류 창을 띄우던 것을 대신한다. ok=false 면 error 를 사용자에게 보여 준다.
struct CommandReply {
    std::uint64_t request_id = 0;
    bool ok = true;
    std::string error;
    std::string message;   // 성공 때 보여 줄 문구(선택)
};

// ---------------------------------------------------------------- 캡처 adapter 가 처리

struct ListInterfaces { std::uint64_t request_id = 0; };
// InterfacesListed 는 캡처할 수 있는 네트워크 인터페이스 목록입니다.
struct InterfacesListed {
    std::vector<std::string> names;
    std::vector<std::string> descriptions;
    std::string error;
};
struct StartCapture {
    std::uint64_t request_id = 0;
    std::string interface_name;
    std::string server;    // 서버 IPv4(선택)
};
struct StopCapture { std::uint64_t request_id = 0; };
// SaveRecentPackets 는 최근 원본 TCP 패킷(최대 50개)을 pi/logs/packet_snapshots 에 저장합니다.
struct SaveRecentPackets { std::uint64_t request_id = 0; };

// ---------------------------------------------------------------- 판단 계층이 처리

struct StartHunting { std::uint64_t request_id = 0; int min_satiety = 0; };
struct StopInputs { std::uint64_t request_id = 0; };
struct CornerBegin { std::uint64_t request_id = 0; };
struct CornerFinish { std::uint64_t request_id = 0; };
struct CornerCancel { std::uint64_t request_id = 0; };
struct CornerApply { std::uint64_t request_id = 0; };
struct CornerDeleteRecord { std::uint64_t request_id = 0; int index = 0; };
struct CornerClearRecords { std::uint64_t request_id = 0; };
struct SetClickOffset { std::uint64_t request_id = 0; double offset = -80; };
struct ResetMapping { std::uint64_t request_id = 0; };
struct PreviewTarget { std::uint64_t request_id = 0; std::uint16_t entity_id = 0; };
// RunSequence 는 수동 시퀀스(시퀀스 탭·마우스 테스트) 실행입니다. steps 는 사용자 JSON 시퀀스.
struct RunSequence { std::uint64_t request_id = 0; Json steps; };
// SetVideoMode 는 영상 요청 모드입니다('자동'·'20 FPS'·'사진 한 장'·'무시'). shot 은 '사진 한 장' 을 누를 때마다 오른다.
struct SetVideoMode { std::uint64_t request_id = 0; std::string mode = "자동"; int shot = 0; };
// SaveBattleInputs 는 전투 입력 설정 저장입니다. 판단 계층이 검증한 뒤 저장 adapter 에 넘긴다.
struct SaveBattleInputs { std::uint64_t request_id = 0; Json data; };

// ---------------------------------------------------------------- 판단 계층 → UI 화면 모델

// EntityRow 는 객체 목록 한 행입니다(Python DecisionRuntime.entity_rows).
struct EntityRow {
    std::uint16_t id = 0;
    std::string category;
    std::string game_position;
    std::string delta;
    std::string screen;
    std::string age;
    std::string judgement;   // 클릭 후보 또는 제외 사유
};

// CornerRecordView 는 보정 기록 목록 한 행입니다.
struct CornerRecordView {
    std::string text;
};

// UiView 는 UI 가 그릴 엔진 상태 요약입니다. 판단 계층이 10Hz 로 보낸다.
// UI 는 이것만 보고 그리므로, 판단·상태 계층의 내부 구조가 바뀌어도 UI 를 고칠 필요가 없다.
struct UiView {
    // 상단 상태
    std::string stage;          // 표시 단계('전투 가능'·'전투'·…)
    std::string reason;         // 단계 설명
    std::string battle_detail;
    std::string rejection_tag;  // '[전투 거부(a,b)]' 또는 빈 값
    std::string feed_status;    // 노트북 화면 연결 문구
    int frame_rate = 0;         // 지금 요청 FPS
    bool capturing = false;
    std::string peer;
    std::string header;         // 내 ID·좌표·포만감·맵 요약

    // 자동 입력
    bool hunting = false;
    std::string hunting_reason;
    bool rejection_paused = false;
    bool input_running = false;

    // HID
    bool ble_running = false;
    bool ble_keyboard = false;
    bool ble_mouse = false;
    std::optional<int> io_cpu;

    // 보정
    bool corner_active = false;
    std::string corner_message;
    std::vector<CornerRecordView> corner_records;
    bool mapping_ready = false;
    std::string mapping_method;
    double click_offset = -80;

    std::vector<EntityRow> entities;
};

// BattleInputsView 는 전투 입력 설정의 현재 값입니다(편집기 표시용). 로드·저장 때마다 온다.
struct BattleInputsView {
    Json data;
};

}  // namespace pi::msg
