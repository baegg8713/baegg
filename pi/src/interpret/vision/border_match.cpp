// 미니맵 흰 사각형 테두리 매칭 구현입니다(border_match.hpp 설명 참고).
#include "interpret/vision/border_match.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "common/screen_geometry.hpp"

namespace pi::interpret::vision {
namespace {

// kAmbiguousGap 은 1·2위 점수가 이보다 가까우면 위치를 정하지 않는 차이입니다.
// 비슷한 점수의 후보가 둘이면 어느 쪽이 시야인지 모르므로 틀린 위치보다 '모름' 을 돌려준다.
constexpr double kAmbiguousGap = 0.05;

// kMaxBottomClip 은 아래 변이 ROI 밖으로 잘린 것을 허용하는 행 수입니다.
// 시야가 맵 아래 끝에 있으면 사각형 아래가 ROI 밖으로 나가므로 그 위치도 후보로 본다.
constexpr int kMaxBottomClip = 10;

// kInteriorWhiteLimit 은 사각형 안쪽 흰 픽셀 비율의 상한입니다.
// 흰 글자·이펙트 덩어리는 변 점수가 높게 나와도 안쪽까지 희므로 이것으로 가른다.
constexpr double kInteriorWhiteLimit = 0.3;

// Integral 은 0/1 마스크의 적분 영상과 사각형 합입니다.
// 위치마다 변 한 줄의 흰 픽셀 수와 안쪽 흰 픽셀 수를 O(1) 에 구하려고 둔다(§9-2).
struct Integral {
    cv::Mat sum;
    // count 는 [x1,x2)×[y1,y2) 의 흰 픽셀 수입니다(ROI 밖은 잘라 낸다).
    // 변 띠가 ROI 경계에 걸쳐도 호출하는 쪽이 범위를 신경 쓰지 않게 한다.
    int count(int x1, int y1, int x2, int y2) const {
        x1 = std::clamp(x1, 0, sum.cols - 1);
        x2 = std::clamp(x2, 0, sum.cols - 1);
        y1 = std::clamp(y1, 0, sum.rows - 1);
        y2 = std::clamp(y2, 0, sum.rows - 1);
        if (x2 <= x1 || y2 <= y1) return 0;
        return sum.at<int>(y2, x2) - sum.at<int>(y1, x2) - sum.at<int>(y2, x1) + sum.at<int>(y1, x1);
    }
};

// Candidate 는 한 위치·크기의 점수입니다.
// 1·2위 비교와 중심 계산에 쓴다.
struct Candidate {
    cv::Rect rect;
    double score = -1;
};

}  // namespace

std::optional<BorderMatch> match_box_border(const cv::Mat& roi, double min_score) {
    if (roi.empty() || roi.type() != CV_8UC3) return std::nullopt;
    // find_white_boxes 와 같은 흰색 기준: 세 채널 최소 >= 130, 최대-최소 <= 55.
    cv::Mat white(roi.size(), CV_8U);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* p = roi.ptr<cv::Vec3b>(r);
        auto* w = white.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) {
            const int lo = std::min({p[c][0], p[c][1], p[c][2]});
            const int hi = std::max({p[c][0], p[c][1], p[c][2]});
            w[c] = (lo >= 130 && hi - lo <= 55) ? 1 : 0;
        }
    }
    // 변 점수는 '변의 각 위치에 선이 있는가' 의 비율이다. 선이 ±1px 흔들려도 잡도록 가로 변용은 세로로, 세로 변용은 가로로 3px 넓힌
    // 마스크를 따로 만들고 변 한 줄만 센다(띠 전체 합을 세면 흰 덩어리 안에서 변 일부만 덮여도 일치율이 1 로 부풀려진다).
    cv::Mat rows_spread, cols_spread;
    cv::dilate(white, rows_spread, cv::Mat::ones(3, 1, CV_8U));
    cv::dilate(white, cols_spread, cv::Mat::ones(1, 3, CV_8U));
    Integral integral, horizontal, vertical;
    cv::integral(white, integral.sum, CV_32S);
    cv::integral(rows_spread, horizontal.sum, CV_32S);
    cv::integral(cols_spread, vertical.sum, CV_32S);
    std::vector<Candidate> candidates;
    for (int w = common::kViewportBoxWidth - 1; w <= common::kViewportBoxWidth + 1; ++w) {
        for (int h = common::kViewportBoxHeight - 1; h <= common::kViewportBoxHeight + 1; ++h) {
            for (int y = 0; y + h <= roi.rows + kMaxBottomClip; ++y) {
                for (int x = 0; x + w <= roi.cols; ++x) {
                    const bool bottom_visible = y + h <= roi.rows;
                    const int bottom = std::min(y + h, roi.rows);
                    const double tall = bottom - y;
                    double total = horizontal.count(x, y, x + w, y + 1) / static_cast<double>(w) +
                                   vertical.count(x, y, x + 1, bottom) / tall +
                                   vertical.count(x + w - 1, y, x + w, bottom) / tall;
                    int sides = 3;
                    if (bottom_visible) {
                        total += horizontal.count(x, y + h - 1, x + w, y + h) / static_cast<double>(w);
                        ++sides;
                    }
                    const double score = total / sides;
                    if (score < min_score - kAmbiguousGap) continue;
                    // 안쪽(테두리 띠 2px 를 뺀 영역)이 흰색으로 차 있으면 사각형이 아니다.
                    const int inner_w = w - 4, inner_h = bottom - y - 4;
                    if (inner_w > 0 && inner_h > 0 &&
                        integral.count(x + 2, y + 2, x + w - 2, bottom - 2) > kInteriorWhiteLimit * inner_w * inner_h)
                        continue;
                    candidates.push_back({cv::Rect(x, y, w, h), score});
                }
            }
        }
    }
    if (candidates.empty()) return std::nullopt;
    const auto best = std::max_element(candidates.begin(), candidates.end(),
                                       [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    const cv::Point2d center{best->rect.x + (best->rect.width - 1) / 2.0, best->rect.y + (best->rect.height - 1) / 2.0};
    double runner_up = 0;
    for (const auto& candidate : candidates) {
        const cv::Point2d other{candidate.rect.x + (candidate.rect.width - 1) / 2.0,
                                candidate.rect.y + (candidate.rect.height - 1) / 2.0};
        if (std::hypot(other.x - center.x, other.y - center.y) > 4) runner_up = std::max(runner_up, candidate.score);
    }
    if (best->score < min_score || best->score - runner_up < kAmbiguousGap) return std::nullopt;
    return BorderMatch{{center.x, center.y}, best->score, runner_up};
}

}  // namespace pi::interpret::vision
