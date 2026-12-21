// 배경 이동량 판독 구현입니다(camera_motion.hpp 설명 참고).
#include "interpret/vision/camera_motion.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "common/screen_geometry.hpp"

namespace pi::interpret::vision {
namespace {

// kAgreePx 는 구역 값이 중앙값과 같다고 보는 거리(축소 영상 px)입니다.
// JPEG 잡음으로 생기는 1px 안팎의 차이는 같은 배경 이동으로 받아들인다.
constexpr double kAgreePx = 2.0;

// median 은 값들의 중앙값입니다(짝수 개면 가운데 두 값의 평균).
// 구역 하나가 몬스터·이펙트 때문에 크게 틀려도 결과가 끌려가지 않게 평균 대신 쓴다.
double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
}

}  // namespace

cv::Mat motion_gray(const cv::Mat& frame) {
    const cv::Mat roi = frame(cv::Range(common::kPlayfieldTop, common::kPlayfieldBottom),
                              cv::Range(common::kPlayfieldLeft, common::kPlayfieldRight));
    cv::Mat gray, small, out;
    cv::cvtColor(roi, gray, cv::COLOR_BGR2GRAY);
    cv::resize(gray, small, cv::Size(roi.cols / kMotionDownscale, roi.rows / kMotionDownscale), 0, 0, cv::INTER_AREA);
    small.convertTo(out, CV_32F);
    return out;
}

std::optional<MotionEstimate> estimate_motion(const cv::Mat& previous, const cv::Mat& current, double min_response) {
    if (previous.empty() || current.empty() || previous.size() != current.size()) return std::nullopt;
    const int half_w = current.cols / 2, half_h = current.rows / 2;
    cv::Mat window;
    cv::createHanningWindow(window, cv::Size(half_w, half_h), CV_32F);
    std::vector<cv::Point2d> shifts;
    std::vector<double> responses;
    for (int row = 0; row < 2; ++row) {
        for (int col = 0; col < 2; ++col) {
            const cv::Rect tile(col * half_w, row * half_h, half_w, half_h);
            double response = 0;
            const cv::Point2d shift = cv::phaseCorrelate(previous(tile), current(tile), window, &response);
            if (!std::isfinite(response) || response < min_response) continue;
            shifts.push_back(shift);
            responses.push_back(response);
        }
    }
    if (shifts.size() < 2) return std::nullopt;
    std::vector<double> xs, ys;
    for (const auto& shift : shifts) {
        xs.push_back(shift.x);
        ys.push_back(shift.y);
    }
    const double mx = median(xs), my = median(ys);
    double sx = 0, sy = 0, sr = 0;
    int agreeing = 0;
    for (std::size_t i = 0; i < shifts.size(); ++i) {
        if (std::hypot(shifts[i].x - mx, shifts[i].y - my) > kAgreePx) continue;
        sx += shifts[i].x;
        sy += shifts[i].y;
        sr += responses[i];
        ++agreeing;
    }
    if (agreeing < 2) return std::nullopt;
    MotionEstimate estimate;
    // 배경이 왼쪽으로 가면 카메라는 오른쪽으로 간 것이다(§8-1). 축소 배율을 곱해 frame px 로 돌린다.
    estimate.shift = {-sx / agreeing * kMotionDownscale, -sy / agreeing * kMotionDownscale};
    estimate.response = sr / agreeing;
    estimate.agreeing = agreeing;
    return estimate;
}

}  // namespace pi::interpret::vision
