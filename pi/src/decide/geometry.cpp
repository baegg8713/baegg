// 대상 선택·조준점·화면 좌표 변환 구현입니다(geometry.hpp 설명 참고).
#include "decide/geometry.hpp"

#include <algorithm>

#include "common/screen_geometry.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

using common::kAssociationRadius;
using common::kDesktopFrameHeight;
using common::kDesktopFrameWidth;
using common::kFrameCenterX;
using common::kFrameCenterY;
using common::kFrameHeight;
using common::kFrameWidth;
using common::kViewportScaleX;
using common::kViewportScaleY;

const PlayfieldBounds kPlayfield{common::kPlayfieldLeft, common::kPlayfieldTop, common::kPlayfieldRight,
                                 common::kPlayfieldBottom};

std::optional<std::size_t> nearest_index(const msg::PointF& origin, const std::vector<NearestCandidate>& candidates) {
    if (candidates.empty()) return std::nullopt;
    std::size_t best = 0;
    double best_distance = py_dist(origin, {candidates[0].x, candidates[0].y});
    for (std::size_t index = 1; index < candidates.size(); ++index) {
        const double distance = py_dist(origin, {candidates[index].x, candidates[index].y});
        // 같은 값이면 앞 후보를 남긴다(Python min 의 첫 번째 최소).
        if (distance < best_distance || (distance == best_distance && candidates[index].rank < candidates[best].rank)) {
            best = index;
            best_distance = distance;
        }
    }
    return best;
}

msg::PointI lead_cursor(const msg::PointF& own, const msg::PointF& target, double lead, const msg::PointF& scales,
                        const PlayfieldBounds& bounds) {
    const double vector[2] = {own.x - target.x, own.y - target.y};
    const double scale[2] = {scales.x, scales.y};
    const double pixel[2] = {target.x, target.y};
    const double low[2] = {bounds.left, bounds.top};
    const double high[2] = {bounds.right, bounds.bottom};
    // 거리를 데스크톱 px 로 재야 lead(데스크톱 px)와 단위가 맞는다. 1 을 넘지 않게 해 내 부대 중심을 지나치지 않는다.
    const double distance = py_hypot(vector[0] * scale[0], vector[1] * scale[1]);
    double fraction = distance != 0 ? std::min(1.0, lead / distance) : 0.0;
    for (int axis = 0; axis < 2; ++axis) {
        if (vector[axis] != 0) {
            // 오른쪽·아래 경계는 제외 경계라 데스크톱 1px(1/scale 프레임 px) 안쪽을 한계로 둔다.
            // target 이 이미 경계 밖이면 비율이 음수가 되어 반대로 밀릴 수 있다(Python·C++ 원본과 같다).
            const double edge = vector[axis] > 0 ? high[axis] - 1 / scale[axis] : low[axis];
            fraction = std::min(fraction, (edge - pixel[axis]) / vector[axis]);
        }
    }
    return {py_round_int((pixel[0] + vector[0] * fraction) * scale[0]),
            py_round_int((pixel[1] + vector[1] * fraction) * scale[1])};
}

msg::PointF project_target(const msg::PointF& camera, const msg::PointF& point) {
    return {kFrameCenterX + (point.x - camera.x) * kViewportScaleX, kFrameCenterY + (point.y - camera.y) * kViewportScaleY};
}

msg::PointI desktop_cursor(const msg::PointF& point) {
    return {py_round_int(point.x * kDesktopFrameWidth / kFrameWidth),
            py_round_int(point.y * kDesktopFrameHeight / kFrameHeight)};
}

msg::PointI attack_cursor(const msg::PointF& own, const msg::PointF& target, double lead_px) {
    const msg::PointF scales{static_cast<double>(kDesktopFrameWidth) / kFrameWidth,
                             static_cast<double>(kDesktopFrameHeight) / kFrameHeight};
    return lead_cursor(own, target, lead_px, scales, kPlayfield);
}

bool in_playfield(const msg::PointF& point) {
    return kPlayfield.left <= point.x && point.x < kPlayfield.right && kPlayfield.top <= point.y &&
           point.y < kPlayfield.bottom;
}

msg::PointF mean_point(const std::vector<msg::PointF>& points) {
    std::vector<double> xs, ys;
    for (const auto& point : points) {
        xs.push_back(point.x);
        ys.push_back(point.y);
    }
    const double count = static_cast<double>(points.size());
    return {py_sum(xs) / count, py_sum(ys) / count};
}

std::optional<ScreenGroup> visible_enemy_group(const std::optional<msg::BattleScene>& scene, const msg::PointF& camera,
                                               const std::vector<msg::PointF>& group_points,
                                               const std::vector<msg::PointF>& excluded) {
    if (!scene || scene->center_overlay || group_points.empty()) return std::nullopt;
    std::vector<msg::HealthBar> bars;
    std::vector<msg::PointF> points;
    std::vector<double> errors;
    for (const auto& bar : scene->bars) {
        if (!in_playfield(bar.anchor)) continue;
        // project_target 의 역변환: 화면 발밑점을 미니맵 좌표로 옮긴다.
        const msg::PointF point{camera.x + (bar.anchor.x - kFrameCenterX) / kViewportScaleX,
                                camera.y + (bar.anchor.y - kFrameCenterY) / kViewportScaleY};
        double error = py_dist(point, group_points[0]);
        for (std::size_t i = 1; i < group_points.size(); ++i) error = std::min(error, py_dist(point, group_points[i]));
        bool clear = error <= kAssociationRadius;
        for (const auto& dot : excluded)
            if (!(py_dist(point, dot) > error + 1.2)) clear = false;
        if (clear) {
            bars.push_back(bar);
            points.push_back(point);
            errors.push_back(error);
        }
    }
    if (bars.empty()) return std::nullopt;
    std::vector<msg::PointF> anchors;
    for (const auto& bar : bars) anchors.push_back(bar.anchor);
    ScreenGroup group;
    group.center = mean_point(anchors);
    group.position = mean_point(points);
    group.bars = bars;
    group.association_error = py_sum(errors) / static_cast<double>(errors.size());
    return group;
}

}  // namespace pi::decide
