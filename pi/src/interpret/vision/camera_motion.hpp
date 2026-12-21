// 배경 이동량으로 카메라 이동을 재는 판독입니다(new_battel_logic.md §8, Phase Correlation).
// 카메라가 움직이면 배경 전체가 반대로 평행 이동하므로, 미니맵 흰 사각형 없이도 연속 두 프레임의 이동량을 잴 수 있다.
// 움직이는 몬스터·스킬 이펙트 영향을 줄이려고 전투 화면을 2×2 구역으로 나눠 따로 재고 서로 맞는 값만 쓴다(§8-2).
#pragma once

#include <optional>

#include <opencv2/core.hpp>

#include "messages/common.hpp"

namespace pi::interpret::vision {

// kMotionDownscale 은 이동량을 잴 때 전투 화면을 줄이는 배율의 역수입니다(2 = 가로·세로 절반).
// FFT 크기를 1/4 로 줄여 판독 스레드 부담을 낮춘다. 결과는 다시 이 배율을 곱해 frame px 로 돌려준다.
inline constexpr int kMotionDownscale = 2;

// motion_gray 는 프레임의 전투 화면(playfield)을 줄인 회색조 실수 영상입니다.
// 직전 판독 프레임의 것을 보관했다가 다음 프레임과 비교하는 데 쓴다(디코드한 프레임을 다시 보관하지 않으려고 작게 만든다).
cv::Mat motion_gray(const cv::Mat& frame);

// MotionEstimate 는 두 프레임 사이 카메라 이동량 추정 하나입니다.
// shift 는 카메라가 움직인 양(오른쪽·아래가 +, frame px), response 는 채택한 구역들의 평균 응답이다.
struct MotionEstimate {
    msg::PointF shift;
    double response = 0;
    int agreeing = 0;  // 서로 맞는 구역 수(2 이상이어야 채택)
};

// estimate_motion 은 직전·지금 motion_gray 영상의 카메라 이동량을 잽니다(못 재면 비어 있음).
// 구역마다 응답이 min_response 이상인 값만 모아 중앙값을 내고, 중앙값과 2px(축소 영상 기준) 안인 구역이 둘 이상일 때만 믿는다.
//   한 구역만 맞으면 그 구역을 지나는 몬스터 무리의 움직임일 수 있기 때문이다.
std::optional<MotionEstimate> estimate_motion(const cv::Mat& previous, const cv::Mat& current, double min_response);

}  // namespace pi::interpret::vision
