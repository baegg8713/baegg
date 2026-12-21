/*
 * [파일 개요] src/interpret/vision/frame_analysis.hpp
 * (앱으로서 설명) 화면 판독의 "입구" 함수들입니다. 판독 스레드(FrameInterpreter)는 JPEG 한 장과 판독 모드를 넘겨
 *   classify_battle_frame 을 부르고, 결과 FrameAnalysis 를 msg::FrameReading 으로 바꿔 버스에 냅니다.
 *   모드는 판단 계층의 VideoPolicy 가 정합니다(ARCHITECTURE §9.5):
 *     - Pattern: 전투 진입 직후 미니맵에서 "내 부대 방향 + 상대 두 부대 방향" 배치를 읽는다.
 *     - Camera : 전투 중 미니맵 시야(흰 사각형)·부대 점 추적 + 전투 화면 체력바.
 *     - Retreat: 퇴각 중 Esc 메뉴·확인창이 떴는지.
 * (개발지식을 위한 설명) 비용이 다른 판독을 "모드" 로 나눠 필요한 것만 계산합니다. 전투 중엔 초당 10장이 들어오므로
 *   한 장당 처리 시간이 곧 반응 속도입니다. 또 판독은 순수 함수라 결과를 Python 골든과 비교 테스트합니다.
 * (언어/문법 설명) std::optional<T> 는 "값이 있을 수도 없을 수도" 를 표현하는 C++17 타입입니다(Python 의 None 대용).
 */
// 노트북 화면 JPEG 한 장을 판독 모드에 맞게 해석하는 순수 함수입니다(배치·미니맵 시야·체력바·퇴각 창).
// 한 프레임을 전투 단계(배치 읽기·전투 중 추적·퇴각)마다 다른 비용으로 보려고 모드로 나눈다(전투 중엔 10 FPS 로 불린다).
// 원본: legacy/pi_app/frame_analysis.py. 좌표는 모두 1280×720 frame 픽셀이고 미니맵 값은 ROI 좌표다.
#pragma once

#include <cstdint>
#include <optional>  // (언어/문법 설명) std::optional
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "common/screen_geometry.hpp"
#include "messages/frame.hpp"

namespace pi::interpret::vision {

// kRetreatMenu·kRetreatDialog·kRetreatNoOverlay 는 퇴각 판독 결과 문구입니다(FrameReading.detail 에 실린다).
// 판단 계층과 진단 기록이 Python 과 같은 문구를 보게 하려고 그대로 둔다. 판단은 enum(msg::RetreatOverlay)으로 비교한다.
// (언어/문법 설명) inline constexpr 변수(C++17): 컴파일 시점 상수이고, 헤더에 정의해도 여러 .cpp 가 하나의 실체를 공유한다
inline constexpr const char* kRetreatMenu = "퇴각 시스템 메뉴 확인";
inline constexpr const char* kRetreatDialog = "퇴각 확인창 확인";
inline constexpr const char* kRetreatNoOverlay = "퇴각 메뉴·확인창 미검출";

// kResolutionReason 은 프레임이 1280×720 이 아닐 때(디코드 실패 포함)의 사유 문구입니다.
// 모든 ROI 좌표가 1280×720 기준이라 다른 해상도는 판독하지 않고 이 문구만 남긴다(Python 과 같은 문구).
inline constexpr const char* kResolutionReason = "입력 이미지 해상도가 1280x720이 아님";

/*
 * (앱으로서 설명) 프레임 한 장의 판독 결과 묶음입니다. 모드에 따라 일부 필드만 채워집니다.
 *   - pattern  : Pattern 모드에서 정상 3부대 배치를 읽었을 때만(아직 한 장 기준. 두 장 확인은 FrameInterpreter 가 한다).
 *   - detail   : 화면·진단 기록에 보일 사람용 문구('미니맵 추적 중', '예외 패턴 · …' 등).
 *   - direction: 내 부대의 미니맵 방향(3·6·9·12시). 예외 배치일 때도 실린다.
 *   - camera   : 미니맵 흰 시야 사각형 중앙과 방향별 부대 점.
 *   - scene    : Camera 모드의 체력바 판독.
 *   - retreat  : Retreat 모드의 메뉴/확인창 판독.
 * (개발지식을 위한 설명) "결과 값 객체" 를 하나 정해 두면 판독 함수와 그 결과를 쓰는 쪽(FrameInterpreter)이 느슨하게 연결됩니다.
 * (언어/문법 설명) 멤버 기본값 retreat = Unknown 처럼 enum class 값은 반드시 타입 이름으로 한정(msg::RetreatOverlay::Unknown)해서 씁니다.
 */
// FrameAnalysis 는 프레임 한 장의 판독 결과입니다(Python classify_battle_frame 의 5튜플 + 퇴각 판독).
// pattern 은 정상 배치일 때만 있다(두 프레임 확인 전 값). 예외 배치는 detail 이 '예외 패턴 · …' 이고 direction 이 있다.
struct FrameAnalysis {
    std::optional<msg::PatternReading> pattern;
    std::string detail;
    std::optional<int> direction;
    std::optional<msg::CameraReading> camera;
    std::optional<msg::BattleScene> scene;
    std::optional<msg::PortraitReading> portraits;
    msg::RetreatOverlay retreat = msg::RetreatOverlay::Unknown;
    std::optional<msg::ColorScene> color;  // 색상 식별 모드 Camera 판독의 색상 묶음(scene 대신)
    cv::Mat motion_gray;                   // 배경 이동량을 켰을 때 다음 프레임과 비교할 축소 회색조 영상(FrameInterpreter 가 보관)
};

/*
 * (앱으로서 설명) 판독 스레드가 실제로 부르는 함수입니다. 받은 JPEG 바이트를 OpenCV 로 디코드한 뒤 classify_decoded 로 넘깁니다.
 * (개발지식을 위한 설명) JPEG 디코드는 판독 비용의 큰 부분이라, 디코드와 판독을 두 함수로 나눠 각각 재고 테스트할 수 있게 했습니다.
 * (언어/문법 설명) const std::vector<std::uint8_t>& : 바이트 배열을 복사 없이 읽기 전용으로 받는다.
 */
// classify_battle_frame 은 JPEG 를 디코드해 mode 에 맞는 판독을 합니다.
// mode: Pattern(시작 배치), Camera(미니맵 추적 + 체력바), Retreat(미니맵 + 퇴각 창). None 이면 Pattern 처럼 다룬다(Python 기본값 'pattern').
// hp_center_offset 은 Camera 판독에서 HP바 아래 끝부터 몬스터 중심까지 거리(frame px)다(FramePolicy 가 설정값을 실어 온다).
// color 가 있으면 Camera 판독이 체력바 대신 색상 검출을 하고, 흰 사각형이 없을 때 테두리 매칭·배경 이동량용 영상을 더한다.
FrameAnalysis classify_battle_frame(const std::vector<std::uint8_t>& jpeg, msg::ReadingMode mode,
                                    double hp_center_offset = common::desktop_to_frame_y(common::kDefaultHpCenterOffsetPx),
                                    const std::optional<msg::ColorDetectParams>& color = std::nullopt);

// classify_decoded 는 이미 디코드한 BGR 프레임으로 classify_battle_frame 과 같은 판독을 합니다.
// 골든 테스트와 성능 측정이 디코드 시간을 따로 보게 하려고 나눈다.
FrameAnalysis classify_decoded(const cv::Mat& frame, msg::ReadingMode mode,
                               double hp_center_offset = common::desktop_to_frame_y(common::kDefaultHpCenterOffsetPx),
                               const std::optional<msg::ColorDetectParams>& color = std::nullopt);

/*
 * (앱으로서 설명) 퇴각 절차(Esc → 메뉴 → 퇴각 클릭 → 확인창 → Enter)에서 지금 어느 창이 떠 있는지 확인합니다.
 *   판단 계층(BattleCamera)은 단계마다 이 결과로 다음 입력을 보낼지, 재시도할지 정합니다.
 * (개발지식을 위한 설명) 템플릿 매칭이나 OCR 대신, 창이 항상 같은 자리에 그려진다는 사실을 이용해 "정해진 선 위치의 밝기 차이(에지)" 만 봅니다.
 *   단순하지만 빠르고 테마·글꼴 변화에 강한 방법입니다.
 */
// detect_retreat_overlay 는 화면 중앙에 뜬 게임 대화상자 테두리로 퇴각 메뉴·확인창을 구분합니다.
// 색·글자는 테마와 JPEG 손실에 흔들려, 위치가 고정된 테두리 선의 밝기 변화(경계 대비)만 본다. 결과는 Menu·Dialog·NoOverlay.
msg::RetreatOverlay detect_retreat_overlay(const cv::Mat& frame);

// retreat_text 는 퇴각 판독 결과의 문구(kRetreat*)입니다. Unknown 이면 빈 문자열.
// FrameReading.detail 에 Python 과 같은 문구를 싣는 데 쓴다.
std::string retreat_text(msg::RetreatOverlay overlay);

}  // namespace pi::interpret::vision
