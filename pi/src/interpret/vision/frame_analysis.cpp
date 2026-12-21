/*
 * [파일 개요] src/interpret/vision/frame_analysis.cpp
 * (앱으로서 설명) 프레임 판독의 구현입니다. 모드별 분기(classify_decoded)와 퇴각 창 판독(detect_retreat_overlay)이 여기 있고,
 *   미니맵 세부 판독은 minimap.cpp, 체력바는 battle_scene.cpp 에 맡깁니다.
 *   즉 이 파일은 판독 부품들을 "모드에 맞게 조합하는 지휘자" 입니다.
 * (개발지식을 위한 설명) 원본 Python 함수와 1:1 로 대응하도록 구조를 유지했습니다. 이식(porting) 프로젝트에서는 원본과의 대조 가능성이
 *   가독성만큼 중요합니다(문구까지 같게 두어 골든 테스트와 진단 로그를 비교할 수 있게 함).
 */
// 프레임 판독 구현입니다(원본 legacy/pi_app/frame_analysis.py).
#include "interpret/vision/frame_analysis.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>  // (언어/문법 설명) 정수용 std::abs
#include <vector>

#include <opencv2/imgcodecs.hpp>  // (언어/문법 설명) cv::imdecode(메모리의 JPEG/PNG 를 Mat 으로)
#include <opencv2/imgproc.hpp>

#include "common/screen_geometry.hpp"
#include "interpret/vision/battle_scene.hpp"
#include "interpret/vision/border_match.hpp"
#include "interpret/vision/camera_motion.hpp"
#include "interpret/vision/color_detector.hpp"
#include "interpret/vision/minimap.hpp"
#include "interpret/vision/numpy_like.hpp"

namespace pi::interpret::vision {
namespace {

// kOverlayLeft·kOverlayTop·kOverlayRight·kOverlayBottom 은 퇴각 대화상자가 들어갈 수 있는 중앙 영역입니다(frame 픽셀, 오른쪽·아래 배타).
// 이 영역만 회색조로 바꿔 테두리 대비를 재므로 전체 프레임 변환 비용을 들이지 않는다.
// (언어/문법 설명) constexpr: 컴파일 시점에 값이 정해지는 상수. #define 과 달리 타입과 범위(scope)가 있다
constexpr int kOverlayLeft = 530;
constexpr int kOverlayTop = 232;
constexpr int kOverlayRight = 750;
constexpr int kOverlayBottom = 425;

/*
 * (앱으로서 설명) 퇴각 창 판독용 도우미 클래스입니다. 중앙 영역을 한 번만 회색조로 바꿔 두고, "이 위치에 가로/세로 테두리 선이 있는가" 를
 *   여러 번 물어볼 수 있게 합니다.
 * (개발지식을 위한 설명) 테두리 검출 = 인접 픽셀 밝기 차이(1차 미분, 에지)가 큰 곳. 선이 1~2px 어긋나도 잡도록 여섯 줄을 훑어 최댓값을 쓰고,
 *   각 줄에서는 구간 전체의 "중앙값" 을 써서 선이 구간 대부분에 이어져 있어야만 큰 값이 나오게 합니다(글자 몇 개의 에지는 무시).
 * (언어/문법 설명) explicit 생성자: cv::Mat 이 OverlayGray 로 몰래(암시적으로) 변환되는 것을 막습니다.
 *   멤버 함수 뒤의 const 는 이 함수가 gray_ 를 바꾸지 않음을 뜻합니다. 멤버 이름 끝의 _ 는 이 코드베이스의 멤버 변수 표기 관례입니다.
 */
// OverlayGray 는 퇴각 판독용 중앙 영역 회색조 영상과 테두리 대비 계산입니다.
// Python 의 내부 함수 horizontal·vertical 이 같은 회색조 영상을 공유하므로 한 객체로 묶는다.
class OverlayGray {
public:
    explicit OverlayGray(const cv::Mat& frame) {
        cv::cvtColor(frame(cv::Range(kOverlayTop, kOverlayBottom), cv::Range(kOverlayLeft, kOverlayRight)), gray_,
                     cv::COLOR_BGR2GRAY);  // (개발지식을 위한 설명) 3채널을 밝기 1채널로. 색이 아니라 경계만 보므로 회색조로 충분하다
    }

    // horizontal 은 y 줄 근처 x1~x2 구간 가로 테두리의 세로 밝기 변화 크기입니다.
    // 선이 한두 픽셀 밀려도 잡도록 y-2~y+3 여섯 줄의 인접 차이를 보고, 열마다의 중앙값으로 선이 구간 대부분에 이어져야 크게 나오게 한다.
    double horizontal(int y, int x1, int x2) const {
        const Span rows = slice(y - kOverlayTop - 2, y - kOverlayTop + 4, gray_.rows);  // (개발지식을 위한 설명) frame 좌표를 중앙 영역 기준 좌표로 바꾼다
        const Span cols = slice(x1 - kOverlayLeft, x2 - kOverlayLeft, gray_.cols);
        double best = 0;
        bool first = true;
        std::vector<int> diffs(cols.size());  // (언어/문법 설명) vector(n): 원소 n 개를 0 으로 채워 만든다
        for (int r = rows.begin; r + 1 < rows.end; ++r) {
            const auto* a = gray_.ptr<std::uint8_t>(r);
            const auto* b = gray_.ptr<std::uint8_t>(r + 1);
            for (int c = cols.begin; c < cols.end; ++c) diffs[c - cols.begin] = std::abs(int(b[c]) - int(a[c]));  // (언어/문법 설명) uint8_t 끼리 빼면 음수가 표현되지 않으므로 int 로 바꾼 뒤 뺀다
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
    cv::Mat gray_;  // (언어/문법 설명) cv::Mat 은 참조 계수 방식으로 픽셀 버퍼를 공유하는 핸들이다. 복사해도 픽셀은 복사되지 않는다(clone 이 깊은 복사)
};

// is_frame_size 는 디코드한 프레임이 판독 기준 크기(1280×720, 3채널)인지 돌려줍니다.
// 다른 크기에서는 고정 ROI 좌표가 엉뚱한 곳을 읽으므로 판독 전에 거른다.
bool is_frame_size(const cv::Mat& frame) {
    return !frame.empty() && frame.cols == common::kFrameWidth && frame.rows == common::kFrameHeight &&
           frame.type() == CV_8UC3;  // (언어/문법 설명) CV_8UC3: 8비트 부호 없는 3채널(BGR) 이미지 타입
}

// join_directions 는 방향 목록을 '·' 로 잇습니다(Python '·'.join).
// 배치 표시 문구 '상대 3·6시' 를 Python 과 같게 만들려고 둔다.
std::string join_directions(const std::vector<int>& directions) {
    std::string text;
    for (std::size_t i = 0; i < directions.size(); ++i) {
        if (i) text += "·";  // (언어/문법 설명) 첫 원소(i==0)가 아니면 구분자를 앞에 붙인다. 소스가 UTF-8 이라 "·" 는 여러 바이트 문자열이다
        text += std::to_string(directions[i]);
    }
    return text;
}

// kPortraitLeft 는 초상화 칸의 왼쪽 끝 x, kPortraitFirstBottom·kPortraitPitch 는 첫 칸 아래 테두리 y 와 칸 간격입니다(frame 픽셀).
// 초상화는 일반 필드 왼쪽 위에 항상 같은 자리에 그려져 고정 좌표로 읽는다(1920 기준 x 246~366, y 8~690).
constexpr int kPortraitLeft = 164;
constexpr double kPortraitFirstBottom = 36;
constexpr double kPortraitPitch = 38.55;

// portrait_bottom 은 slot 번째 칸의 아래 테두리 y 입니다.
// 칸 간격이 소수라 누적 오차를 피하기 위해 각 칸의 좌표를 따로 반올림한다.
int portrait_bottom(int slot) { return cvRound(kPortraitFirstBottom + slot * kPortraitPitch); }

// 초상화는 항상 켜져 있다. 테두리 대비와 관계없이 모든 칸을 측정한다.
msg::PortraitReading read_portraits(const cv::Mat& view) {
    msg::PortraitReading reading;
    for (int slot = 0; slot < msg::kPortraitSlots; ++slot) {
        const int bar_width = slot == 0 ? 80 : 68;
        const cv::Rect face(kPortraitLeft + 7, portrait_bottom(slot) - 22, bar_width - 14, 18);
        const cv::Scalar bgr = cv::mean(view(face));
        reading.brightness[slot] = 0.114 * bgr[0] + 0.587 * bgr[1] + 0.299 * bgr[2];
    }
    return reading;
}

}  // namespace

// (언어/문법 설명) enum class 에 대한 switch. 모든 값을 case 로 나열하면 값이 추가될 때 컴파일러(-Wall)가 누락을 경고해 준다
std::string retreat_text(msg::RetreatOverlay overlay) {
    switch (overlay) {
        case msg::RetreatOverlay::Menu: return kRetreatMenu;  // (언어/문법 설명) const char* 가 std::string 으로 암시적 변환되어 반환된다
        case msg::RetreatOverlay::Dialog: return kRetreatDialog;
        case msg::RetreatOverlay::NoOverlay: return kRetreatNoOverlay;
        case msg::RetreatOverlay::Unknown: break;
    }
    return {};  // (언어/문법 설명) {} 로 반환 타입의 기본값(빈 문자열)을 만든다
}

/*
 * (앱으로서 설명) 퇴각 단계 확인. 결과 Dialog(확인창) → 판단 계층이 Enter 를, Menu(시스템 메뉴) → 퇴각 항목 클릭을 보냅니다.
 * (개발지식을 위한 설명) 판정 순서가 중요합니다. 확인창은 메뉴 위에 겹쳐 그려질 수 있어, 메뉴부터 보면 확인창을 놓칩니다.
 *   각 선의 대비 중 "최솟값" 이 임계값을 넘어야 통과(AND 조건)하도록 std::min 으로 묶었습니다.
 * (언어/문법 설명) for (int y : {389, 405}) 는 중괄호 목록(std::initializer_list)을 도는 범위 기반 for 문입니다.
 */
msg::RetreatOverlay detect_retreat_overlay(const cv::Mat& frame) {
    const OverlayGray g(frame);
    // 확인창은 열린 시스템 메뉴 위에 겹쳐 그려질 수 있으므로 확인창을 먼저 검사한다.
    // 바깥 테두리 네 변(y=300·419, x=535·744)과 아래쪽 두 칸(x=614·684 에서 폭 42, y=389·405 의 가로선)이 모두 대비 50 이상이어야 한다.
    const double outline = std::min({g.horizontal(300, 553, 724), g.horizontal(419, 553, 724),
                                     g.vertical(535, 309, 408), g.vertical(744, 309, 408)});
    if (outline >= 50) {
        double buttons = 1e9;  // (개발지식을 위한 설명) 최솟값을 구하기 위한 충분히 큰 시작값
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

/*
 * (앱으로서 설명) 받은 JPEG 를 BGR 이미지로 디코드합니다. 디코드가 실패하면 빈 Mat 이 되고, classify_decoded 가 해상도 사유 문구를 남깁니다.
 * (언어/문법 설명) cv::Mat(1, n, CV_8U, ptr) 은 기존 메모리를 감싸는 "복사 없는" 1×n 행렬입니다. OpenCV API 가 non-const 포인터를 받아서
 *   const_cast 로 const 를 떼지만, imdecode 는 입력을 읽기만 하므로 안전합니다.
 */
FrameAnalysis classify_battle_frame(const std::vector<std::uint8_t>& jpeg, msg::ReadingMode mode, double hp_center_offset,
                                    const std::optional<msg::ColorDetectParams>& color) {
    cv::Mat frame;
    if (!jpeg.empty()) {
        frame = cv::imdecode(cv::Mat(1, static_cast<int>(jpeg.size()), CV_8U, const_cast<std::uint8_t*>(jpeg.data())),
                             cv::IMREAD_COLOR);  // (언어/문법 설명) IMREAD_COLOR: 항상 3채널 BGR 로 디코드
    }
    return classify_decoded(frame, mode, hp_center_offset, color);
}

/*
 * (앱으로서 설명) 모드별 판독 분기입니다.
 *   - Camera/Retreat: 미니맵 ROI 에서 observe_camera(시야 중앙·부대 점). Retreat 면 퇴각 창까지, Camera 면 체력바까지 본다.
 *   - Pattern(그 외): analyze_roi 로 배치(me/others)를 읽고, 맞으면 배치 번호 문구와 내 부대 점까지 확인한다.
 *     내 부대 점이 없으면 "검출 대기" 로 남겨 다음 프레임을 기다린다(조준 기준이 내 부대 중심이기 때문).
 * (개발지식을 위한 설명) MinimapCache: 같은 ROI 에서 흰 사각형 후보·마름모 마스크를 한 번만 계산해 analyze_roi 와 observe_camera 가 나눠 씁니다(중복 계산 제거).
 * (언어/문법 설명) .clone() 은 픽셀까지 복사하는 깊은 복사입니다. 이후 판독이 ROI 를 연속 메모리로 다루고 원본 frame 과 분리하려고 씁니다.
 *   std::move(camera) 는 camera 의 내용을 result.camera 로 "옮겨" 복사 비용을 줄입니다(이후 camera 는 쓰지 않는다).
 */
FrameAnalysis classify_decoded(const cv::Mat& frame, msg::ReadingMode mode, double hp_center_offset,
                               const std::optional<msg::ColorDetectParams>& color) {
    FrameAnalysis result;
    if (mode == msg::ReadingMode::Portraits && !frame.empty()) {
        cv::Mat view;
        if (is_frame_size(frame)) view = frame;
        else if (frame.type() == CV_8UC3 && std::abs(double(frame.cols)/frame.rows - 16.0/9.0) < 0.01)
            cv::resize(frame, view, cv::Size(1280,720), 0, 0, cv::INTER_AREA);
        else { result.detail = kResolutionReason; return result; }
        result.portraits = read_portraits(view);
        result.detail = "일반 필드 초상화 확인";
        return result;
    }
    if (!is_frame_size(frame)) {
        result.detail = kResolutionReason;
        return result;
    }
    // 색상 식별 모드는 배치 확정(Pattern) 때부터 배경 이동량을 잰다. 배치 확정 시야를 기준으로 첫 카메라 이동을 이어 추적하려고.
    if (color && color->phase_correlation && (mode == msg::ReadingMode::Pattern || mode == msg::ReadingMode::Camera))
        result.motion_gray = motion_gray(frame);
    if (mode == msg::ReadingMode::Camera || mode == msg::ReadingMode::Retreat) {
        // 전투 중에는 어두워진 부대 점도 찾도록 네 방향 모두를 dim 후보로 넘긴다. 퇴각 중에는 점이 필요 없다.
        std::vector<int> dims;
        if (mode == msg::ReadingMode::Camera) dims.assign(kSlotOrder.begin(), kSlotOrder.end());  // (언어/문법 설명) assign(first, last): 다른 컨테이너(여기선 std::array)의 범위로 내용을 바꾼다
        // kCameraX2(379) 는 처음 패턴 영역 끝(x=365)보다 넓다. 시야가 오른쪽 끝일 때 흰 사각형이 밖으로 나가기 때문이다.
        const cv::Mat roi = frame(cv::Range(kCropY1, kCropY2), cv::Range(kCropX1, kCameraX2));
        result.camera = observe_camera(roi, dims);  // (언어/문법 설명) optional 에 값을 대입하면 "값 있음" 상태가 된다
        if (mode == msg::ReadingMode::Retreat) {
            result.retreat = detect_retreat_overlay(frame);
            result.detail = retreat_text(result.retreat);
            return result;
        }
        if (color) {
            // 색상 식별 모드: 체력바 대신 색 묶음을 찾고, 흰 사각형이 없으면 테두리 매칭으로 시야 중심을 보충한다.
            if (!result.camera->center && color->border_match) {
                if (const auto match = match_box_border(roi, color->border_min_score)) {
                    result.camera->border_center = match->center;
                    result.camera->border_score = match->score;
                }
            }
            result.color = observe_color_scene(frame, *color);
            result.detail = result.camera->center          ? "미니맵 추적 중"
                            : result.camera->border_center ? "흰 사각형 미검출 · 테두리 매칭"
                                                           : "흰 사각형 미검출";
            return result;
        }
        result.scene = observe_battle_scene(frame, hp_center_offset);
        // Python 은 center 튜플의 참거짓을 보는데, 튜플은 비어 있지 않아 center 가 있으면 항상 참이다.
        result.detail = result.camera->center ? "미니맵 추적 중" : "흰 사각형 미검출";  // (언어/문법 설명) optional 의 -> 는 안의 값 멤버에 접근. center 자체도 optional 이라 bool 로 "있음" 을 검사한다
        return result;
    }
    const cv::Mat roi = frame(cv::Range(kCropY1, kCropY2), cv::Range(kCropX1, kCameraX2)).clone();
    const auto cache = make_cache(roi);
    const Detection detection = analyze_roi(roi, cache);
    if (detection.valid()) {
        std::vector<int> dims{*detection.me};  // (언어/문법 설명) *optional 로 값을 꺼낸다(값이 있다는 것을 valid() 가 보장)
        dims.insert(dims.end(), detection.others.begin(), detection.others.end());  // (언어/문법 설명) 다른 벡터의 원소를 끝에 이어 붙인다
        auto camera = observe_camera(roi, dims, cache);
        // 배치 번호는 상대 두 부대가 1~12번, 세 부대가 13~16번이다.
        const int number = pattern_number(*detection.me, detection.others);
        const std::string text = std::to_string(number) + "번 · 내 위치 " + std::to_string(*detection.me) + "시 / 상대 " +
                                 join_directions(detection.others) + "시";
        // observe_camera 가 상대 방향의 점을 못 찾았으면 analyze 의 군집 중심을 대신 넣어 후보군이 비지 않게 한다(setdefault).
        for (const auto& cluster : detection.clusters) {  // (언어/문법 설명) const auto& 로 원소를 복사 없이 읽는 범위 기반 for
            const auto direction = direction_at(cluster.x, cluster.y);
            if (direction && std::find(detection.others.begin(), detection.others.end(), *direction) !=
                                 detection.others.end()) {  // (언어/문법 설명) std::find 가 end() 가 아니면 "찾았다"
                camera.groups.try_emplace(*direction, std::vector<msg::PointF>{{cluster.x, cluster.y}});  // (언어/문법 설명) try_emplace: 키가 이미 있으면 아무것도 하지 않는다(Python dict.setdefault 와 같은 의미)
            }
        }
        result.direction = detection.me;
        const auto allies = camera.groups.find(*detection.me);  // (언어/문법 설명) map::find 는 반복자를 돌려준다. ->first 가 키, ->second 가 값
        // 내 부대 점이 없으면 조준 기준(내 부대 중심)을 못 정하므로 배치를 확정하지 않고 다음 프레임을 기다린다.
        if (allies == camera.groups.end() || allies->second.empty()) {
            result.detail = "전투 패턴 확인 · 내 부대 점 검출 대기";
            result.camera = std::move(camera);
            return result;
        }
        result.pattern = msg::PatternReading{text, detection.me, detection.others, allies->second, false};  // (앱으로서 설명) 마지막 false 는 예외 배치가 아님을 뜻한다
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
