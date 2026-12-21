// 색상 식별 모드의 몬스터 부대 검출 구현입니다(color_detector.hpp 설명 참고).
#include "interpret/vision/color_detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "common/screen_geometry.hpp"
#include "interpret/vision/battle_scene.hpp"

namespace pi::interpret::vision {
namespace {

// kMaxComponents 는 묶음 계산에 넣는 연결 영역의 최대 개수입니다(면적이 큰 순).
// 영역 쌍마다 거리를 재는 O(n²) 묶기가 스킬 이펙트로 영역이 폭증한 프레임에서 판독 스레드를 붙잡지 않게 한다.
constexpr std::size_t kMaxComponents = 300;

// kEdgeMarginPx 는 묶음이 화면 가장자리에 닿았다고 보는 거리(frame px)입니다.
// 가장자리에서 잘린 부대는 중심이 안쪽으로 치우치므로, 학습 표본에서 빼고 시점을 더 옮길 근거로 쓴다.
constexpr int kEdgeMarginPx = 2;

// Component 는 연결 영역 하나(라벨·외접 사각형·면적·무게중심)입니다.
// 묶기와 묶음 요약이 connectedComponentsWithStats 의 표를 여러 번 읽지 않게 필요한 값만 옮겨 둔다.
struct Component {
    int label = 0;
    cv::Rect box;
    int area = 0;
    cv::Point2d centroid;
};

// UnionFind 는 경로 압축이 있는 서로소 집합입니다.
// 가까운 영역끼리 이어 붙인 결과가 한 부대가 되도록, 쌍마다 합치고 마지막에 대표로 묶는다(DBSCAN 보다 단순하고 이 규모에 충분).
class UnionFind {
public:
    // UnionFind 는 n 개의 원소를 각자 한 집합으로 시작합니다.
    // 처음에는 어떤 영역도 같은 부대로 보지 않는다.
    explicit UnionFind(std::size_t n) : parent_(n) { std::iota(parent_.begin(), parent_.end(), 0); }

    // find 는 원소의 대표를 찾고 경로를 압축합니다.
    // 같은 묶음인지 반복해서 물어도 거의 상수 시간이 되게 한다.
    std::size_t find(std::size_t i) {
        while (parent_[i] != i) {
            parent_[i] = parent_[parent_[i]];
            i = parent_[i];
        }
        return i;
    }

    // unite 는 두 원소의 집합을 합칩니다.
    // 작은 번호를 대표로 둬 같은 입력이면 항상 같은 묶음 순서가 나오게 한다.
    void unite(std::size_t a, std::size_t b) {
        a = find(a);
        b = find(b);
        if (a != b) parent_[std::max(a, b)] = std::min(a, b);
    }

private:
    std::vector<std::size_t> parent_;
};

// box_gap 은 두 외접 사각형 사이의 가장 짧은 거리(겹치면 0)입니다.
// 몬스터 무리는 중심끼리가 아니라 가장자리끼리 가까우면 같은 부대라서 사각형 간격으로 잰다.
double box_gap(const cv::Rect& a, const cv::Rect& b) {
    const int dx = std::max({0, a.x - (b.x + b.width), b.x - (a.x + a.width)});
    const int dy = std::max({0, a.y - (b.y + b.height), b.y - (a.y + a.height)});
    return std::hypot(dx, dy);
}

// ellipse_kernel 은 한 변 size 의 타원 구조 요소입니다(1 이하이면 비어 있음 = 연산 생략).
// 사각 커널보다 몬스터 윤곽 모서리를 덜 깎는다.
cv::Mat ellipse_kernel(int size) {
    if (size <= 1) return {};
    return cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(size, size));
}

// density_center 는 group 마스크(외접 사각형 안 부분 영상)에서 가장 밀집한 창 주변의 무게중심을 돌려줍니다(부분 영상 좌표).
// 창 합은 정규화하지 않은 boxFilter(적분 영상과 같은 결과)로 한 번에 구하고, 최댓값 창 안의 픽셀 moments 로 소수점 중심을 낸다.
cv::Point2d density_center(const cv::Mat& group, int radius) {
    cv::Mat density;
    group.convertTo(density, CV_32F, 1.0 / 255.0);
    cv::boxFilter(density, density, -1, cv::Size(2 * radius + 1, 2 * radius + 1), cv::Point(-1, -1), false,
                  cv::BORDER_CONSTANT);
    cv::Point peak;
    cv::minMaxLoc(density, nullptr, nullptr, nullptr, &peak, group);
    const cv::Rect window = cv::Rect(peak.x - radius, peak.y - radius, 2 * radius + 1, 2 * radius + 1) &
                            cv::Rect(0, 0, group.cols, group.rows);
    const cv::Moments m = cv::moments(group(window), true);
    if (m.m00 <= 0) return {static_cast<double>(peak.x), static_cast<double>(peak.y)};
    return {window.x + m.m10 / m.m00, window.y + m.m01 / m.m00};
}

}  // namespace

cv::Mat color_mask(const cv::Mat& frame, const msg::ColorDetectParams& params) {
    const cv::Mat roi = frame(cv::Range(common::kPlayfieldTop, common::kPlayfieldBottom),
                              cv::Range(common::kPlayfieldLeft, common::kPlayfieldRight));
    cv::Mat hsv, mask;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    if (params.h_min <= params.h_max) {
        cv::inRange(hsv, cv::Scalar(params.h_min, params.s_min, params.v_min),
                    cv::Scalar(params.h_max, params.s_max, params.v_max), mask);
    } else {
        // Hue 는 원형이라 최소가 최대보다 크면 179 에서 0 으로 넘어가는 두 범위를 합친다(빨강 계열).
        cv::Mat low;
        cv::inRange(hsv, cv::Scalar(params.h_min, params.s_min, params.v_min), cv::Scalar(179, params.s_max, params.v_max),
                    mask);
        cv::inRange(hsv, cv::Scalar(0, params.s_min, params.v_min), cv::Scalar(params.h_max, params.s_max, params.v_max),
                    low);
        mask |= low;
    }
    // Opening 으로 작은 색 잡음을, Closing 으로 몬스터 안의 구멍·끊김을 없앤다(§3-1).
    if (const cv::Mat open = ellipse_kernel(params.open_px); !open.empty()) cv::morphologyEx(mask, mask, cv::MORPH_OPEN, open);
    if (const cv::Mat close = ellipse_kernel(params.close_px); !close.empty())
        cv::morphologyEx(mask, mask, cv::MORPH_CLOSE, close);
    return mask;
}

msg::ColorScene observe_color_scene(const cv::Mat& frame, const msg::ColorDetectParams& params) {
    msg::ColorScene scene;
    if (center_banner(frame)) {
        scene.center_overlay = true;
        return scene;
    }
    const cv::Mat mask = color_mask(frame, params);
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(mask, labels, stats, centroids, 8, CV_32S);
    std::vector<Component> components;
    for (int i = 1; i < n; ++i) {
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        if (area < params.min_area) continue;
        components.push_back(Component{i,
                                       cv::Rect(stats.at<int>(i, cv::CC_STAT_LEFT), stats.at<int>(i, cv::CC_STAT_TOP),
                                                stats.at<int>(i, cv::CC_STAT_WIDTH), stats.at<int>(i, cv::CC_STAT_HEIGHT)),
                                       area, cv::Point2d(centroids.at<double>(i, 0), centroids.at<double>(i, 1))});
    }
    std::stable_sort(components.begin(), components.end(), [](const Component& a, const Component& b) { return a.area > b.area; });
    if (components.size() > kMaxComponents) components.resize(kMaxComponents);
    for (const auto& component : components) scene.pixels += component.area;
    // 외접 사각형 사이가 group_gap_px 이하인 영역을 같은 부대로 잇는다(§5 2단계).
    UnionFind sets(components.size());
    for (std::size_t a = 0; a < components.size(); ++a)
        for (std::size_t b = a + 1; b < components.size(); ++b)
            if (box_gap(components[a].box, components[b].box) <= params.group_gap_px) sets.unite(a, b);
    std::vector<std::vector<std::size_t>> groups;
    std::vector<std::size_t> group_of(components.size(), static_cast<std::size_t>(-1));
    for (std::size_t i = 0; i < components.size(); ++i) {
        const std::size_t root = sets.find(i);
        if (group_of[root] == static_cast<std::size_t>(-1)) {
            group_of[root] = groups.size();
            groups.push_back({});
        }
        groups[group_of[root]].push_back(i);
    }
    // 라벨 → 묶음 번호 표. 묶음 마스크를 만들 때 픽셀마다 이 표를 본다(버린 작은 영역은 -1).
    std::vector<int> label_group(static_cast<std::size_t>(n), -1);
    for (std::size_t g = 0; g < groups.size(); ++g)
        for (std::size_t i : groups[g]) label_group[static_cast<std::size_t>(components[i].label)] = static_cast<int>(g);
    const int radius = std::max(1, params.density_px);
    for (std::size_t g = 0; g < groups.size(); ++g) {
        cv::Rect box = components[groups[g].front()].box;
        double sx = 0, sy = 0;
        int pixels = 0;
        for (std::size_t i : groups[g]) {
            box |= components[i].box;
            sx += components[i].centroid.x * components[i].area;
            sy += components[i].centroid.y * components[i].area;
            pixels += components[i].area;
        }
        // 외접 사각형 안에서 이 묶음의 라벨만 남긴 마스크(다른 부대 픽셀이 밀도에 섞이지 않게).
        cv::Mat group(box.size(), CV_8U, cv::Scalar(0));
        for (int r = 0; r < box.height; ++r) {
            const int* label_row = labels.ptr<int>(box.y + r);
            auto* out = group.ptr<std::uint8_t>(r);
            for (int c = 0; c < box.width; ++c) {
                const int label = label_row[box.x + c];
                if (label > 0 && label_group[static_cast<std::size_t>(label)] == static_cast<int>(g)) out[c] = 255;
            }
        }
        const cv::Point2d center = density_center(group, radius);
        msg::ColorCluster cluster;
        cluster.center = {common::kPlayfieldLeft + box.x + center.x, common::kPlayfieldTop + box.y + center.y};
        cluster.centroid = {common::kPlayfieldLeft + sx / pixels, common::kPlayfieldTop + sy / pixels};
        cluster.x = common::kPlayfieldLeft + box.x;
        cluster.y = common::kPlayfieldTop + box.y;
        cluster.w = box.width;
        cluster.h = box.height;
        cluster.pixels = pixels;
        cluster.edge = box.x <= kEdgeMarginPx || box.y <= kEdgeMarginPx || box.x + box.width >= mask.cols - kEdgeMarginPx ||
                       box.y + box.height >= mask.rows - kEdgeMarginPx;
        scene.clusters.push_back(cluster);
    }
    std::stable_sort(scene.clusters.begin(), scene.clusters.end(),
                     [](const msg::ColorCluster& a, const msg::ColorCluster& b) { return a.pixels > b.pixels; });
    return scene;
}

}  // namespace pi::interpret::vision
