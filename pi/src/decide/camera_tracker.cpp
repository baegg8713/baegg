// 색상 식별 모드의 시야 중심 추정 구현입니다(camera_tracker.hpp 설명 참고).
#include "decide/camera_tracker.hpp"

#include <cmath>

namespace pi::decide {

const char* camera_source_name(CameraSource source) {
    switch (source) {
        case CameraSource::WhiteBox: return "white_box";
        case CameraSource::Border: return "border";
        case CameraSource::Motion: return "motion";
        case CameraSource::None: break;
    }
    return "none";
}

std::optional<CameraFix> CameraTracker::update(double stamp, const std::optional<msg::PointF>& white_box,
                                               const std::optional<msg::PointF>& border,
                                               const std::optional<msg::CameraMotion>& motion, const msg::PointF& scale) {
    if (stamp <= stamp_) return current_;
    stamp_ = stamp;
    predicted_.reset();
    if (anchor_ && anchor_->motion && motion && motion->epoch == anchor_->epoch && scale.x > 0 && scale.y > 0)
        predicted_ = msg::PointF{anchor_->center.x + (motion->offset.x - anchor_->motion->x) / scale.x,
                                 anchor_->center.y + (motion->offset.y - anchor_->motion->y) / scale.y};
    std::optional<CameraFix> fix;
    if (white_box) {
        fix = CameraFix{*white_box, CameraSource::WhiteBox};
    } else if (border && (!predicted_ || std::hypot(border->x - predicted_->x, border->y - predicted_->y) <= kBorderAgreePx)) {
        fix = CameraFix{*border, CameraSource::Border};
    } else if (predicted_) {
        fix = CameraFix{*predicted_, CameraSource::Motion};
    }
    // 흰 사각형·테두리로 확인한 위치는 새 기준이다. 이동량은 그 순간의 누적을 함께 적어 두어야 이후 차이만 더할 수 있다.
    if (fix && fix->source != CameraSource::Motion) {
        Anchor anchor{fix->center, std::nullopt, 0};
        if (motion) {
            anchor.motion = motion->offset;
            anchor.epoch = motion->epoch;
        }
        anchor_ = anchor;
    }
    current_ = fix;
    return current_;
}

}  // namespace pi::decide
