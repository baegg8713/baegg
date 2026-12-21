// 색상 식별 모드의 시야 중심(미니맵 px) 추정입니다(new_battel_logic.md §6·§8·§9-3).
// 전투 패턴을 읽은 뒤에는 흰 사각형을 못 찾아도 전투가 이어져야 해서, 단서를 우선순위대로 합친다:
//   1) 흰 사각형 중심(find_white_boxes) 2) 고정 크기 테두리 매칭 3) 마지막 확인 위치 + 배경 이동량(Phase Correlation) 누적
//   4) 마지막 확인 위치 + 그 뒤 보낸 방향키 × 학습 속도(이동량을 못 재는 동안의 예비 수단).
// 위치를 확인할 때마다 그 순간의 이동량 누적을 기준(anchor)으로 다시 잡아, 오차가 쌓이지 않게 한다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "messages/frame.hpp"

namespace pi::decide {

// CameraSource 는 시야 중심을 어디서 얻었는지입니다.
// 진단 기록과 학습 조건(믿을 만한 위치에서만 학습)에 쓰려고 구분한다.
enum class CameraSource { None, WhiteBox, Border, Motion, DeadReckoning };

// camera_source_name 은 진단 기록·화면 문구용 이름입니다('white_box'·'border'·'motion'·'dead_reckoning'·'none').
// trace.jsonl 에서 어느 단서로 조준했는지 바로 거를 수 있게 영어 키로 남긴다.
const char* camera_source_name(CameraSource source);

// kBorderAgreePx 는 테두리 매칭 결과를 예측 위치와 비교할 때 허용하는 거리(미니맵 px)입니다.
// 테두리 매칭이 부대 점 줄을 사각형으로 착각하면 예측과 크게 어긋나므로, 예측이 있을 때는 이 안일 때만 믿는다.
inline constexpr double kBorderAgreePx = 6.0;

// CameraFix 는 한 프레임에서 정한 시야 중심과 그 근거입니다.
// 판단(투영·시점 이동)과 진단이 같은 값을 쓰게 묶어 둔다.
struct CameraFix {
    msg::PointF center;
    CameraSource source = CameraSource::None;
};

// CameraTracker 는 전투 하나 동안의 시야 중심 추정 상태(마지막 확인 위치, 그때의 이동량 누적, 그 뒤 보낸 방향키 이동)를 들고 있습니다.
// 프레임마다 단서가 달라도 이전 확인 위치를 이어 써야 흰 사각형이 없는 구간과 이동량이 끊긴 구간을 건널 수 있다.
class CameraTracker {
public:
    // update 는 프레임 하나의 단서로 시야 중심을 정합니다(같은 시각 이하의 프레임은 다시 계산하지 않고 이전 값을 돌려준다).
    // scale 은 미니맵 1px 의 frame px(설정 viewport_scale_x·y)이고, 이동량(frame px)을 미니맵 px 로 바꾸는 데 쓴다.
    std::optional<CameraFix> update(double stamp, const std::optional<msg::PointF>& white_box,
                                    const std::optional<msg::PointF>& border, const std::optional<msg::CameraMotion>& motion,
                                    const msg::PointF& scale);

    // add_command 는 끝난 방향키 입력이 시야를 옮겼을 양(미니맵 px, 누른 시간 × 학습 속도)을 더합니다.
    // 배경 이동량을 못 재는 동안에도 마지막 확인 위치에서 얼마나 옮겼는지 추정하려고 둔다.
    void add_command(const msg::PointF& delta);

    // mark_unknown 은 이동량을 알 수 없는 입력(시점 복귀 3→3, 속도를 모르는 화살표, 실패한 입력)이 끝났음을 알립니다.
    // 그 뒤로는 흰 사각형·테두리·이어진 이동량으로 다시 확인할 때까지 방향키 추정을 쓰지 않는다(틀린 위치로 조준하지 않게).
    void mark_unknown();

    // current 는 마지막으로 정한 시야 중심입니다(정하지 못했으면 비어 있음).
    // 같은 프레임을 여러 번 판단할 때 다시 계산하지 않게 둔다.
    const std::optional<CameraFix>& current() const { return current_; }

    // predicted 는 흰 사각형·테두리를 빼고 이동량·방향키만으로 본 지금 시야 중심입니다(없으면 비어 있음).
    // 진단 기록이 흰 사각형과 예측의 차이(이동량 측정 오차)를 남기는 데 쓴다.
    const std::optional<msg::PointF>& predicted() const { return predicted_; }

private:
    // Anchor 는 위치를 확인한 순간의 시야 중심과 그때의 이동량 누적입니다.
    // 이후 프레임의 누적에서 이 값을 빼면 확인 뒤 움직인 양만 남는다. motion 이 없으면 방향키 추정만 쓸 수 있다.
    struct Anchor {
        msg::PointF center;
        std::optional<msg::PointF> motion;
        std::uint64_t epoch = 0;
        bool unknown = false;   // 확인 뒤 이동량을 모르는 입력이 있었다
    };
    std::optional<Anchor> anchor_;
    msg::PointF dead_;          // 마지막 확인 뒤 끝난 방향키 입력의 추정 이동 합(미니맵 px)
    std::optional<CameraFix> current_;
    std::optional<msg::PointF> predicted_;
    double stamp_ = -1;
};

}  // namespace pi::decide
