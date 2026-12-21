// 색상 식별 모드의 시야 중심 추정 구현입니다(camera_tracker.hpp 설명 참고).
#include "decide/camera_tracker.hpp"

#include <cmath>

namespace pi::decide {

const char* camera_source_name(CameraSource source) {
    switch (source) {
        case CameraSource::WhiteBox: return "white_box";
        case CameraSource::Border: return "border";
        case CameraSource::Motion: return "motion";
        case CameraSource::DeadReckoning: return "dead_reckoning";
        case CameraSource::None: break;
    }
    return "none";
}

void CameraTracker::add_command(const msg::PointF& delta) {
    dead_ = {dead_.x + delta.x, dead_.y + delta.y};
}

void CameraTracker::mark_unknown() {
    if (anchor_) anchor_->unknown = true;
}

std::optional<CameraFix> CameraTracker::update(double stamp, const std::optional<msg::PointF>& white_box,
                                               const std::optional<msg::PointF>& border,
                                               const std::optional<msg::CameraMotion>& motion, const msg::PointF& scale) {
    if (stamp <= stamp_) return current_;
    stamp_ = stamp;
    predicted_.reset();
    // 건너뛴 프레임(current=false)의 누적은 마지막으로 잰 시점의 값이라 지금 위치를 말하지 않는다.
    const bool motion_now = motion && motion->current && scale.x > 0 && scale.y > 0;
    CameraSource predicted_source = CameraSource::None;
    if (anchor_ && anchor_->motion && motion_now && motion->epoch == anchor_->epoch) {
        predicted_ = msg::PointF{anchor_->center.x + (motion->offset.x - anchor_->motion->x) / scale.x,
                                 anchor_->center.y + (motion->offset.y - anchor_->motion->y) / scale.y};
        predicted_source = CameraSource::Motion;
    } else if (anchor_ && !anchor_->unknown) {
        // 이동량을 못 이어 쓰면 확인 위치 + 그 뒤 끝난 방향키 입력의 추정 이동으로 버틴다.
        predicted_ = msg::PointF{anchor_->center.x + dead_.x, anchor_->center.y + dead_.y};
        predicted_source = CameraSource::DeadReckoning;
    }
    std::optional<CameraFix> fix;
    if (white_box) {
        fix = CameraFix{*white_box, CameraSource::WhiteBox};
    } else if (border && (!predicted_ || std::hypot(border->x - predicted_->x, border->y - predicted_->y) <= kBorderAgreePx)) {
        fix = CameraFix{*border, CameraSource::Border};
    } else if (predicted_) {
        fix = CameraFix{*predicted_, predicted_source};
    }
    // 확인한 위치(흰 사각형·테두리·이어진 이동량)는 새 기준이다. 방향키 추정은 기준을 바꾸지 않고 쌓아 두되,
    // 이 프레임의 이동량 누적이 지금 시점 값이면(새 epoch 의 시작 등) 그 누적과 함께 기준으로 삼아 끊긴 이동량을 다시 잇는다.
    if (fix && (fix->source != CameraSource::DeadReckoning || motion_now)) {
        Anchor anchor{fix->center, std::nullopt, 0, false};
        if (motion_now) {
            anchor.motion = motion->offset;
            anchor.epoch = motion->epoch;
        }
        anchor_ = anchor;
        dead_ = {};
    }
    current_ = fix;
    return current_;
}

}  // namespace pi::decide
