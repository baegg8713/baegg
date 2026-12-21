/*
 * [파일 개요] src/messages/ui.hpp — 화면(UI) ↔ 엔진 메시지
 *
 * (앱으로서 설명)
 *   UI(Dear ImGui 창, src/ui/)의 버튼은 모두 여기 정의된 "명령 메시지" 로 바뀌어 버스로 간다.
 *   예: "캡처 시작" → StartCapture(CaptureAdapter 가 처리), "자동 우클릭 켜기" → StartHunting(DecisionEngine 이 처리),
 *   "시퀀스 실행" → RunSequence. 처리한 계층은 CommandReply 로 성공/실패를 돌려준다.
 *   반대로 DecisionEngine 은 10Hz 로 UiView(화면에 그릴 요약)를 보내고, UI 는 그것만 보고 그린다.
 *
 * (개발지식을 위한 설명)
 *   - 명령(Command)과 조회 모델(View)을 분리하는 CQRS 비슷한 구조. UI 는 엔진 객체를 직접 건드리지 않는다.
 *   - "뷰 모델(view model)" 패턴: UiView 는 이미 표시용 문자열로 가공된 값이라 UI 코드는 그리기만 한다.
 *   - request_id 로 비동기 요청/응답을 짝짓는다. UI 의 id 는 0x5549…('UI') 부터 시작해 다른 출처와 구분된다.
 *
 * (언어/문법 설명) 한 줄 struct 여러 개, 문자열 기본값(std::string mode = "자동"), std::optional, std::vector 가 쓰인다.
 */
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

// (앱으로서 설명) Python 판에서 예외 메시지로 오류 창을 띄우던 것을 대신한다. UI 는 request_id 로 자기 명령의 답을 찾아 표시한다.
// CommandReply 는 UI 명령의 처리 결과입니다.
// Python 에서 ValueError 메시지로 오류 창을 띄우던 것을 대신한다. ok=false 면 error 를 사용자에게 보여 준다.
struct CommandReply {
    std::uint64_t request_id = 0;
    bool ok = true;
    std::string error;
    std::string message;   // 성공 때 보여 줄 문구(선택)
};

// ---------------------------------------------------------------- 캡처 adapter 가 처리

// (앱으로서 설명) 아래는 연결 탭의 버튼들: 인터페이스 목록 조회, 캡처 시작/중지, 최근 패킷 저장(진단용).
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

/*
 * (앱으로서 설명) 아래는 DecisionEngine 이 처리하는 명령들.
 *   StartHunting/StopInputs: 자동 우클릭 사냥 켜기 / 모든 입력 중지.
 *   Corner*: 화면 좌표 보정(게임 좌표 → 노트북 화면 픽셀 변환식을 사용자가 좌상단 (240,0)을 우클릭해 기록·적용).
 *   SetClickOffset: 클릭 Y 보정(px), ResetMapping: 보정 초기화, PreviewTarget: 특정 몬스터 위치로 마우스 이동 시험.
 * (언어/문법 설명) double offset = -80 처럼 멤버 기본값으로 UI 가 값을 안 채워도 합리적인 기본이 들어간다.
 */
struct StartHunting { std::uint64_t request_id = 0; int min_satiety = 0; };
struct StopInputs { std::uint64_t request_id = 0; };
struct TestRejection14 { std::uint64_t request_id = 0; };
struct RejectionAlarm { std::string text; };
struct PanelLog { std::string text; };
struct BattleCounted { bool normal; double ended_at; };
struct MobileCommand {
    enum class Action { Begin, End, Sequence, HuntOn, HuntOff, Reconnect };
    std::uint64_t request_id;
    Action action;
    Json steps;
    bool quiet = false;  // Sequence 를 '시퀀스 실행 시작' 로그 없이 실행한다(조이스틱 이동처럼 초당 여러 번 오는 입력)
};
// kInputBusyError 는 다른 입력이 HID 를 쓰고 있어 수동 시퀀스를 거절할 때의 CommandReply 오류 문구입니다.
// 휴대폰 패널이 이 거절만 골라 잠시 뒤 다시 보내야 해서(조이스틱·가상 키보드의 연속 입력) 문구를 한 곳에 둔다.
inline constexpr const char* kInputBusyError = "다른 시퀀스 실행 중입니다.";
struct MobileViewing {};
// MobilePanelStatus 는 휴대폰 원격 패널의 연결 정보입니다(app 이 시작할 때, 패널이 휴대폰 접속을 받을 때 보낸다).
// 휴대폰에서 열 주소·접속 키·알림 방식을 Pi 화면 '휴대폰' 탭에서 바로 보게 해, 설치 때 출력을 놓쳐도 다시 찾을 수 있게 한다.
struct MobilePanelStatus {
    bool running = false;
    std::string problem;      // 꺼져 있거나 시작에 실패한 이유와 할 일(running=false 일 때)
    std::string address;      // 휴대폰 Chrome 에서 열 주소
    std::string access_key;   // 접속 키. Pi 화면에만 보이고 로그에는 남기지 않는다
    std::string notify;       // 알림 방식 문구('앱 푸시(Web Push)'·'ntfy · 주제 …'·'끔')
    std::string last_access;  // 최근 휴대폰 접속 시각(HH:MM:SS, 없으면 빈 값)
};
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
// SaveCameraProfile 은 전투 탭에서 고친 패턴별 이동 시간 표 한 칸(내 방향·대상 방향·순번 0~2)의 저장입니다.
// 학습 전에도 사용자가 맞춘 시간으로 첫 이동을 보내게 하려고, 판단 계층이 표에 반영하고 파일로 저장한다.
struct SaveCameraProfile {
    std::uint64_t request_id = 0;
    int me = 0, target = 0, order = 0;
    std::string h_arrow;   // 'left'·'right' 또는 빈 문자열(가로 이동 없음)
    long long h_ms = 0;
    std::string v_arrow;   // 'up'·'down' 또는 빈 문자열
    long long v_ms = 0;
};
// ResetCameraProfiles 는 이동 시간 표 초기화입니다(all 이면 전체, 아니면 한 칸).
// 사냥터가 바뀌어 배운 시간이 맞지 않을 때 다시 배우게 한다.
struct ResetCameraProfiles {
    std::uint64_t request_id = 0;
    bool all = true;
    int me = 0, target = 0, order = 0;
};
// SaveInputSettings 는 입력 설정(우선순위·편집 가능한 시퀀스) 저장입니다. 판단 계층이 검사한 뒤 저장하고 바로 적용한다.
// satiety 가 null 이 아니면 포만감.json 도 그 시퀀스로 바꾼다(입력 설정 탭에서 함께 고치므로).
struct SaveInputSettings { std::uint64_t request_id = 0; Json data; Json satiety; };
// SaveReconnectSettings 는 재접속 설정 저장입니다(common::ReconnectSettings::to_json 모양). 판단 계층이 검사한 뒤 저장하고 바로 적용한다.
struct SaveReconnectSettings { std::uint64_t request_id = 0; Json data; };

// ---------------------------------------------------------------- 판단 계층 → UI 화면 모델

// (앱으로서 설명) UI 의 "객체" 표에 한 줄로 표시되는 몬스터/유저. judgement 열에 "클릭 후보" 또는 제외 사유(교전 중, 좌표 없음 등)가 나온다.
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

/*
 * (앱으로서 설명) UI 의 거의 모든 표시(상단 단계, 자동 입력 상태, BLE 연결 상태, 보정 상태, 객체 표)가 이 struct 하나에서 온다.
 * (개발지식을 위한 설명) 10Hz 로 통째로 보내는 "상태 전체 전송" 방식은 단순하고, 메시지를 놓쳐도 다음 것으로 회복된다.
 */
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
    bool hunting_paused = false;
    bool mobile_manual = false;
    std::string hunting_reason;
    bool rejection_paused = false;
    bool input_running = false;
    std::string reconnect;      // 재접속 상태('꺼짐'·'다음 재접속까지 12분'·'진행 중 · 사진 전 대기' 등)
    int min_satiety = 0;        // 자동 우클릭 최소 포만감(0=검사 끔). 휴대폰 설정이 지금 값을 보이게 한다
    bool dead = false;          // 사람이 표시한 본캐 사망
    bool checking_whisper = false;  // 사람이 표시한 귓속말 확인 중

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
// CameraProfilesView 는 패턴별 이동 시간 표의 현재 값입니다(camera_profiles.json 과 같은 형식). 로드·학습·저장 때마다 온다.
// 전투 탭이 학습된 시간과 성공률을 보여 주고 고칠 수 있게 한다.
struct CameraProfilesView {
    Json data;
};

struct BattleInputsView {
    Json data;
};

// ReconnectSettingsView 는 재접속 탭이 보일 현재 설정입니다. 로드·저장 때마다 온다.
// settings 는 ReconnectSettings::to_json 모양이다(파일이 없으면 꺼진 기본값).
struct ReconnectSettingsView {
    Json settings;
};

// InputSettingsView 는 입력 설정 탭이 보일 현재 값입니다. 로드·저장 때마다 온다.
// settings 는 InputSettings::to_json 모양, satiety 는 포만감.json 시퀀스(없으면 null),
// reconnect_paths 는 재접속 시퀀스 1·2 파일 경로(재접속을 설정하지 않았으면 비어 있다)다.
struct InputSettingsView {
    Json settings;
    Json satiety;
    std::vector<std::string> reconnect_paths;
};

}  // namespace pi::msg
