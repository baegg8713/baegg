// 노트북 화면 JPEG 한 장을 판독 모드에 맞게 해석하는 순수 함수입니다(배치·미니맵 시야·체력바·퇴각 창).
// 한 프레임을 전투 단계(배치 읽기·전투 중 추적·퇴각)마다 다른 비용으로 보려고 모드로 나눈다(전투 중엔 10 FPS 로 불린다).
// 원본: legacy/pi_app/frame_analysis.py. 좌표는 모두 1280×720 frame 픽셀이고 미니맵 값은 ROI 좌표다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "messages/frame.hpp"

namespace pi::interpret::vision {

// kRetreatMenu·kRetreatDialog·kRetreatNoOverlay 는 퇴각 판독 결과 문구입니다(FrameReading.detail 에 실린다).
// 판단 계층과 진단 기록이 Python 과 같은 문구를 보게 하려고 그대로 둔다. 판단은 enum(msg::RetreatOverlay)으로 비교한다.
inline constexpr const char* kRetreatMenu = "퇴각 시스템 메뉴 확인";
inline constexpr const char* kRetreatDialog = "퇴각 확인창 확인";
inline constexpr const char* kRetreatNoOverlay = "퇴각 메뉴·확인창 미검출";

// kResolutionReason 은 프레임이 1280×720 이 아닐 때(디코드 실패 포함)의 사유 문구입니다.
// 모든 ROI 좌표가 1280×720 기준이라 다른 해상도는 판독하지 않고 이 문구만 남긴다(Python 과 같은 문구).
inline constexpr const char* kResolutionReason = "입력 이미지 해상도가 1280x720이 아님";

// FrameAnalysis 는 프레임 한 장의 판독 결과입니다(Python classify_battle_frame 의 5튜플 + 퇴각 판독).
// pattern 은 정상 배치일 때만 있다(두 프레임 확인 전 값). 예외 배치는 detail 이 '예외 패턴 · …' 이고 direction 이 있다.
struct FrameAnalysis {
    std::optional<msg::PatternReading> pattern;
    std::string detail;
    std::optional<int> direction;
    std::optional<msg::CameraReading> camera;
    std::optional<msg::BattleScene> scene;
    msg::RetreatOverlay retreat = msg::RetreatOverlay::Unknown;
};

// classify_battle_frame 은 JPEG 를 디코드해 mode 에 맞는 판독을 합니다.
// mode: Pattern(시작 배치), Camera(미니맵 추적 + 체력바), Retreat(미니맵 + 퇴각 창). None 이면 Pattern 처럼 다룬다(Python 기본값 'pattern').
FrameAnalysis classify_battle_frame(const std::vector<std::uint8_t>& jpeg, msg::ReadingMode mode);

// classify_decoded 는 이미 디코드한 BGR 프레임으로 classify_battle_frame 과 같은 판독을 합니다.
// 골든 테스트와 성능 측정이 디코드 시간을 따로 보게 하려고 나눈다.
FrameAnalysis classify_decoded(const cv::Mat& frame, msg::ReadingMode mode);

// detect_retreat_overlay 는 화면 중앙에 뜬 게임 대화상자 테두리로 퇴각 메뉴·확인창을 구분합니다.
// 색·글자는 테마와 JPEG 손실에 흔들려, 위치가 고정된 테두리 선의 밝기 변화(경계 대비)만 본다. 결과는 Menu·Dialog·NoOverlay.
msg::RetreatOverlay detect_retreat_overlay(const cv::Mat& frame);

// retreat_text 는 퇴각 판독 결과의 문구(kRetreat*)입니다. Unknown 이면 빈 문자열.
// FrameReading.detail 에 Python 과 같은 문구를 싣는 데 쓴다.
std::string retreat_text(msg::RetreatOverlay overlay);

}  // namespace pi::interpret::vision
