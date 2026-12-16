/*
 * [파일 개요] src/interpret/vision/minimap.cpp
 * (앱으로서 설명) 미니맵 판독의 구현 파일입니다. 크게 세 부분입니다.
 *   1) 흰 시야 사각형 찾기(find_white_boxes, detect_white_box) → 내 방향(me)·시야 중앙.
 *   2) 진입 배치 판독(diamond_mask, detect_other_clusters, analyze_roi) → 상대 부대 방향(others)과 이상 사유.
 *   3) 전투 중 추적(observe_camera) → 방향별 개별 부대 점 좌표.
 *   모두 판독 스레드에서 프레임마다 불리며, 결과는 FrameInterpreter 를 거쳐 판단 계층(BattleCamera)으로 갑니다.
 * (개발지식을 위한 설명) 성능 메모: 픽셀 단위 루프는 행 포인터(ptr<T>(r))로 돌고, 행렬 전체 연산은 OpenCV 함수(형태학, 연결 성분)를 씁니다.
 *   numpy 의 벡터 연산을 C++ 에서는 "행 포인터 이중 루프" 로 옮기는 것이 흔한 방법입니다(캐시 친화적, 오버헤드 적음).
 * (언어/문법 설명) 이 파일에는 람다 즉시 실행으로 static 지역 변수 초기화, 구조적 바인딩(auto [a, b] = ...), 지역 익명 struct 배열,
 *   std::tuple, std::popcount(C++20) 같은 현대 C++ 문법이 많이 나옵니다.
 */
// 미니맵 판독 구현입니다(원본 legacy/detect_gersang_minimap.py).
// numpy 슬라이스·중앙값·평균의 의미를 그대로 옮겨, Python 과 좌표가 정확히 같게 한다.
#include "interpret/vision/minimap.hpp"

#include <algorithm>
#include <bit>      // (언어/문법 설명) std::popcount(켜진 비트 수 세기, C++20)
#include <cmath>
#include <cstdint>
#include <tuple>    // (언어/문법 설명) std::tuple: 여러 값을 묶어 반환할 때 쓰는 고정 크기 이종 묶음

#include <opencv2/imgproc.hpp>

#include "interpret/vision/numpy_like.hpp"

namespace pi::interpret::vision {
namespace {

// kDiamond 는 ROI 안 미니맵 마름모 내부를 찾을 탐색 다각형(꼭짓점, ROI 좌표)입니다.
// 장식 테두리 잡음을 점으로 세지 않도록 검은 내부만 고르는 출발 영역이다. 중심 (117, 61), 반폭 78, 반높이 43.
const std::vector<cv::Point> kDiamond{{117, 18}, {195, 61}, {117, 103}, {39, 61}};  // (언어/문법 설명) 위·오른쪽·아래·왼쪽 꼭짓점. 중첩 중괄호로 cv::Point 를 바로 만든다

/*
 * (앱으로서 설명) 상대 2~3부대 배치 16가지 목록입니다. 배치 번호(UI 의 'N번 · 내 위치 …')가 이 목록의 순번입니다.
 * (개발지식을 위한 설명) "처음 쓸 때 한 번만 계산하는 지연 초기화(lazy initialization)" 입니다. C++11 부터 함수 안 static 지역 변수의 초기화는
 *   스레드 안전이 보장됩니다(magic statics).
 * (언어/문법 설명) [] { ... }() 는 람다를 만들자마자 호출(IIFE)하는 관용구입니다. 복잡한 계산 결과로 const 변수를 초기화할 때 씁니다.
 *   반환 타입이 const 참조(&)라 호출할 때마다 목록을 복사하지 않습니다. std::pair 는 비교 연산자가 있어 std::sort 로 사전순 정렬됩니다.
 */
// allowed_patterns 는 허용 배치 16가지를 번호순으로 담은 목록입니다.
// 패턴 번호(1부터)가 이 순서의 순번이라 Python sorted(ALLOWED) 와 같은 순서여야 한다.
const std::vector<std::pair<int, std::vector<int>>>& allowed_patterns() {
    static const std::vector<std::pair<int, std::vector<int>>> patterns = [] {
        std::vector<std::pair<int, std::vector<int>>> result;
        for (int me : kSlotOrder) {
            std::vector<int> rest;
            for (int d : kSlotOrder) {
                if (d != me) rest.push_back(d);
            }
            for (std::size_t i = 0; i < rest.size(); ++i) {
                for (std::size_t j = i + 1; j < rest.size(); ++j) result.push_back({me, {rest[i], rest[j]}});
            }
        }
        std::sort(result.begin(), result.end());
        // Keep the two-opponent pattern numbers 1–12; append the four larger openings.
        for (int me : kSlotOrder) {
            std::vector<int> others;
            for (int direction : kSlotOrder)
                if (direction != me) others.push_back(direction);
            result.emplace_back(me, others);
        }
        return result;
    }();
    return patterns;
}

// min_max_channels 는 BGR 픽셀마다 세 채널의 최솟값·최댓값 영상을 만듭니다.
// 흰색·검은색·채도 판정이 모두 이 두 값으로 정의되어(numpy roi.min/max(axis=2)) 한 번에 계산한다.
// (개발지식을 위한 설명) 채도의 간이 지표 = 최대 채널 - 최소 채널(chroma). 흰색/회색은 이 값이 작고, 색 점은 크다. HSV 변환보다 싸다
// (언어/문법 설명) 출력 인자를 non-const 참조(cv::Mat&)로 받아 호출자의 Mat 에 결과를 채운다
void min_max_channels(const cv::Mat& roi, cv::Mat& low, cv::Mat& high) {
    low.create(roi.size(), CV_8U);  // (언어/문법 설명) create: 크기·타입이 이미 같으면 재할당하지 않고, 다르면 새 버퍼를 잡는다(내용은 초기화되지 않음)
    high.create(roi.size(), CV_8U);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* p = roi.ptr<cv::Vec3b>(r);
        auto* lo = low.ptr<std::uint8_t>(r);
        auto* hi = high.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) {
            lo[c] = std::min({p[c][0], p[c][1], p[c][2]});
            hi[c] = std::max({p[c][0], p[c][1], p[c][2]});
        }
    }
}

// any_count 는 mask 의 [rows)×[cols) 구역에서 흰 픽셀이 하나라도 있는 열(또는 행)의 수와 그 구역의 열(또는 행) 수를 돌려줍니다.
// numpy 의 np.count_nonzero(np.any(edge > 0, axis=0)) 와 edge.shape[1] 를 옮긴 것이다. per_row 면 전치한 경우(세로 변)다.
// (언어/문법 설명) 반환 타입 std::tuple<int, int, bool>: 호출 쪽은 const auto [count, length, nonempty] = any_count(...) 처럼 구조적 바인딩으로 받는다
std::tuple<int, int, bool> any_count(const cv::Mat& mask, Span rows, Span cols, bool per_row) {
    const bool empty = rows.size() == 0 || cols.size() == 0;
    const int outer = per_row ? rows.size() : cols.size();
    int count = 0;
    if (!empty) {
        if (per_row) {
            for (int r = rows.begin; r < rows.end; ++r) {
                const auto* p = mask.ptr<std::uint8_t>(r);
                for (int c = cols.begin; c < cols.end; ++c) {
                    if (p[c]) { ++count; break; }  // (언어/문법 설명) break 는 가장 안쪽 for 만 빠져나간다. 흰 픽셀이 하나라도 있으면 이 행은 "있음"
                }
            }
        } else {
            for (int c = cols.begin; c < cols.end; ++c) {
                for (int r = rows.begin; r < rows.end; ++r) {
                    if (mask.at<std::uint8_t>(r, c)) { ++count; break; }  // (언어/문법 설명) at<T>(행, 열): 한 픽셀을 읽는 범용 접근자(디버그 빌드에서 범위 검사)
                }
            }
        }
    }
    return {count, outer, !empty};  // (언어/문법 설명) 중괄호로 tuple 을 만들어 반환(반환 타입에서 추론)
}

}  // namespace

cv::Point slot_center(int direction) {
    switch (direction) {
        case 3: return {176, 61};
        case 6: return {117, 86};
        case 9: return {59, 61};
        case 12: return {117, 31};
        default: return {0, 0};
    }
}

std::vector<std::string> side_names(unsigned sides) {
    std::vector<std::string> names;
    if (sides & kBottom) names.emplace_back("bottom");  // (언어/문법 설명) emplace_back: 인자로 원소를 벡터 안에서 바로 생성(push_back 은 만들어진 객체를 넣는다). 알파벳 순서로 넣어 정렬된 결과가 된다
    if (sides & kLeft) names.emplace_back("left");
    if (sides & kRight) names.emplace_back("right");
    if (sides & kTop) names.emplace_back("top");
    return names;
}

int pattern_number(int me, const std::vector<int>& others) {
    const auto& patterns = allowed_patterns();
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (patterns[i].first == me && patterns[i].second == others) return static_cast<int>(i) + 1;
    }
    return 0;
}

// (언어/문법 설명) Detection::valid 처럼 "클래스이름::멤버" 로 헤더에서 선언한 멤버 함수를 .cpp 에서 정의한다
bool Detection::valid() const {
    return me.has_value() && pattern_number(*me, others) != 0 && reason.empty();
}

std::string Detection::output() const {
    if (!valid()) return "이상패턴";
    std::string text = "me: " + std::to_string(*me) + ", other: ";
    for (std::size_t i = 0; i < others.size(); ++i) {
        if (i) text += ",";
        text += std::to_string(others[i]);
    }
    return text;
}

std::optional<int> direction_at(double x, double y) {
    const double dx = (x - 117) / 78;
    const double dy = (y - 61) / 43;
    if (std::max(std::abs(dx), std::abs(dy)) < 0.35) return std::nullopt;  // (언어/문법 설명) std::nullopt: "값 없음" optional
    if (std::abs(dx) > std::abs(dy)) return dx > 0 ? 3 : 9;
    return dy > 0 ? 6 : 12;
}

/*
 * (앱으로서 설명) 흰 시야 사각형 후보 찾기. 결과 후보가 정확히 하나면 내 방향(me)과 시야 중앙을 정할 수 있습니다.
 * (개발지식을 위한 설명) 방향성 열림(opening) 기법: 1×22 커널로 열면 "가로로 22px 이상 이어진 선" 만, 20×1 커널로 열면 "세로 선" 만 남습니다.
 *   둘을 합친 뒤 5×5 닫힘으로 모서리를 이어 사각형 하나의 연결 성분으로 만듭니다. 이후 변 검사(edges 배열)로 진짜 선이 있는 변을 셉니다.
 */
std::vector<WhiteBox> find_white_boxes(const cv::Mat& roi) {
    cv::Mat low, high;
    min_max_channels(roi, low, high);
    cv::Mat white(roi.size(), CV_8U);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* lo = low.ptr<std::uint8_t>(r);
        const auto* hi = high.ptr<std::uint8_t>(r);
        auto* w = white.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) w[c] = (lo[c] >= 130 && hi[c] - lo[c] <= 55) ? 255 : 0;
    }
    cv::morphologyEx(white, white, cv::MORPH_CLOSE, cv::Mat::ones(3, 3, CV_8U));
    // 가로 22px·세로 20px 이상 이어진 선만 남겨 점·글자 같은 작은 흰 잡음을 지운다.
    cv::Mat horizontal, vertical, lines;
    cv::morphologyEx(white, horizontal, cv::MORPH_OPEN, cv::Mat::ones(1, 22, CV_8U));
    cv::morphologyEx(white, vertical, cv::MORPH_OPEN, cv::Mat::ones(20, 1, CV_8U));
    cv::morphologyEx(horizontal | vertical, lines, cv::MORPH_CLOSE, cv::Mat::ones(5, 5, CV_8U));  // (언어/문법 설명) horizontal | vertical 은 OpenCV 의 행렬 표현식(MatExpr). 함수 인자로 넘길 때 실제 Mat 으로 계산된다
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(lines, labels, stats, centroids, 8);
    const int height = white.rows;
    const int width = white.cols;
    std::vector<WhiteBox> boxes;
    for (int i = 1; i < n; ++i) {
        const int x = stats.at<int>(i, cv::CC_STAT_LEFT);
        const int y = stats.at<int>(i, cv::CC_STAT_TOP);
        const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
        int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
        // 시야 사각형 크기(약 64×45)에서 크게 벗어난 연결 성분은 버린다.
        if (!(45 <= w && w <= 70 && 30 <= h && h <= 50)) continue;
        // 닫힘 연산으로 생긴 형태가 아니라 실제 흰 선이 3변 이상인지 확인한다.
        // 변 길이의 55% 이상에서 흰 픽셀이 보이면 그 변이 있다고 본다(JPEG 로 끊긴 선 허용).
        unsigned sides = 0;
        // (언어/문법 설명) 이름 없는 지역 struct 의 배열을 바로 선언·초기화했다. 네 변의 검사 영역을 표(table)로 만들어 같은 루프로 처리하는 기법
        const struct {
            unsigned bit;
            Span rows, cols;
            bool per_row;
        } edges[] = {
            {kTop, slice(std::max(0, y - 1), std::min(height, y + 3), height), slice(x + 3, x + w - 3, width), false},
            {kBottom, slice(std::max(0, y + h - 3), std::min(height, y + h + 1), height), slice(x + 3, x + w - 3, width),
             false},
            {kLeft, slice(y + 3, y + h - 3, height), slice(std::max(0, x - 1), std::min(width, x + 3), width), true},
            {kRight, slice(y + 3, y + h - 3, height), slice(std::max(0, x + w - 3), std::min(width, x + w + 1), width),
             true},
        };
        for (const auto& edge : edges) {
            const auto [count, length, nonempty] = any_count(white, edge.rows, edge.cols, edge.per_row);  // (언어/문법 설명) 구조적 바인딩(C++17): tuple 의 세 값을 각각 이름 붙여 꺼낸다
            if (nonempty && count >= length * 0.55) sides |= edge.bit;  // (언어/문법 설명) |= 로 해당 변의 비트를 켠다
        }
        if (sides == (kTop | kLeft | kRight)) {
            // 근처 부대 점이 세로 변에 붙으면 연결 성분이 실제 아래 변보다 길어진다.
            // 부풀려진 경계 대신 정상 높이 근처 -3..+3 행에서 아래 변을 다시 찾는다.
            const int expected = y + kViewportHeight - 1;
            const int first = std::max(y, expected - 3);
            const Span band_rows = slice(first, std::min(height, expected + 4), height);
            const Span band_cols = slice(x + 3, x + w - 3, width);
            if (band_rows.size() > 0 && band_cols.size() > 0) {
                std::vector<int> rows;
                for (int r = band_rows.begin; r < band_rows.end; ++r) {
                    const auto* p = horizontal.ptr<std::uint8_t>(r);
                    int count = 0;
                    for (int c = band_cols.begin; c < band_cols.end; ++c) count += p[c] != 0;
                    if (count >= band_cols.size() * .55) rows.push_back(r - band_rows.begin);
                }
                if (!rows.empty()) {
                    h = first + static_cast<int>(median(rows)) - y + 1;
                    sides |= kBottom;
                }
            }
        }
        if (std::popcount(sides) >= 3) boxes.push_back({cv::Rect(x, y, w, h), sides});  // (언어/문법 설명) std::popcount: 켜진 비트 수 = 확인된 변의 수
    }
    if (!boxes.empty()) return boxes;

    // A single full edge admits two rectangles. Use the map boundary and
    // independent white pixels on the other three edges to distinguish them.
    constexpr int viewport_width = common::kViewportBoxWidth;
    const cv::Rect image(0, 0, width, height);
    for (int i = 1; i < n; ++i) {
        const int x = stats.at<int>(i, cv::CC_STAT_LEFT);
        const int y = stats.at<int>(i, cv::CC_STAT_TOP);
        const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
        const int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
        const bool horizontal_edge = std::abs(w - viewport_width) <= 2 && h <= 5;
        const bool vertical_edge = std::abs(h - kViewportHeight) <= 2 && w <= 5;
        if (!horizontal_edge && !vertical_edge) continue;
        // Even-length opening kernels displace a line by one pixel along its axis.
        const int ex = horizontal_edge ? x - 1 : x + (w - 1) / 2;
        const int ey = vertical_edge ? y - 1 : y + (h - 1) / 2;
        std::vector<WhiteBox> candidates;
        std::vector<int> support;
        for (bool reverse : {false, true}) {
            cv::Rect rect(ex - (vertical_edge && reverse ? viewport_width - 1 : 0),
                          ey - (horizontal_edge && reverse ? kViewportHeight - 1 : 0),
                          viewport_width, kViewportHeight);
            const cv::Point2f center(rect.x + 31.5f, rect.y + 22.f);
            if (cv::pointPolygonTest(kDiamond, center, false) < 0) continue;
            int count = 0;
            for (int dy = 0; dy < rect.height; ++dy) {
                for (int dx = 0; dx < rect.width; ++dx) {
                    if (dx && dx != rect.width-1 && dy && dy != rect.height-1) continue;
                    const cv::Point pixel(rect.x+dx, rect.y+dy);
                    if ((horizontal_edge ? std::abs(pixel.y-ey) : std::abs(pixel.x-ex)) <= 3) continue;
                    if (image.contains(pixel) && white.at<unsigned char>(pixel)) ++count;
                }
            }
            candidates.push_back({rect, horizontal_edge ? (reverse ? kBottom : kTop) : (reverse ? kRight : kLeft)});
            support.push_back(count);
        }
        if (candidates.size() == 1) boxes.push_back(candidates.front());
        else if (candidates.size() == 2 && std::abs(support[0]-support[1]) >= 5)
            boxes.push_back(candidates[support[1] > support[0]]);
    }
    return boxes;
}

WhiteBoxResult detect_white_box(const cv::Mat& roi) { return detect_white_box(find_white_boxes(roi)); }

WhiteBoxResult detect_white_box(const std::vector<WhiteBox>& boxes) {
    WhiteBoxResult result;
    for (int d : kSlotOrder) result.sides[d] = 0;
    for (const auto& box : boxes) {
        const auto [x, y, w, h] = std::tuple(box.rect.x, box.rect.y, box.rect.width, box.rect.height);  // (언어/문법 설명) std::tuple(...) 은 클래스 템플릿 인자 추론(CTAD, C++17)으로 타입을 적지 않고 만든다
        if (auto direction = direction_at(x + (w - 1) / 2.0, y + (h - 1) / 2.0)) result.sides[*direction] |= box.sides;  // (언어/문법 설명) if 조건 안에서 변수를 선언하고 그 optional 의 "있음" 을 바로 검사한다. 2.0 으로 나눠 실수 중앙을 얻는다
        result.lines.push_back({x, y, x + w - 1, y});
        result.lines.push_back({x, y + h - 1, x + w - 1, y + h - 1});
        result.lines.push_back({x, y, x, y + h - 1});
        result.lines.push_back({x + w - 1, y, x + w - 1, y + h - 1});
    }
    // 같은 방향에 박스가 두 개 있어도 이상패턴으로 처리한다.
    if (boxes.size() != 1) return result;
    const auto& r = boxes[0].rect;
    result.me = direction_at(r.x + (r.width - 1) / 2.0, r.y + (r.height - 1) / 2.0);
    return result;
}

/*
 * (앱으로서 설명) 마름모 지도 안쪽의 검은 배경 영역 마스크. 이 마스크 밖(장식 테두리·UI)의 밝은 픽셀은 부대 점으로 세지 않습니다.
 * (개발지식을 위한 설명) 순서: 탐색 다각형 채우기 → 검은 픽셀만 → 큰 조각(80px 이상)만 남기기 → 외곽 윤곽(findContours) → 모든 윤곽 점의
 *   볼록 껍질(convexHull) → 다각형 채우기 → 침식. "라벨 → 유지 여부 표(keep)" 로 픽셀을 다시 칠하는 것은 연결 성분 필터링의 흔한 방법입니다.
 */
cv::Mat diamond_mask(const cv::Mat& roi) {
    cv::Mat search = cv::Mat::zeros(roi.size(), CV_8U);  // (언어/문법 설명) Mat::zeros: 0 으로 채운 행렬 생성(정적 멤버 함수)
    cv::fillConvexPoly(search, kDiamond, 255);
    cv::Mat low, high;
    min_max_channels(roi, low, high);
    cv::Mat black = search & (high < 18);  // (언어/문법 설명) high < 18 은 조건을 만족하면 255 인 마스크를 만드는 OpenCV 비교 연산자. & 로 탐색 영역과 교집합
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(black, labels, stats, centroids, 8);
    // 흰 박스가 검은 배경을 나누어도 모든 큰 조각을 사용한다.
    std::vector<std::uint8_t> keep(n, 0);  // (개발지식을 위한 설명) 라벨 번호 → 출력 픽셀 값(0 또는 255)의 조회 표(lookup table)
    long total = 0;
    bool any = false;
    for (int i = 1; i < n; ++i) {
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        if (area >= 80) {
            keep[i] = 255;
            total += area;
            any = true;
        }
    }
    if (!any || total < 1500) return cv::Mat::zeros(roi.size(), CV_8U);
    cv::Mat kept(roi.size(), CV_8U);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* l = labels.ptr<int>(r);
        auto* k = kept.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) k[c] = keep[l[c]];
    }
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(kept, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);  // (개발지식을 위한 설명) RETR_EXTERNAL: 가장 바깥 윤곽만. CHAIN_APPROX_SIMPLE: 직선 구간의 중간 점을 생략해 꼭짓점만 남긴다
    std::vector<cv::Point> points;
    for (const auto& contour : contours) points.insert(points.end(), contour.begin(), contour.end());
    std::vector<cv::Point> hull;
    cv::convexHull(points, hull);
    cv::Mat mask = cv::Mat::zeros(roi.size(), CV_8U);
    cv::fillConvexPoly(mask, hull, 255);
    cv::erode(mask, mask, cv::Mat::ones(5, 5, CV_8U));
    return mask;
}

cv::Mat dot_mask(const cv::Mat& roi) {
    cv::Mat low, high;
    min_max_channels(roi, low, high);
    return high >= 22;
}

std::pair<int, int> count_point_blobs(const cv::Mat& mask) {
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(mask, labels, stats, centroids, 8);
    int blobs = 0;
    for (int i = 1; i < n; ++i) {
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        blobs += (1 <= area && area <= 64);
    }
    return {blobs, cv::countNonZero(mask)};
}

OtherClusters detect_other_clusters(const cv::Mat& roi, int me) {
    return detect_other_clusters(roi, me, find_white_boxes(roi), diamond_mask(roi));
}

/*
 * (앱으로서 설명) 상대 부대 방향 판정의 본체. 흐름: 점 마스크 ∩ 마름모 내부 → 흰 사각형 테두리 잔상 지우기 → 사각형 내부 지우기(내 부대)
 *   → 9×9 타원 팽창으로 묶기 → 묶음마다 크기·모양·위치 검사 → 방향 목록(others) 정렬. 이상이 있으면 clusters 끝에 (-1,-1,-1) 표식.
 * (개발지식을 위한 설명) "끝까지 다 본 뒤 이상 여부를 정한다" 는 방식이라 디버그용 clusters 목록이 항상 완전합니다(첫 이상에서 멈추지 않음).
 *   pixels[label] 에 팽창 전 점만 모으는 부분이 "묶기용 마스크와 세기용 마스크를 분리" 하는 기법입니다.
 * (언어/문법 설명) dots(Range, Range) = 0; 은 부분 행렬 뷰에 스칼라를 대입해 그 영역을 0 으로 채웁니다(원본 dots 가 바뀐다).
 *   { ... } 로만 둘러싼 블록은 안의 변수(rows, cols)의 수명을 그 블록으로 제한하는 용도입니다.
 */
OtherClusters detect_other_clusters(const cv::Mat& roi, int me, const std::vector<WhiteBox>& boxes,
                                    const cv::Mat& interior) {
    OtherClusters result;
    if (boxes.size() != 1) {
        result.clusters.push_back({-1.0, -1.0, -1});
        return result;
    }
    const int x = boxes[0].rect.x, y = boxes[0].rect.y, w = boxes[0].rect.width, h = boxes[0].rect.height;
    cv::Mat dots = dot_mask(roi) & interior;
    // 흰 테두리 밖으로 번진 회색 JPEG 픽셀을 지우고 인접한 유색 점은 남긴다.
    // 테두리 두께 5px 띠 안에서 무채색(채도 <= 7)이거나 밝은 저채도(최소 >= 70, 채도 < 35) 픽셀만 지운다.
    cv::Mat border = cv::Mat::zeros(dots.size(), CV_8U);
    cv::rectangle(border, cv::Point(x, y), cv::Point(x + w - 1, y + h - 1), 255, 5);  // (언어/문법 설명) 마지막 인자 5 는 선 두께. 사각형 테두리 위치에 두께 5px 띠 마스크를 그린다
    cv::Mat low, high;
    min_max_channels(roi, low, high);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* b = border.ptr<std::uint8_t>(r);
        const auto* lo = low.ptr<std::uint8_t>(r);
        const auto* hi = high.ptr<std::uint8_t>(r);
        auto* d = dots.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) {
            const int chroma = hi[c] - lo[c];
            if (b[c] && (chroma <= 7 || (lo[c] >= 70 && chroma < 35))) d[c] = 0;
        }
    }
    // 고정 슬롯이 아니라 실제 검출한 흰 박스 내부를 제외한다.
    {
        const Span rows = slice(y, y + h, dots.rows), cols = slice(x, x + w, dots.cols);
        if (rows.size() > 0 && cols.size() > 0) dots(cv::Range(rows.begin, rows.end), cv::Range(cols.begin, cols.end)) = 0;
    }
    // JPEG 에서 점이 합쳐지거나 갈라지므로 정확한 점 개수 대신 점군의 공간 분포와 밝은 픽셀 수로 부대를 찾는다.
    // 9×9 타원 팽창으로 한 부대의 흩어진 점을 한 연결 성분으로 잇고, 픽셀은 팽창 전 점만 센다.
    cv::Mat expanded;
    cv::dilate(dots, expanded, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9)));  // (개발지식을 위한 설명) 팽창: 각 흰 픽셀을 커널 모양만큼 키운다. 가까운 점(약 8px 이내)이 서로 붙는다
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(expanded, labels, stats, centroids, 8);
    // 라벨마다 팽창 전 점 픽셀을 numpy np.nonzero 와 같은 행 우선 순서로 모은다.
    std::vector<std::vector<cv::Point>> pixels(n);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* l = labels.ptr<int>(r);
        const auto* d = dots.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) {
            if (l[c] > 0 && d[c]) pixels[l[c]].push_back({c, r});
        }
    }
    bool invalid = false;
    for (int i = 1; i < n; ++i) {
        const auto& pts = pixels[i];
        if (pts.size() < 12) continue;
        int min_x = pts[0].x, max_x = pts[0].x, min_y = pts[0].y, max_y = pts[0].y;
        double sum_x = 0, sum_y = 0;
        for (const auto& p : pts) {
            min_x = std::min(min_x, p.x);
            max_x = std::max(max_x, p.x);
            min_y = std::min(min_y, p.y);
            max_y = std::max(max_y, p.y);
            sum_x += p.x;
            sum_y += p.y;
        }
        const int ptp_x = max_x - min_x, ptp_y = max_y - min_y;  // (개발지식을 위한 설명) ptp = peak-to-peak(numpy np.ptp), 묶음의 가로·세로 폭
        // 점 픽셀 12개 미만이거나 너무 좁은 묶음은 부대가 아닌 잡음으로 본다.
        if (ptp_x < 6 || ptp_y < 4) continue;
        const double cx = sum_x / static_cast<double>(pts.size());
        const double cy = sum_y / static_cast<double>(pts.size());
        // JPEG 잔상이 길고 얇은 선으로 남으면 부대가 아니라 박스 테두리다.
        if (ptp_x > 40 && ptp_y <= 6 && std::min(std::abs(cy - y), std::abs(cy - (y + h - 1))) <= 4) continue;
        if (ptp_y > 28 && ptp_x <= 6 && std::min(std::abs(cx - x), std::abs(cx - (x + w - 1))) <= 4) continue;
        const auto direction = direction_at(cx, cy);
        // 흰 박스 경계 밖으로 조금 나온 me 부대의 점을 다른 부대로 세지 않는다.
        // (언어/문법 설명) optional<int> == int 비교: 값이 있고 같을 때만 true
        if (direction == me && x - 8 <= cx && cx <= x + w + 7 && y - 8 <= cy && cy <= y + h + 7) continue;
        cv::Mat local = cv::Mat::zeros(roi.size(), CV_8U);
        for (const auto& p : pts) local.at<std::uint8_t>(p) = 255;
        result.clusters.push_back({cx, cy, count_point_blobs(local).first});
        // 전체를 탐색한 뒤 방향을 확인한다. 슬롯 밖의 부대도 이상 검출에 포함한다.
        if (!direction) {
            invalid = true;
            continue;
        }
        const cv::Point slot = slot_center(*direction);
        // 기준 슬롯에서 가로 23·세로 17px 넘게 벗어나거나, 너무 넓거나(40×30 초과), me·이미 센 방향과 겹치면 이상이다.
        const bool seen = std::find(result.others.begin(), result.others.end(), *direction) != result.others.end();
        if (std::abs(cx - slot.x) > 23 || std::abs(cy - slot.y) > 17 || ptp_x > 40 || ptp_y > 30 || *direction == me ||
            seen) {
            invalid = true;
        }
        result.others.push_back(*direction);
    }
    // 상대는 많아야 세 부대이므로 묶음이 3개를 넘으면 배치를 믿을 수 없다.
    if (result.clusters.size() > 3 || invalid) result.clusters.push_back({-1.0, -1.0, -1});
    std::sort(result.others.begin(), result.others.end());
    return result;
}

MinimapCache make_cache(const cv::Mat& roi) { return {find_white_boxes(roi), diamond_mask(roi)}; }

/*
 * (앱으로서 설명) 진입 배치 판독 한 번. 흰 사각형이 하나가 아니면 바로 이상, 아니면 상대 부대를 찾아 허용 배치인지 확인하고 이상 사유 문구를 정합니다.
 *   이 문구('…3부대 필요' 등)는 그대로 UI·진단 기록·퇴각 사유에 보입니다.
 * (언어/문법 설명) std::any_of 와 람다 [](const Cluster& c) { ... }: 조건을 만족하는 원소가 하나라도 있는지 검사합니다.
 *   [] 는 캡처 없음(바깥 변수를 쓰지 않음)을 뜻합니다. std::move 로 큰 벡터를 복사 없이 옮깁니다.
 */
Detection analyze_roi(const cv::Mat& roi, const MinimapCache& cache) {
    Detection detection;
    auto box = detect_white_box(cache.boxes);
    detection.white_lines = std::move(box.lines);
    detection.box_sides = std::move(box.sides);
    if (!box.me) {
        detection.reason = "흰 박스가 없거나 여러 개임";
        return detection;
    }
    detection.me = box.me;
    auto clusters = detect_other_clusters(roi, *box.me, cache.boxes, cache.interior);
    detection.others = std::move(clusters.others);
    detection.clusters = std::move(clusters.clusters);
    const bool invalid = std::any_of(detection.clusters.begin(), detection.clusters.end(),
                                     [](const Cluster& c) { return c.count == -1; });
    if (invalid) {
        detection.reason = "상대 부대 방향이 어긋나거나 중복되어 배치를 확인할 수 없음";
    } else if (pattern_number(*detection.me, detection.others) == 0) {
        detection.reason = "아군 포함 " + std::to_string(1 + detection.others.size()) + "부대 감지 · 상대 2~3부대 필요";
    }
    return detection;
}

Analysis analyze(const cv::Mat& frame) {
    if (frame.empty() || frame.rows != 720 || frame.cols != 1280 || frame.type() != CV_8UC3) {
        Analysis result;
        result.detection.reason = "입력 이미지 해상도가 1280x720이 아님";
        result.roi = cv::Mat::zeros(110, 205, CV_8UC3);
        return result;
    }
    cv::Mat roi = frame(cv::Range(kCropY1, kCropY2), cv::Range(kCropX1, kCameraX2)).clone();
    const auto cache = make_cache(roi);
    return {analyze_roi(roi, cache), roi};
}

msg::CameraReading observe_camera(const cv::Mat& roi, const std::vector<int>& dim_directions) {
    return observe_camera(roi, dim_directions, make_cache(roi));
}

/*
 * (앱으로서 설명) 전투 중 추적 판독 본체. 세 단계입니다.
 *   1) 시야 중앙(center): 사각형 후보가 하나이고 네 변이 보이거나 정상 크기면 그 중앙, 아래만 잘렸으면 정상 높이로 추정.
 *   2) 색 점: 채도 조건을 통과하고 마름모 안인 픽셀의 연결 성분(2~64px) 중심을 방향별로 groups 에 넣는다.
 *   3) 보충: dim_directions 중 점이 없는 방향은 사각형 선을 지운 뒤 밝기만으로 다시 찾는다(어두운 부대, 한 덩어리로 뭉친 부대 포함).
 * (개발지식을 위한 설명) centroids 는 연결 성분의 무게중심(실수 좌표)입니다. 부대 점의 위치를 서브픽셀로 얻어 이동 측정이 더 정밀해집니다.
 * (언어/문법 설명) reading.groups[key] 처럼 std::map 의 operator[] 는 키가 없으면 기본값(빈 vector)을 만들어 넣습니다.
 *   value_or(0) 은 optional 이 비면 0 을 쓰는 함수, contains(C++20) 는 키 존재 여부 검사입니다.
 */
msg::CameraReading observe_camera(const cv::Mat& roi, const std::vector<int>& dim_directions,
                                  const MinimapCache& cache) {
    msg::CameraReading reading;
    const auto& boxes = cache.boxes;
    if (boxes.size() == 1) {
        const auto& r = boxes[0].rect;
        const unsigned sides = boxes[0].sides;
        // 네 변이 다 보이거나 크기가 정상 사각형(약 64×45)과 같으면 경계 중앙을 그대로 쓴다.
        if (std::popcount(sides) == 4 || (62 <= r.width && r.width <= 66 && 43 <= r.height && r.height <= 47)) {
            reading.center = msg::PointF{r.x + (r.width - 1) / 2.0, r.y + (r.height - 1) / 2.0};
        } else if (43 <= r.height && r.height <= 47 && r.width < 64 &&
                   ((sides == (kTop | kBottom | kLeft) && r.br().x == roi.cols) ||
                    (sides == (kTop | kBottom | kRight) && r.x == 0))) {
            // 좌우 ROI 경계에 잘린 시야는 보이는 세 변과 정상 폭 64px로 복원한다.
            const double cx = (sides & kLeft) ? r.x + 31.5 : r.br().x - 1 - 31.5;
            reading.center = msg::PointF{cx, r.y + (r.height - 1) / 2.0};
        } else if (sides == (kTop | kLeft | kRight) && r.y + r.height == roi.rows && r.height <= kViewportHeight) {
            // ROI 아래 경계에 닿아 아래 변만 잘린 경우는 정상 높이로 중앙 y 를 추정한다.
            reading.center = msg::PointF{r.x + (r.width - 1) / 2.0, r.y + (kViewportHeight - 1) / 2.0};
        }
    }
    cv::Mat low, high;
    min_max_channels(roi, low, high);
    // 축소와 JPEG 색차 서브샘플링 때문에 옅은 청록 부대 점이 거의 흰색이 된다.
    // 그래서 어두운 점은 채도 >= 24, 밝은 점(>= 100)은 채도 >= 8 만 있어도 색 점으로 본다.
    cv::Mat mask(roi.size(), CV_8U);
    for (int r = 0; r < roi.rows; ++r) {
        const auto* lo = low.ptr<std::uint8_t>(r);
        const auto* hi = high.ptr<std::uint8_t>(r);
        const auto* in = cache.interior.ptr<std::uint8_t>(r);
        auto* m = mask.ptr<std::uint8_t>(r);
        for (int c = 0; c < roi.cols; ++c) {
            const int chroma = hi[c] - lo[c];
            const bool colored = (hi[c] >= 35 && chroma >= 24) || (hi[c] >= 100 && chroma >= 8);
            m[c] = (colored && in[c]) ? 1 : 0;
        }
    }
    cv::Mat labels, stats, centroids;
    int n = cv::connectedComponentsWithStats(mask, labels, stats, centroids, 8);
    for (int i = 1; i < n; ++i) {
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        // 1px 은 잡음, 64px 초과는 점 하나가 아니라 겹친 덩어리나 다른 그림으로 본다.
        if (!(2 <= area && area <= 64)) continue;
        const double px = centroids.at<double>(i, 0), py = centroids.at<double>(i, 1);  // (언어/문법 설명) centroids 는 CV_64F(double) n×2 행렬. 열 0 이 x, 열 1 이 y
        reading.groups[direction_at(px, py).value_or(0)].push_back({px, py});
    }
    std::vector<int> missing;
    for (int d : dim_directions) {
        if (!reading.groups.contains(d) && std::find(missing.begin(), missing.end(), d) == missing.end()) {
            missing.push_back(d);
        }
    }
    if (!missing.empty() && boxes.size() == 1) {
        // 어두운 부대는 채도 조건을 못 넘어도 검은 지도에 대해서는 밝기 대비가 충분하다.
        // 사각형 선이 점으로 잡히지 않도록 두께 3px 로 지운 뒤 찾는다.
        cv::Mat dim(roi.size(), CV_8U);
        for (int r = 0; r < roi.rows; ++r) {
            const auto* hi = high.ptr<std::uint8_t>(r);
            const auto* in = cache.interior.ptr<std::uint8_t>(r);
            auto* m = dim.ptr<std::uint8_t>(r);
            for (int c = 0; c < roi.cols; ++c) m[c] = (hi[c] >= 22 && in[c]) ? 1 : 0;
        }
        const auto& r = boxes[0].rect;
        cv::rectangle(dim, cv::Point(r.x, r.y), cv::Point(r.x + r.width - 1, r.y + r.height - 1), 0, 3);
        n = cv::connectedComponentsWithStats(dim, labels, stats, centroids, 8);
        for (int i = 1; i < n; ++i) {
            const double px = centroids.at<double>(i, 0), py = centroids.at<double>(i, 1);
            const auto direction = direction_at(px, py);
            const int area = stats.at<int>(i, cv::CC_STAT_AREA);
            // 축소 때문에 한 부대 전체가 하나의 작은 덩어리(64~256px, 32×24 이내)로 합쳐질 수 있다.
            const bool compact_group = 64 < area && area <= 256 && stats.at<int>(i, cv::CC_STAT_WIDTH) <= 32 &&
                                       stats.at<int>(i, cv::CC_STAT_HEIGHT) <= 24;
            if (direction && std::find(missing.begin(), missing.end(), *direction) != missing.end() &&
                ((2 <= area && area <= 64) || compact_group)) {
                reading.groups[*direction].push_back({px, py});
            }
        }
    }
    return reading;
}

}  // namespace pi::interpret::vision
