// 프레임 판독 구현입니다(원본 legacy/pi_app/frame_analysis.py).
#include "interpret/vision/frame_analysis.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "common/screen_geometry.hpp"
#include "interpret/vision/battle_scene.hpp"
#include "interpret/vision/minimap.hpp"
#include "interpret/vision/numpy_like.hpp"

namespace pi::interpret::vision {
namespace {

// kOverlayLeft·kOverlayTop·kOverlayRight·kOverlayBottom 은 퇴각 대화상자가 들어갈 수 있는 중앙 영역입니다(frame 픽셀, 오른쪽·아래 배타).
// 이 영역만 회색조로 바꿔 테두리 대비를 재므로 전체 프레임 변환 비용을 들이지 않는다.
constexpr int kOverlayLeft = 530;
constexpr int kOverlayTop = 232;
constexpr int kOverlayRight = 750;
constexpr int kOverlayBottom = 425;

// OverlayGray 는 퇴각 판독용 중앙 영역 회색조 영상과 테두리 대비 계산입니다.
// Python 의 내부 함수 horizontal·vertical 이 같은 회색조 영상을 공유하므로 한 객체로 묶는다.
class OverlayGray {
public:
    explicit OverlayGray(const cv::Mat& frame) {
        cv::cvtColor(frame(cv::Range(kOverlayTop, kOverlayBottom), cv::Range(kOverlayLeft, kOverlayRight)), gray_,
                     cv::COLOR_BGR2GRAY);
    }

    // horizontal 은 y 줄 근처 x1~x2 구간 가로 테두리의 세로 밝기 변화 크기입니다.
    // 선이 한두 픽셀 밀려도 잡도록 y-2~y+3 여섯 줄의 인접 차이를 보고, 열마다의 중앙값으로 선이 구간 대부분에 이어져야 크게 나오게 한다.
    double horizontal(int y, int x1, int x2) const {
        const Span rows = slice(y - kOverlayTop - 2, y - kOverlayTop + 4, gray_.rows);
        const Span cols = slice(x1 - kOverlayLeft, x2 - kOverlayLeft, gray_.cols);
        double best = 0;
        bool first = true;
        std::vector<int> diffs(cols.size());
        for (int r = rows.begin; r + 1 < rows.end; ++r) {
            const auto* a = gray_.ptr<std::uint8_t>(r);
            const auto* b = gray_.ptr<std::uint8_t>(r + 1);
            for (int c = cols.begin; c < cols.end; ++c) diffs[c - cols.begin] = std::abs(int(b[c]) - int(a[c]));
            const double value = median(diffs);
            best = first ? value : std::max(best, value);
            first = false;
        }
        return best;
    }

    // vertical 은 x 열 근처 y1~y2 구간 세로 테두리의 가로 밝기 변화 크기입니다.
    // horizontal 과 같은 이유로 x-2~x+3 여섯 열을 보고, 행마다의 중앙값으로 짧은 잡음 대비를 무시한다.
    double vertical(int x, int y1, int y2) const {
        const Span rows = slice(y1 - kOverlayTop, y2 - kOverlayTop, gray_.rows);
        const Span cols = slice(x - kOverlayLeft - 2, x - kOverlayLeft + 4, gray_.cols);
        double best = 0;
        bool first = true;
        std::vector<int> diffs(rows.size());
        for (int c = cols.begin; c + 1 < cols.end; ++c) {
            for (int r = rows.begin; r < rows.end; ++r) {
                const auto* p = gray_.ptr<std::uint8_t>(r);
                diffs[r - rows.begin] = std::abs(int(p[c + 1]) - int(p[c]));
            }
            const double value = median(diffs);
            best = first ? value : std::max(best, value);
            first = false;
        }
        return best;
    }

private:
    cv::Mat gray_;
};

// is_frame_size 는 디코드한 프레임이 판독 기준 크기(1280×720, 3채널)인지 돌려줍니다.
// 다른 크기에서는 고정 ROI 좌표가 엉뚱한 곳을 읽으므로 판독 전에 거른다.
bool is_frame_size(const cv::Mat& frame) {
    return !frame.empty() && frame.cols == common::kFrameWidth && frame.rows == common::kFrameHeight &&
           frame.type() == CV_8UC3;
}

// join_directions 는 방향 목록을 '·' 로 잇습니다(Python '·'.join).
// 배치 표시 문구 '상대 3·6시' 를 Python 과 같게 만들려고 둔다.
std::string join_directions(const std::vector<int>& directions) {
    std::string text;
    for (std::size_t i = 0; i < directions.size(); ++i) {
        if (i) text += "·";
        text += std::to_string(directions[i]);
    }
    return text;
}

}  // namespace

std::string retreat_text(msg::RetreatOverlay overlay) {
    switch (overlay) {
        case msg::RetreatOverlay::Menu: return kRetreatMenu;
        case msg::RetreatOverlay::Dialog: return kRetreatDialog;
        case msg::RetreatOverlay::NoOverlay: return kRetreatNoOverlay;
        case msg::RetreatOverlay::Unknown: break;
    }
    return {};
}

msg::RetreatOverlay detect_retreat_overlay(const cv::Mat& frame) {
    const OverlayGray g(frame);
    // 확인창은 열린 시스템 메뉴 위에 겹쳐 그려질 수 있으므로 확인창을 먼저 검사한다.
    // 바깥 테두리 네 변(y=300·419, x=535·744)과 아래쪽 두 칸(x=614·684 에서 폭 42, y=389·405 의 가로선)이 모두 대비 50 이상이어야 한다.
    const double outline = std::min({g.horizontal(300, 553, 724), g.horizontal(419, 553, 724),
                                     g.vertical(535, 309, 408), g.vertical(744, 309, 408)});
    if (outline >= 50) {
        double buttons = 1e9;
        for (int y : {389, 405}) {
            for (int x : {614, 684}) buttons = std::min(buttons, g.horizontal(y, x, x + 42));
        }
        if (buttons >= 50) return msg::RetreatOverlay::Dialog;
    }
    // 시스템 메뉴: y=236·258 의 가로선 두 개, y=274~351 의 가로선 네 개, x=573·708 의 세로 테두리.
    // 각각 제목 띠·메뉴 항목 구분선·좌우 테두리로 보인다. 임계값은 확인창보다 높다(60·65·45).
    const double title = std::min(g.horizontal(236, 590, 689), g.horizontal(258, 590, 689));
    if (title >= 60) {
        double items = 1e9;
        for (int y : {274, 300, 326, 351}) items = std::min(items, g.horizontal(y, 602, 676));
        if (items >= 65 && std::min(g.vertical(573, 264, 348), g.vertical(708, 264, 348)) >= 45) {
            return msg::RetreatOverlay::Menu;
        }
    }
    return msg::RetreatOverlay::NoOverlay;
}

FrameAnalysis classify_battle_frame(const std::vector<std::uint8_t>& jpeg, msg::ReadingMode mode) {
    cv::Mat frame;
    if (!jpeg.empty()) {
        frame = cv::imdecode(cv::Mat(1, static_cast<int>(jpeg.size()), CV_8U, const_cast<std::uint8_t*>(jpeg.data())),
                             cv::IMREAD_COLOR);
    }
    return classify_decoded(frame, mode);
}

FrameAnalysis classify_decoded(const cv::Mat& frame, msg::ReadingMode mode) {
    FrameAnalysis result;
    if (!is_frame_size(frame)) {
        result.detail = kResolutionReason;
        return result;
    }
    if (mode == msg::ReadingMode::Camera || mode == msg::ReadingMode::Retreat) {
        // 전투 중에는 어두워진 부대 점도 찾도록 네 방향 모두를 dim 후보로 넘긴다. 퇴각 중에는 점이 필요 없다.
        std::vector<int> dims;
        if (mode == msg::ReadingMode::Camera) dims.assign(kSlotOrder.begin(), kSlotOrder.end());
        // kCameraX2(379) 는 처음 패턴 영역 끝(x=365)보다 넓다. 시야가 오른쪽 끝일 때 흰 사각형이 밖으로 나가기 때문이다.
        const cv::Mat roi = frame(cv::Range(kCropY1, kCropY2), cv::Range(kCropX1, kCameraX2));
        result.camera = observe_camera(roi, dims);
        if (mode == msg::ReadingMode::Retreat) {
            result.retreat = detect_retreat_overlay(frame);
            result.detail = retreat_text(result.retreat);
            return result;
        }
        result.scene = observe_battle_scene(frame);
        // Python 은 center 튜플의 참거짓을 보는데, 튜플은 비어 있지 않아 center 가 있으면 항상 참이다.
        result.detail = result.camera->center ? "미니맵 추적 중" : "흰 사각형 미검출";
        return result;
    }
    const cv::Mat roi = frame(cv::Range(kCropY1, kCropY2), cv::Range(kCropX1, kCameraX2)).clone();
    const auto cache = make_cache(roi);
    const Detection detection = analyze_roi(roi, cache);
    if (detection.valid()) {
        std::vector<int> dims{*detection.me};
        dims.insert(dims.end(), detection.others.begin(), detection.others.end());
        auto camera = observe_camera(roi, dims, cache);
        // 배치 번호는 허용 배치 12개를 (내 방향, 상대 방향들) 오름차순으로 정렬한 1부터의 순번이다.
        const int number = pattern_number(*detection.me, detection.others);
        const std::string text = std::to_string(number) + "번 · 내 위치 " + std::to_string(*detection.me) + "시 / 상대 " +
                                 join_directions(detection.others) + "시";
        // observe_camera 가 상대 방향의 점을 못 찾았으면 analyze 의 군집 중심을 대신 넣어 후보군이 비지 않게 한다(setdefault).
        for (const auto& cluster : detection.clusters) {
            const auto direction = direction_at(cluster.x, cluster.y);
            if (direction && std::find(detection.others.begin(), detection.others.end(), *direction) !=
                                 detection.others.end()) {
                camera.groups.try_emplace(*direction, std::vector<msg::PointF>{{cluster.x, cluster.y}});
            }
        }
        result.direction = detection.me;
        const auto allies = camera.groups.find(*detection.me);
        // 내 부대 점이 없으면 조준 기준(내 부대 중심)을 못 정하므로 배치를 확정하지 않고 다음 프레임을 기다린다.
        if (allies == camera.groups.end() || allies->second.empty()) {
            result.detail = "전투 패턴 확인 · 내 부대 점 검출 대기";
            result.camera = std::move(camera);
            return result;
        }
        result.pattern = msg::PatternReading{text, detection.me, detection.others, allies->second, false};
        result.detail = "미니맵 판독 완료";
        result.camera = std::move(camera);
        return result;
    }
    result.camera = observe_camera(roi, {}, cache);
    // 내 위치는 읽혔지만 허용 배치가 아니면 '예외 패턴' 접두어를 붙인다. 해석기가 이 접두어로 예외 배치 확인을 시작한다.
    if (detection.me) {
        result.detail = "예외 패턴 · " + detection.reason;
        result.direction = detection.me;
        return result;
    }
    result.detail = detection.reason;
    return result;
}

}  // namespace pi::interpret::vision
