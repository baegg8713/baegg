// 노트북 화면 경로의 메시지입니다: 판단(decide) → 화면 adapter → 해석(interpret/vision) → 판단.
// 판독 결과를 이름 있는 struct 로 정해, 판단 계층이 튜플 위치 번호(latest[5] 같은)에 기대지 않게 합니다.
// 원본 Python: legacy/pi_app/frame_input.py, frame_analysis.py, battle_vision.py, screen.py, detect_gersang_minimap.py.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "messages/common.hpp"

namespace pi::msg {

// ReadingMode 는 프레임을 어떤 판독으로 해석할지입니다(Python FrameRequest.mode).
// 전투 단계마다 필요한 판독이 달라 판단 계층이 정하고, 해석 계층은 그대로 따른다.
enum class ReadingMode { None, Pattern, Camera, Retreat };

// FrameKey 는 프레임 요청이 어떤 상황에서 나왔는지 나타내는 값입니다(Python key 튜플).
// 판독 결과가 지금 전투의 것인지 판단 계층이 확인하는 데 쓴다. 값이 같으면 같은 요청 조건이다.
struct FrameKey {
    std::uint64_t capture_epoch = 0;   // 상태 계층의 캡처 세대(Python 의 CharacterState 객체 identity 대신)
    std::int64_t session = 0;
    int battle_number = 0;
    std::string stage;                 // 표시 단계 문구
    std::string video_mode;            // UI 영상 모드('자동'·'20 FPS'·'사진 한 장'·'무시')
    int shot = 0;                      // '사진 한 장' 요청 번호
    bool operator==(const FrameKey&) const = default;
};

// FramePolicy 는 판단 계층이 정한 지금의 프레임 요청 조건입니다(Python FrameInterpretation.configure).
// 화면 adapter 는 rate 로 요청 간격을, 해석 계층은 mode 로 판독 종류를 정한다.
// policy_id 는 조건이 바뀔 때만 오른다. 늦게 도착한 이전 조건의 프레임을 policy_id 로 버린다.
struct FramePolicy {
    std::uint64_t policy_id = 0;
    FrameKey key;
    int rate = 0;                        // FPS. 0=쉼, 1=한 장
    ReadingMode mode = ReadingMode::None;
    std::optional<std::int64_t> recording;  // 전투 불가 영상 기록 ID(time_ns). 있으면 노트북도 같은 프레임을 저장한다.
    double record_until_mono = 0;
};

// RequestReasonFrame 은 전투 거절 14 사진 한 장을 요청합니다(Python FrameInterpretation.request_reason).
// 다음 요청 하나를 이 사진으로 쓰고, 받은 사진은 저장 adapter 가 reason.png 로 저장한다.
struct RequestReasonFrame {};

// FrameTiming 은 프레임 한 장의 요청·수신·판독 시각 기록입니다(Python timing dict).
// 전투 진단(trace.jsonl)이 네트워크·판독 지연을 계산하고 노트북 쪽 기록과 대조하는 데 쓴다.
struct FrameTiming {
    std::int64_t frame_id = 0;        // Pi 가 받은 순번
    std::int64_t sequence = 0;        // 노트북이 붙인 프레임 번호(플래그 비트 제거)
    std::int64_t sender_ns = 0;       // 노트북 송신 시각
    std::int64_t bytes = 0;
    double expected_fps = 0;
    double scheduled_at = 0;          // mono
    double received_at = 0;           // mono
    std::int64_t request_wall_ns = 0;
    std::int64_t received_wall_ns = 0;
    double ready_at = 0;              // mono, 판독 끝
    std::int64_t analyzed_wall_ns = 0;
    std::string frame_request;        // 실제로 보낸 요청 바이트 "F" | "R" (거절 사진은 FrameReceived.reason 으로 구분)
};

// FrameReceived 는 화면 adapter 가 받은 JPEG 한 장입니다(Python ReceivedFrame).
// 해석 계층이 소켓을 모른 채 판독하게 하고, 저장 adapter 가 기록 프레임을 보관하게 합니다.
struct FrameReceived {
    std::uint64_t policy_id = 0;     // 요청할 때의 FramePolicy.policy_id
    std::uint64_t connection = 0;    // 노트북 연결 세대
    Bytes jpeg;                      // 없으면 null (창 없음/캡처 실패)
    bool game_visible = false;       // magic GSC1
    std::string detail;              // 'NONE'·'FAIL'·'거상 창 없음' 같은 상태 문구
    double requested_at = 0;         // mono
    FrameTiming timing;
    bool reason = false;             // RequestReasonFrame 에 대한 응답
    std::optional<std::int64_t> recording;  // 전투 불가 기록 구간이면 기록 ID
};

// FeedStatus 는 노트북 화면 연결 상태 문구입니다(Python snapshot()[0]).
// UI 표시와 전투 진단이 연결 상태를 남기는 데 쓴다.
struct FeedStatus {
    bool connected = false;
    std::string text;
    std::uint64_t connection = 0;   // 화면 adapter 의 연결 세대(연결·끊김마다 오른다). 이보다 작은 세대의 프레임은 끝난 연결의 것이다.
};

// PatternReading 은 전투 시작 배치 판독입니다(Python pattern 튜플).
// exception 이면 허용 배치가 아니다(text 가 '예외 패턴 · …' 사유, others·allies 는 비어 있다).
struct PatternReading {
    std::string text;                 // 표시 문구
    std::optional<int> me;            // 내 방향(3·6·9·12)
    std::vector<int> others;          // 상대 방향들
    std::vector<PointF> allies;       // 아군 점(minimap). exception 이면 비어 있다.
    bool exception = false;
};

// CameraReading 은 미니맵 판독입니다(Python camera 튜플 (center, groups)).
// center 는 흰 사각형(현재 시야) 중심, groups 는 방향별 부대 점이다. 키 0 은 방향을 정할 수 없는 점(Python None).
struct CameraReading {
    std::optional<PointF> center;              // minimap 좌표
    std::map<int, std::vector<PointF>> groups; // 방향(3·6·9·12, 0) → 점들(minimap)
};

// HealthBar 는 체력바 하나입니다(Python battle_vision.HealthBar).
// rect 는 frame 좌표(x, y, w, h), anchor 는 발밑 추정점(frame).
struct HealthBar {
    int x = 0, y = 0, w = 0, h = 0;
    PointF anchor;
};

// BattleScene 은 전투 화면 판독입니다(Python battle_vision.BattleScene).
// center_overlay 면 화면 중앙에 결과 배너 등이 있어 조준하지 않는다.
struct BattleScene {
    std::vector<HealthBar> bars;
    bool center_overlay = false;
};

// RetreatOverlay 는 퇴각 창 판독입니다(Python RETREAT_MENU / RETREAT_DIALOG / RETREAT_NO_OVERLAY).
enum class RetreatOverlay { Unknown, Menu, Dialog, NoOverlay };

// FrameReading 은 해석 계층이 프레임 한 장을 판독한 결과입니다(Python _latest 8튜플).
// 판단 계층은 policy_id·key 로 지금 요청의 결과인지 확인하고, 이름 있는 필드만 읽는다.
// pattern 은 두 프레임 연속 확인을 거친 값이다(확인 전이면 비어 있고 detail 에 ' · 다음 프레임 확인' 이 붙는다).
struct FrameReading {
    std::uint64_t policy_id = 0;
    FrameKey key;
    std::uint64_t connection = 0;
    Bytes jpeg;
    std::optional<PatternReading> pattern;
    std::string detail;                     // 판독 상태 문구(Python detail)
    std::optional<CameraReading> camera;
    std::optional<BattleScene> scene;
    RetreatOverlay retreat = RetreatOverlay::Unknown;  // mode=Retreat 일 때만 의미 있다
    std::optional<int> direction;           // 내 방향 판독
    double requested_at = 0;                // mono
    FrameTiming timing;
    bool analyzed = true;                   // false 면 판독 전에 더 새 프레임에 밀려 건너뛴 프레임(판독 필드 없음). 판단 계층은 버린다
};

// LatestPreview 는 UI 미리보기용 가장 최근 JPEG 입니다.
// UI 가 판독 결과와 상관없이 화면을 보여 주도록 화면 adapter 가 일정 간격으로 보낸다.
struct LatestPreview {
    Bytes jpeg;
    std::int64_t frame_id = 0;
};

// CursorCheckRequest 는 HID adapter 가 노트북의 실제 커서 위치 확인을 요청하는 메시지입니다.
// goto 뒤 클릭 전에 커서가 목표에 도착했는지 확인해야 하는데, 질의는 화면 adapter 의 TCP 연결로만 할 수 있어 버스로 넘깁니다.
struct CursorCheckRequest {
    std::int64_t sequence_id = 0;
    int step = 0;
    PointI target;          // desktop
    double deadline_mono = 0;
};

// CursorCheckResult 는 CursorCheckRequest 의 결과입니다.
struct CursorCheckResult {
    std::int64_t sequence_id = 0;
    int step = 0;
    bool confirmed = false;
    std::optional<PointI> actual;  // 노트북이 알려 준 실제 커서(desktop)
    std::string detail;            // 실패 사유
};

}  // namespace pi::msg
