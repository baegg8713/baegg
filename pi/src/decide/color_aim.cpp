// 색상 식별 모드의 대상 연관·조준 계산 구현입니다(color_aim.hpp 설명 참고).
#include "decide/color_aim.hpp"

#include <algorithm>
#include <cmath>

#include "common/screen_geometry.hpp"
#include "decide/geometry.hpp"

namespace pi::decide {

namespace {

// kDesktopScale 은 frame px → 노트북 px 배율입니다(1920/1280 = 1080/720 = 1.5).
// 조준 계산을 노트북 px 하나로 통일하려고 판독 좌표를 바꿀 때 쓴다.
constexpr double kDesktopScale = static_cast<double>(common::kDesktopFrameWidth) / common::kFrameWidth;

// kExcludeMargin 은 다른 부대 점이 대상 점보다 이만큼 더 멀어야 대상으로 인정하는 여유(미니맵 px)입니다.
// 체력바 연관(visible_enemy_group)과 같은 기준이라 두 모드의 연관 엄격함을 맞춘다.
constexpr double kExcludeMargin = 1.2;

}  // namespace

std::optional<ColorGroup> visible_color_group(const std::optional<msg::ColorScene>& scene, const msg::PointF& camera,
                                              const std::vector<msg::PointF>& group_points,
                                              const std::vector<msg::PointF>& excluded, const msg::PointF& scale,
                                              double radius, double relaxed_radius) {
    if (!scene || scene->center_overlay || group_points.empty() || scale.x <= 0 || scale.y <= 0) return std::nullopt;
    std::optional<ColorGroup> best;
    std::optional<ColorGroup> nearest;  // 완화 반경 후보 중 대상 점에 가장 가까운 묶음
    for (const auto& cluster : scene->clusters) {
        if (!in_playfield(cluster.center)) continue;
        const msg::PointF position{camera.x + (cluster.center.x - common::kFrameCenterX) / scale.x,
                                   camera.y + (cluster.center.y - common::kFrameCenterY) / scale.y};
        double error = std::hypot(position.x - group_points[0].x, position.y - group_points[0].y);
        for (const auto& point : group_points) error = std::min(error, std::hypot(position.x - point.x, position.y - point.y));
        if (error > std::max(radius, relaxed_radius)) continue;
        bool clear = true;
        for (const auto& dot : excluded)
            if (!(std::hypot(position.x - dot.x, position.y - dot.y) > error + kExcludeMargin)) clear = false;
        if (!clear) continue;
        if (error <= radius) {
            if (!best || cluster.pixels > best->cluster.pixels) best = ColorGroup{cluster, position, error, false};
        } else if (!nearest || error < nearest->association_error) {
            nearest = ColorGroup{cluster, position, error, true};
        }
    }
    return best ? best : nearest;
}

msg::PointF robust_center(const std::vector<msg::PointF>& points) {
    auto median = [](std::vector<double> values) {
        std::sort(values.begin(), values.end());
        const std::size_t n = values.size();
        return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2;
    };
    std::vector<double> xs, ys;
    for (const auto& point : points) {
        xs.push_back(point.x);
        ys.push_back(point.y);
    }
    const msg::PointF middle{median(xs), median(ys)};
    std::vector<double> distances;
    for (const auto& point : points) distances.push_back(std::hypot(point.x - middle.x, point.y - middle.y));
    const double limit = std::max(3.0, 2.5 * median(distances));
    double sx = 0, sy = 0;
    int kept = 0;
    for (const auto& point : points) {
        if (std::hypot(point.x - middle.x, point.y - middle.y) > limit) continue;
        sx += point.x;
        sy += point.y;
        ++kept;
    }
    return kept ? msg::PointF{sx / kept, sy / kept} : middle;
}

ColorAim solve_color_aim(const ColorAimInput& input) {
    ColorAim out;
    out.skin_center = {input.monster_frame.x * kDesktopScale, input.monster_frame.y * kDesktopScale};
    // 1) 몬스터 스킨 보정을 먼저 한다. 조준선을 그은 뒤에 보정하면 최종 점이 조준선에서 벗어난다(§12).
    out.monster = {out.skin_center.x + input.skin_dx, out.skin_center.y + input.skin_dy};
    // 2) 아군 기준점은 화면 밖이어도 자르지 않는다. 맵 중앙 쪽 보정도 노트북 px 로 바꾼 뒤 적용한다(§11-1).
    out.ally_raw = {input.ally_frame.x * kDesktopScale, input.ally_frame.y * kDesktopScale};
    const msg::PointF map_center{input.map_center_frame.x * kDesktopScale, input.map_center_frame.y * kDesktopScale};
    out.ally = toward(out.ally_raw, map_center, input.ally_offset);
    // 3) M' 에서 A' 쪽으로 lead 만큼(A' 와 전투 화면 경계를 넘지 않게) 당긴다. lead_cursor 는 frame px 를 받으므로 배율로 되돌려 넘긴다.
    const msg::PointF own{out.ally.x / kDesktopScale, out.ally.y / kDesktopScale};
    const msg::PointF target{out.monster.x / kDesktopScale, out.monster.y / kDesktopScale};
    out.aim = lead_cursor(own, target, input.lead, {kDesktopScale, kDesktopScale}, kPlayfield);
    // 4) 검증 값: 조준선과의 수직 거리, 실제 당긴 거리, 방향(§13-6). 반대 방향으로 가도 직선 오차는 0 이라 방향을 따로 본다.
    const double dx = out.ally.x - out.monster.x, dy = out.ally.y - out.monster.y;
    const double px = out.aim.x - out.monster.x, py = out.aim.y - out.monster.y;
    out.distance = std::hypot(dx, dy);
    out.applied_lead = std::hypot(px, py);
    out.line_error = out.distance < 1e-6 ? out.applied_lead : std::abs(dx * py - dy * px) / out.distance;
    out.toward_ally = dx * px + dy * py >= 0;
    return out;
}

}  // namespace pi::decide
