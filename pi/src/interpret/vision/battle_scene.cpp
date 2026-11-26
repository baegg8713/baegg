// 체력바 판독 구현입니다(원본 legacy/pi_app/battle_vision.py observe_battle_scene).
#include "interpret/vision/battle_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "common/screen_geometry.hpp"
#include "interpret/vision/numpy_like.hpp"

namespace pi::interpret::vision {
namespace {

// in_playfield 는 frame 좌표가 전투 영역 안(오른쪽·아래 배타)인지 돌려줍니다.
// UI 패널 위의 발밑점을 대상으로 삼으면 조준 클릭이 UI 를 누르므로 판독 단계에서 거른다.
bool in_playfield(int x, int y) {
    return common::kPlayfieldLeft <= x && x < common::kPlayfieldRight && common::kPlayfieldTop <= y &&
           y < common::kPlayfieldBottom;
}

// center_banner 는 화면 중앙 (548,328)-(732,393) 에 밝은 결과 배너가 덮였는지 돌려줍니다.
// 배너 아래의 체력바는 믿을 수 없어 조준을 멈추게 한다.
// 밝음: 채널 최소 >= 170 이고 최대 >= 206. 행의 64% 이상이 밝은 행이 32줄 이상이면 배너다.
bool center_banner(const cv::Mat& frame) {
    int bright_rows = 0;
    for (int r = 328; r < 393; ++r) {
        const auto* p = frame.ptr<cv::Vec3b>(r);
        int light = 0;
        for (int c = 548; c < 732; ++c) {
            const auto lo = std::min({p[c][0], p[c][1], p[c][2]});
            const auto hi = std::max({p[c][0], p[c][1], p[c][2]});
            light += (lo >= 170 && hi >= 206);
        }
        bright_rows += static_cast<double>(light) / (732 - 548) >= .64;
    }
    return bright_rows >= 32;
}

}  // namespace

msg::BattleScene observe_battle_scene(const cv::Mat& frame) {
    msg::BattleScene scene;
    if (center_banner(frame)) {
        scene.center_overlay = true;
        return scene;
    }
    const int left = common::kPlayfieldLeft, top = common::kPlayfieldTop;
    const cv::Mat roi = frame(cv::Range(top, common::kPlayfieldBottom), cv::Range(left, common::kPlayfieldRight));
    cv::Mat hsv;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    // 체력바 채움색(빨강~주황). 빨강은 H 축 양 끝에 걸쳐 있어 0~19 와 173~179 두 범위를 합친다.
    cv::Mat warm, warm2;
    cv::inRange(hsv, cv::Scalar(0, 135, 130), cv::Scalar(19, 255, 255), warm);
    cv::inRange(hsv, cv::Scalar(173, 155, 130), cv::Scalar(179, 255, 255), warm2);
    warm |= warm2;
    // 1×3 닫힘으로 JPEG 로 끊긴 가로 틈을 메우고, 1×13 열림으로 가로 13px 미만인 붉은 조각을 지운다.
    cv::morphologyEx(warm, warm, cv::MORPH_CLOSE, cv::Mat::ones(1, 3, CV_8U));
    cv::morphologyEx(warm, warm, cv::MORPH_OPEN, cv::Mat::ones(1, 13, CV_8U));
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(warm, labels, stats, centroids, 8);
    // 체력바 바로 아래에 붙는 파란 띠. 붉은 조각이 진짜 체력바인지 확인하는 두 번째 단서다.
    cv::Mat blue;
    cv::inRange(hsv, cv::Scalar(94, 44, 118), cv::Scalar(128, 215, 255), blue);
    cv::morphologyEx(blue, blue, cv::MORPH_CLOSE, cv::Mat::ones(1, 5, CV_8U));
    for (int i = 1; i < n; ++i) {
        int x = stats.at<int>(i, cv::CC_STAT_LEFT);
        int y = stats.at<int>(i, cv::CC_STAT_TOP);
        const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
        const int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        // ROI 가장자리에 닿은 조각은 잘린 바라 버린다. 너비 15~137, 높이 2~10, 외접 사각형의 65% 이상 채운 막대만 남긴다.
        if (x <= 1 || x + w >= roi.cols - 1 || !(15 <= w && w <= 137 && 2 <= h && h <= 10 && area >= w * h * .65)) {
            continue;
        }
        // 붉은 바 아래 6줄, 왼쪽 5px 여유부터 최대 바 너비(138)까지에서 파란 띠를 찾는다.
        const int start = std::max(0, x - 5);
        const int stop = std::min(blue.cols, x + 138);
        const Span rows = slice(y + h, y + h + 6, blue.rows);
        const Span cols = slice(start, stop, blue.cols);
        if (rows.size() == 0 || cols.size() == 0) continue;
        const int local_start = x - start;
        const Span under = slice(local_start, local_start + w, cols.size());
        // 붉은 바 바로 아래 구간과 가장 많이 겹치는 줄(같으면 위쪽)을 파란 띠로 고른다.
        int best_row = rows.begin, best = -1;
        for (int r = rows.begin; r < rows.end; ++r) {
            const auto* p = blue.ptr<std::uint8_t>(r) + cols.begin;
            int count = 0;
            for (int c = under.begin; c < under.end; ++c) count += p[c] != 0;
            if (count > best) {
                best = count;
                best_row = r;
            }
        }
        // 겹침이 11px 미만이거나 붉은 너비의 52% 미만이면 우연히 근처에 있던 파란색으로 본다.
        if (best < std::max(11.0, w * .52)) continue;
        // 체력이 줄면 붉은 채움은 짧아지지만 아래 띠는 전체 너비를 유지하는 경우가 많아, 띠로 원래 바 너비를 복원한다.
        // 옆 몬스터의 띠와 이어 붙지 않도록 왼쪽 끝이 붉은 바와 6px 이내인 구간만, 너비 상한을 두고 받는다.
        const auto* row = blue.ptr<std::uint8_t>(best_row) + cols.begin;
        const int width_limit = w >= 80 ? std::min(139, w + 18) : 139;
        int width = w;
        for (int a = 0; a < cols.size();) {
            if (!row[a]) {
                ++a;
                continue;
            }
            int b = a;
            while (b < cols.size() && row[b]) ++b;
            if (std::abs(a - local_start) <= 6 && b - a <= width_limit) width = std::max(width, b - a);
            a = b;
        }
        // 복원한 너비가 37px 미만이면 체력바 크기가 아니라고 보고 버린다.
        if (width < 37) continue;
        x += left;
        y += top;
        // 발밑점은 바 아래에 있다. 바 크기가 두 종류라 아래 거리를 바 너비에 비례(×1.16)시켜 둘 다 맞춘다(Python round = 짝수 반올림).
        const int foot_x = x + width / 2;
        const int foot_y = y + h + static_cast<int>(std::nearbyint(width * 1.16));
        if (in_playfield(foot_x, foot_y)) {
            scene.bars.push_back(msg::HealthBar{x, y, width, h, msg::PointF{double(foot_x), double(foot_y)}});
        }
    }
    return scene;
}

}  // namespace pi::interpret::vision
