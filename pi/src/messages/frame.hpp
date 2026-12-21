/*
 * [파일 개요] src/messages/frame.hpp — 노트북 화면(영상) 경로의 메시지
 *
 * (앱으로서 설명)
 *   패킷만으로는 알 수 없는 전투 중 미니맵(부대 위치), 체력바, 퇴각 창은 노트북 화면을 보고 읽어야 한다.
 *   흐름: 판단(DecisionEngine/VideoPolicy)이 FramePolicy(몇 FPS, 어떤 판독)를 정함
 *         → 화면 adapter(ScreenAdapter)가 노트북 송신기에 'F' 요청을 보내 JPEG 를 받아 FrameReceived 로 publish
 *         → 영상 해석(FrameInterpreter)이 OpenCV 로 판독해 FrameReading publish
 *         → 판단 계층이 전투 시점 이동·조준·퇴각을 결정.
 *   그 밖에 HID 가 "커서가 목표 위치에 갔는지" 노트북에 물어볼 때도(CursorCheck*) 화면 연결을 빌려 쓴다.
 *
 * (개발지식을 위한 설명)
 *   - 늦게 도착한 결과 버리기: 네트워크·판독은 느리고 비동기라, 조건이 바뀐 뒤 옛 조건의 프레임이 도착할 수 있다.
 *     그래서 policy_id(조건 세대), connection(연결 세대), FrameKey(전투 식별) 를 함께 실어 받는 쪽이 비교해 버린다.
 *     "세대 번호(generation)" 는 비동기 시스템에서 오래된 응답을 거르는 흔한 기법이다.
 *   - 좌표계가 셋(desktop 1920×1080, frame 1280×720, minimap 219×110)이라 주석에 어느 좌표계인지 항상 적는다.
 *
 * (언어/문법 설명)
 *   enum class(범위 있는 열거형), std::optional, std::map, 기본 비교 연산자(= default)가 쓰인다.
 */
// 노트북 화면 경로의 메시지입니다: 판단(decide) → 화면 adapter → 해석(interpret/vision) → 판단.
// 판독 결과를 이름 있는 struct 로 정해, 판단 계층이 튜플 위치 번호(latest[5] 같은)에 기대지 않게 합니다.
// 원본 Python: legacy/pi_app/frame_input.py, frame_analysis.py, battle_vision.py, screen.py, detect_gersang_minimap.py.
#pragma once

#include <array>
#include <cstdint>
#include <map>  // (언어/문법 설명) std::map: 키 순으로 정렬된 트리 기반 맵.
#include <optional>
#include <string>
#include <vector>

#include "messages/common.hpp"

namespace pi::msg {

struct ToggleShuffle {};
struct ShuffleControl { std::int64_t round; bool start; };
struct ShuffleFinished { std::int64_t round; int answer; std::string error; };

/*
 * (앱으로서 설명)
 *   None=판독 안 함(사진만), Pattern=전투 시작 배치(내 부대·적 부대 방향) 읽기, Camera=미니맵+체력바(조준용),
 *   Retreat=미니맵+퇴각 창(Esc 메뉴·확인창) 읽기. 전투 단계에 따라 DecisionEngine 이 고른다(ARCHITECTURE §9.5).
 * (언어/문법 설명)
 *   enum class 는 값 이름이 바깥 범위로 새지 않고(ReadingMode::Camera 로만 씀) int 로 암시적 변환되지 않는다.
 */
// ReadingMode 는 프레임을 어떤 판독으로 해석할지입니다(Python FrameRequest.mode).
// 전투 단계마다 필요한 판독이 달라 판단 계층이 정하고, 해석 계층은 그대로 따른다.
enum class ReadingMode { None, Pattern, Camera, Retreat, Portraits };

/*
 * (앱으로서 설명) "어느 캡처의, 어느 세션의, 몇 번째 전투의, 어느 화면 단계에서" 요청한 프레임인지 나타내는 이름표.
 * (개발지식을 위한 설명) 여러 필드를 묶어 하나의 비교 가능한 키로 만든다. 값이 하나라도 다르면 다른 상황이다.
 */
// FrameKey 는 프레임 요청이 어떤 상황에서 나왔는지 나타내는 값입니다(Python key 튜플).
// 판독 결과가 지금 전투의 것인지 판단 계층이 확인하는 데 쓴다. 값이 같으면 같은 요청 조건이다.
struct FrameKey {
    std::uint64_t capture_epoch = 0;   // 상태 계층의 캡처 세대(Python 의 CharacterState 객체 identity 대신)
    std::int64_t session = 0;
    int battle_number = 0;
    std::string stage;                 // 표시 단계 문구
    std::string video_mode;            // UI 영상 모드('자동'·'20 FPS'·'사진 한 장'·'무시')
    int shot = 0;                      // '사진 한 장' 요청 번호
    bool operator==(const FrameKey&) const = default;  // (언어/문법 설명) C++20: 모든 멤버(문자열 포함)를 비교하는 == 를 자동 생성.
};

/*
 * (앱으로서 설명)
 *   DecisionEngine::advance_video 가 VideoPolicy 로 조건을 계산해, 바뀌었을 때만 publish 한다.
 *   ScreenAdapter 는 rate 로 요청 간격을, FrameInterpreter 는 mode 로 판독 종류를 정한다.
 *   recording 이 있으면 전투 불가 공지(0x30DE) 뒤 20초 동안 노트북에도 같은 프레임을 저장하게 한다('R' 요청).
 * (개발지식을 위한 설명)
 *   조건이 바뀔 때만 보내는 "변경 통지(edge-triggered)" 방식이라 버스 부하가 적다.
 */
// ColorDetectParams 는 색상 식별 모드의 판독 조건입니다(전투 설정 color 를 판독 단위로 옮긴 값).
// 판단 계층이 정한 설정을 FramePolicy 로 판독 스레드에 넘겨, 해석 계층이 설정 파일을 모른 채 같은 값으로 판독하게 한다.
// HSV 는 OpenCV 8비트 기준(H 0~179)이고 h_min > h_max 이면 179→0 으로 넘어가는 범위다. 크기·면적은 frame px 이다.
struct ColorDetectParams {
    int h_min = 140, h_max = 160, s_min = 150, s_max = 255, v_min = 130, v_max = 255;
    int open_px = 3;          // Opening 커널 한 변(작은 색 잡음 제거)
    int close_px = 5;         // Closing 커널 한 변(몬스터 안 구멍 메우기)
    int min_area = 50;        // 이보다 작은 연결 영역은 잡음으로 버린다(px²)
    int group_gap_px = 30;    // 외접 사각형 사이가 이 거리 이하인 영역을 같은 부대로 묶는다
    int density_px = 25;      // 밀도 중심을 찾는 정사각 창의 반경(창 한 변 = 2×반경+1)
    bool phase_correlation = true;  // 배경 이동량(Phase Correlation) 측정
    double min_response = 0.1;      // 위상 상관 응답이 이보다 낮은 구역은 이동량 표본에서 뺀다
    int motion_gap_ms = 500;        // 이동량을 이 시간(ms)보다 오래 계속 못 재면 누적을 끊는다(그 전까지는 실패 프레임만 건너뛴다)
    bool border_match = true;       // 흰 사각형을 못 찾을 때 고정 크기 테두리 매칭으로 시야 중심을 찾는다
    double border_min_score = 0.6;  // 테두리 매칭 결과를 믿는 최소 일치율
    bool operator==(const ColorDetectParams&) const = default;
};

// FramePolicy 는 판단 계층이 정한 지금의 프레임 요청 조건입니다(Python FrameInterpretation.configure).
// 화면 adapter 는 rate 로 요청 간격을, 해석 계층은 mode 로 판독 종류를 정한다.
// policy_id 는 조건이 바뀔 때만 오른다. 늦게 도착한 이전 조건의 프레임을 policy_id 로 버린다.
struct FramePolicy {
    std::uint64_t policy_id = 0;
    FrameKey key;
    int rate = 0;                        // FPS. 0=쉼, 1=한 장
    ReadingMode mode = ReadingMode::None;
    double hp_center_offset = 0;         // Camera 판독의 몬스터 중심 = HP바 아래 끝 + 이 거리(frame px, 설정 hp_offset_px 에서 바꾼 값)
    std::optional<ColorDetectParams> color;  // 있으면 Camera 판독이 체력바 대신 색상 검출·테두리 매칭을, Pattern·Camera 판독이 배경 이동량을 한다(색상 식별 모드)
    std::optional<std::int64_t> recording;  // 전투 불가 영상 기록 ID(time_ns). 있으면 노트북도 같은 프레임을 저장한다.
    double record_until_mono = 0;
};

// (앱으로서 설명) 서버가 전투 거절 코드 14 를 보냈을 때 DecisionEngine 이 publish. 그 순간의 화면을 증거로 남기려는 것이다.
// RequestReasonFrame 은 전투 거절 14 사진 한 장을 요청합니다(Python FrameInterpretation.request_reason).
// 다음 요청 하나를 이 사진으로 쓰고, 받은 사진은 저장 adapter 가 reason.png 로 저장한다.
struct RequestReasonFrame {};
struct RequestReconnectFrame { std::int64_t id; };

/*
 * (앱으로서 설명) 프레임 한 장이 "언제 요청 → 노트북이 언제 보냄 → Pi 가 언제 받음 → 언제 판독 끝" 이었는지의 기록.
 *   전투 진단 파일(logs/battle_diagnostics/.../trace.jsonl)에 남아 지연 원인을 분석하는 데 쓴다.
 * (개발지식을 위한 설명) 분산 시스템의 지연 분석에서는 각 구간의 타임스탬프를 남기는 것이 기본(tracing)이다.
 *   다른 기계(노트북)의 시각(sender_ns)과 Pi 의 시각은 시계가 다르므로 직접 빼면 오차가 있다는 점에 주의.
 */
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

/*
 * (앱으로서 설명)
 *   ScreenAdapter 의 리슨 스레드가 TCP 로 받은 JPEG 한 장. 받는 곳: FrameInterpreter(판독), StorageAdapter(거절 사진·영상 기록 저장).
 *   game_visible=false 면 노트북에서 거상 창을 찾지 못한 것(DNON/NONE/FAIL magic).
 * (개발지식을 위한 설명)
 *   adapter 는 "바이트 → 메시지" 변환만 하고 판독(의미 해석)은 interpret 계층이 한다. 관심사 분리(separation of concerns).
 */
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
    std::optional<std::int64_t> reconnect;
};

// (앱으로서 설명) 노트북 송신기가 연결됐는지/끊겼는지. UI 상단 상태 표시와 판단 계층의 진단에 쓴다. 바뀔 때만 publish.
// FeedStatus 는 노트북 화면 연결 상태 문구입니다(Python snapshot()[0]).
// UI 표시와 전투 진단이 연결 상태를 남기는 데 쓴다.
struct FeedStatus {
    bool connected = false;
    std::string text;
    std::uint64_t connection = 0;   // 화면 adapter 의 연결 세대(연결·끊김마다 오른다). 이보다 작은 세대의 프레임은 끝난 연결의 것이다.
};

/*
 * (앱으로서 설명)
 *   전투가 시작되면 미니맵에서 내 부대가 어느 방향(3·6·9·12시)에 있고 상대 부대는 어느 방향인지 읽는다.
 *   허용된 배치(상대 두 부대 등)가 아니면 exception=true 로 표시되고 판단 계층은 퇴각한다.
 * (언어/문법 설명) std::optional<int> me: 내 방향을 못 읽었으면 값이 비어 있다(me.has_value() == false).
 */
// PatternReading 은 전투 시작 배치 판독입니다(Python pattern 튜플).
// exception 이면 허용 배치가 아니다(text 가 '예외 패턴 · …' 사유, others·allies 는 비어 있다).
struct PatternReading {
    std::string text;                 // 표시 문구
    std::optional<int> me;            // 내 방향(3·6·9·12)
    std::vector<int> others;          // 상대 방향들
    std::vector<PointF> allies;       // 아군 점(minimap). exception 이면 비어 있다.
    bool exception = false;
};

/*
 * (앱으로서 설명) 전투 중 미니맵: 흰 사각형(지금 카메라가 보는 범위)의 중심과 부대 점들.
 *   BattleCamera 가 "목표 부대가 화면에 안 보이면 어느 화살표 키로 시점을 옮길지" 계산하는 데 쓴다.
 * (언어/문법 설명) std::map<int, std::vector<PointF>>: 방향 번호(int) → 그 방향 부대의 점 목록.
 */
// CameraReading 은 미니맵 판독입니다(Python camera 튜플 (center, groups)).
// center 는 흰 사각형(현재 시야) 중심, groups 는 방향별 부대 점이다. 키 0 은 방향을 정할 수 없는 점(Python None).
struct CameraReading {
    std::optional<PointF> center;              // minimap 좌표
    std::map<int, std::vector<PointF>> groups; // 방향(3·6·9·12, 0) → 점들(minimap)
    std::optional<PointF> border_center;       // 색상 식별 모드에서 center 가 없을 때 테두리 매칭으로 찾은 시야 중심(minimap)
    double border_score = 0;                   // border_center 의 네 변 평균 일치율(0~1)
};

// (앱으로서 설명) 전투 화면에 보이는 적 체력바 하나. anchor(몬스터 중심)를 기준으로 공격 클릭 위치를 정한다.
// HealthBar 는 체력바 하나입니다(Python battle_vision.HealthBar).
// rect 는 frame 좌표(x, y, w, h), anchor 는 몬스터 중심(frame): x 는 바 가운데, y 는 바 아래 끝 + 설정 거리(hp_offset_px).
struct HealthBar {
    int x = 0, y = 0, w = 0, h = 0;  // (언어/문법 설명) 한 선언에 같은 타입 변수 여러 개를 각각 초기화.
    PointF anchor;
};

// BattleScene 은 전투 화면 판독입니다(Python battle_vision.BattleScene).
// center_overlay 면 화면 중앙에 결과 배너 등이 있어 조준하지 않는다.
struct BattleScene {
    std::vector<HealthBar> bars;
    bool center_overlay = false;
};

// ColorCluster 는 색상 마스크에서 같은 부대로 묶인 영역 하나입니다(frame px).
// 단색 스킨 몬스터가 겹쳐 개별 몬스터를 나눌 수 없어, 부대 단위로 묶은 뒤 밀집한 곳의 중심을 조준 기준으로 쓴다.
struct ColorCluster {
    PointF center;             // 밀도 중심: 가장 밀집한 창 안의 픽셀 무게중심(조준 기준)
    PointF centroid;           // 묶음 전체 픽셀의 무게중심(진단용)
    int x = 0, y = 0, w = 0, h = 0;  // 외접 사각형
    int pixels = 0;            // 색 픽셀 수
    bool edge = false;         // 전투 화면 가장자리에 닿아 잘렸을 수 있음
};

// ColorScene 은 색상 식별 모드의 전투 화면 판독입니다.
// center_overlay 면 화면 중앙에 결과 배너 등이 있어 조준하지 않는다(체력바 판독과 같은 기준).
struct ColorScene {
    std::vector<ColorCluster> clusters;  // 픽셀 수가 많은 순
    int pixels = 0;                      // 잡음 제거 뒤 전체 색 픽셀 수
    bool center_overlay = false;
};

// CameraMotion 은 한 전투 동안 판독한 프레임들의 배경 이동량으로 누적한 카메라 이동입니다(frame px).
// 미니맵 흰 사각형을 못 찾아도 마지막으로 확인한 시야 중심에서 얼마나 움직였는지 알기 위해 둔다.
// 이동을 못 잰 프레임은 건너뛰고 마지막으로 잰 프레임과 비교하며, 허용 시간(motion_gap_ms)을 넘게 못 재면 epoch 가 올라간다.
// 판단 계층은 epoch 가 같은 값끼리만 뺀다.
struct CameraMotion {
    PointF offset;              // 조건 시작 뒤 카메라가 움직인 누적량(오른쪽·아래가 +, frame px)
    PointF step;                // 직전 판독 프레임 대비 이동량(진단용)
    std::uint64_t epoch = 0;    // 누적이 끊길 때마다 오르는 번호
    double response = 0;        // 채택한 구역들의 평균 위상 상관 응답(0~1)
    bool measured = false;      // 이번 프레임에서 마지막으로 잰 프레임과의 이동을 쟀는지(첫 프레임·실패면 false, 실패해도 누적은 유지될 수 있다)
    bool current = false;       // offset 이 이 프레임 시점의 누적인지(쟀거나 새로 시작한 프레임). 건너뛴 프레임은 마지막으로 잰 시점의 값이라 false
};

// (앱으로서 설명) 퇴각 절차(Esc → 메뉴 → 확인창 → Enter) 중 지금 화면에 무엇이 떠 있는지. 단계마다 화면으로 확인하고 진행한다.
// RetreatOverlay 는 퇴각 창 판독입니다(Python RETREAT_MENU / RETREAT_DIALOG / RETREAT_NO_OVERLAY).
enum class RetreatOverlay { Unknown, Menu, Dialog, NoOverlay };

// kPortraitSlots 는 일반 필드 왼쪽 위에 세로로 그려지는 초상화 칸 수입니다.
// 거상 부대가 본캐 1 + 용병 11 까지라 12칸을 고정 위치로 본다.
inline constexpr int kPortraitSlots = 12;

// 활성 패널에서 측정한 12칸 얼굴 내부의 평균 밝기 (0..255).
struct PortraitReading {
    std::array<double, kPortraitSlots> brightness{};
};

/*
 * (앱으로서 설명)
 *   FrameInterpreter(판독 스레드)가 만든 결과. DecisionEngine::on_frame_reading 이 받아 최신 판독(latest_)으로 두고,
 *   전투 중이면 BattleCamera 에 넘겨 다음 입력을 정한다. mode 에 따라 채워지는 필드가 다르다
 *   (Pattern → pattern, Camera → camera·scene, Retreat → camera·retreat).
 * (개발지식을 위한 설명)
 *   pattern 은 "두 프레임 연속 같은 결과" 일 때만 채운다(디바운싱, 잡음 하나로 잘못 확정하지 않게).
 *   analyzed=false 는 판독 스레드가 밀려 최신 프레임으로 교체된 프레임이라는 뜻 — 백프레셔 대신 "최신 것만 유지(latest-wins)" 전략.
 */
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
    std::optional<PortraitReading> portraits;
    std::optional<ColorScene> color;        // 색상 식별 모드의 Camera 판독일 때만 있다(scene 대신)
    std::optional<CameraMotion> motion;     // 색상 식별 모드에서 배경 이동량을 켰을 때만 있다(Pattern·Camera 판독)
    bool analyzed = true;                   // false 면 판독 전에 더 새 프레임에 밀려 건너뛴 프레임(판독 필드 없음). 판단 계층은 버린다
};

// (앱으로서 설명) UI 의 화면 미리보기 창용. 화면 adapter 가 최대 10Hz 로 보내고 UI 만 받는다(판단과 무관).
// LatestPreview 는 UI 미리보기용 가장 최근 JPEG 입니다.
// UI 가 판독 결과와 상관없이 화면을 보여 주도록 화면 adapter 가 일정 간격으로 보낸다.
struct LatestPreview {
    Bytes jpeg;
    std::int64_t frame_id = 0;
};

/*
 * (앱으로서 설명)
 *   HID 실행 스레드(HidWorker)가 시퀀스의 goto(마우스 이동) 뒤 첫 클릭 전에 publish. ScreenAdapter 가 노트북에 'X' 로
 *   실제 커서 위치를 물어 ±3px 안이면 confirmed 로 답한다(CursorCheckResult). 커서가 안 갔는데 클릭하는 사고를 막는다.
 * (개발지식을 위한 설명)
 *   HID adapter 와 화면 adapter 는 서로를 include 할 수 없으므로(계층 규칙) 버스 메시지로 요청/응답을 주고받는다.
 *   sequence_id·step 으로 요청과 응답을 짝짓고, deadline_mono 로 응답을 무한정 기다리지 않는다(타임아웃).
 */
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
