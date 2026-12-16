/*
 * [파일 개요] src/interpret/vision/minimap.hpp
 * (앱으로서 설명) 거상 전투 화면 왼쪽 아래의 마름모 모양 미니맵을 읽는 함수들입니다. 전투 자동화의 "눈" 에 해당합니다.
 *   - 흰 시야 사각형: 지금 화면에 보이는 영역. 그 중앙이 곧 카메라 위치이고, 사각형이 놓인 방향(3·6·9·12시)이 내 부대의 시작 방향(me)이다.
 *   - 색 점 묶음: 각 부대(아군·적군)의 병력 점들. 전투 진입 때 상대 두 부대의 방향(others)을 정하고, 전투 중에는 점을 추적한다.
 *   결과는 msg::CameraReading / msg::PatternReading 으로 판단 계층 BattleCamera 에 전달되어 "어느 부대를 먼저, 어디로 화면을 옮겨 공격할지" 를 정합니다.
 * (개발지식을 위한 설명) 고전 컴퓨터 비전 파이프라인의 교과서적인 예:
 *   색/밝기 임계값(threshold) → 형태학 연산(열림·닫힘·팽창·침식) → 연결 성분/윤곽(contour) → 기하 조건(크기·위치·볼록 껍질)으로 거르기.
 *   ROI(Region Of Interest, 관심 영역)만 잘라 처리해 계산량을 줄이고, 다른 화면 요소의 오탐을 막습니다.
 *   중간 결과 캐시(MinimapCache)로 같은 계산을 반복하지 않는 최적화도 들어 있습니다(Pi 의 CPU 가 약하기 때문).
 * (언어/문법 설명) 이 헤더는 struct·enum·함수 선언, 오버로드(같은 이름, 다른 인자), 기본 인자(= {}) 를 보여 줍니다.
 */
// 거상 전투 미니맵(1280×720 프레임 아래 219×110 ROI)을 판독하는 OpenCV 함수 모음입니다.
// 진입 패턴(내 방향 me·상대 방향 others)과 전투 중 시야(흰 사각형 중심)·부대 점을 읽어 판단 계층의 대상 선택·추적 재료를 만든다.
// 원본: legacy/detect_gersang_minimap.py. 수치·경계·문구는 Python 과 같다(골든 테스트가 비교한다).
// 좌표는 모두 미니맵 ROI 픽셀이다(프레임의 (kCropX1, kCropY1) 이 ROI 의 (0, 0)). 방향은 시계 방향 3·6·9·12 로 부른다.
#pragma once

#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "common/screen_geometry.hpp"
#include "messages/frame.hpp"

namespace pi::interpret::vision {

// kCropX1·kCropY1·kCropY2 는 1280×720 프레임에서 미니맵 패턴 영역의 왼쪽·위·아래 끝입니다(좌상단 포함, 아래 끝 제외).
// 송신기가 1920×1080 을 1280×720 으로 줄여 보내고 미니맵 위치가 고정이라 상수다. 오른쪽 끝은 kCameraX2 다.
inline constexpr int kCropX1 = 160;
inline constexpr int kCropY1 = 610;
inline constexpr int kCropY2 = 720;

// kCameraX2 는 실제로 ROI 를 자르는 오른쪽 끝 x(배타, ROI 폭 219px)입니다.
// 시야가 가장 오른쪽일 때 흰 사각형이 처음 패턴 영역 끝(x=365) 밖까지 나가므로 오른쪽을 넓혔다.
inline constexpr int kCameraX2 = 379;

// kViewportHeight 는 1280×720 에서 흰 시야 사각형의 원래 높이(픽셀)입니다.
// 사각형 아래 변이 잘렸거나 점이 붙어 부풀었을 때 아래 변 위치를 추정하는 데만 쓴다.
inline constexpr int kViewportHeight = common::kViewportBoxHeight;

// kSlotOrder 는 방향을 다루는 고정 순서(3 → 6 → 9 → 12)입니다.
// 패턴 번호와 처리 순서를 결정적으로 만들기 위해 둔다.
inline constexpr std::array<int, 4> kSlotOrder{3, 6, 9, 12};  // (언어/문법 설명) std::array<T, N>: 크기가 컴파일 시점에 고정된 배열. constexpr 로 만들 수 있다

// slot_center 는 방향별 부대 점 묶음의 기준 중심(ROI 좌표)을 돌려줍니다.
// 검출한 묶음이 이 위치에서 크게 벗어나면 정상 배치가 아닌 것으로 보기 위해서다(샘플에서 잰 값).
// 3:(176,61) 6:(117,86) 9:(59,61) 12:(117,31). 그 밖의 방향은 (0,0).
cv::Point slot_center(int direction);

// SideMask 는 흰 사각형에서 실제 흰 선이 확인된 변의 비트 집합입니다(Python 의 {'top', …} 집합).
// 닫힘 연산이 만든 가짜 사각형과 진짜 시야 사각형을 가르는 근거라 변 단위로 기록한다.
// (개발지식을 위한 설명) 비트 플래그: 값마다 서로 다른 비트(1,2,4,8)를 줘서 여러 변을 unsigned 하나에 OR(|) 로 담고 AND(&) 로 검사한다
// (언어/문법 설명) enum class 가 아닌 일반 enum 에 기반 타입(: unsigned)을 지정했다. 일반 enum 은 정수로 암시적 변환되어 비트 연산에 바로 쓸 수 있다. 1u 의 u 는 unsigned 리터럴
enum SideBit : unsigned { kTop = 1u, kBottom = 2u, kLeft = 4u, kRight = 8u };

// side_names 는 변 비트 집합을 정렬된 이름 목록('bottom','left','right','top')으로 바꿉니다.
// 골든 비교와 디버그 출력이 Python 의 sorted(set) 와 같은 표기를 쓰게 하려고 둔다.
std::vector<std::string> side_names(unsigned sides);

// WhiteBox 는 흰 시야 사각형 후보 하나(외접 사각형과 확인된 변)입니다.
// 후보마다 어느 변이 보였는지에 따라 중심 추정 방식이 달라서 함께 넘긴다.
struct WhiteBox {
    cv::Rect rect;
    unsigned sides = 0;
};

// Cluster 는 상대 부대 점 묶음 하나(중심과 점 수)입니다. count == -1 이면 이상 표식이다.
// Python 이 이상 여부를 묶음 목록 끝의 (-1,-1,-1) 로 전하므로 같은 방식으로 옮긴다.
struct Cluster {
    double x = 0;
    double y = 0;
    int count = 0;
};

/*
 * (앱으로서 설명) 전투 진입 직후 "내 부대는 몇 시 방향, 상대 두 부대는 몇 시 방향" 을 읽은 결과입니다.
 *   정상(valid)이면 배치 번호(1~12)와 함께 판단 계층이 공격 순서를 정하고, 아니면 reason 이 퇴각 사유가 됩니다.
 * (개발지식을 위한 설명) 결과에 디버그 재료(white_lines, clusters, box_sides)를 함께 담아, 판독이 틀렸을 때 원인을 진단·골든 비교할 수 있게 했습니다.
 * (언어/문법 설명) std::map<int, unsigned> 는 키 정렬된 연관 컨테이너(레드-블랙 트리)입니다. 정렬 순서가 고정이라 출력이 결정적입니다.
 *   std::vector<std::array<int, 4>> 는 "고정 크기 4 배열" 의 가변 길이 목록(선분 목록)입니다.
 */
// Detection 은 진입 패턴 판독 한 번의 결과입니다(me·others·이상 사유·디버그 재료).
// 정상 여부와 원인, 디버그에 필요한 값을 한 묶음으로 돌려주려고 둔다. reason 이 비어 있으면 이상 사유가 없다.
struct Detection {
    std::optional<int> me;
    std::vector<int> others;
    std::string reason;
    std::vector<std::array<int, 4>> white_lines;  // (x1, y1, x2, y2)
    std::vector<Cluster> clusters;
    std::map<int, unsigned> box_sides;            // 방향 → 확인된 변(SideBit). 사각형이 없으면 비어 있다.

    // valid 는 me 가 있고 (me, others) 가 허용 배치이며 이상 사유가 없는지 돌려줍니다.
    // 한 조건만 봐서는 중복 방향·슬롯 밖 부대 같은 이상을 놓치므로 모두 확인한다.
    bool valid() const;
    // output 은 명령줄 출력 한 줄("me: 12, other: 3,6" 또는 "이상패턴")입니다.
    // Python CLI 와 같은 형식을 유지해 다른 스크립트가 그대로 파싱하게 한다.
    std::string output() const;
};

// pattern_number 는 (me, others) 가 허용 배치이면 1부터의 패턴 번호, 아니면 0 을 돌려줍니다.
// 허용 배치는 me 한 방향과 나머지 세 방향 중 두 방향(4×3=12가지)이고, 번호는 (me, others) 오름차순 정렬 순번이다(Python sorted(ALLOWED)).
int pattern_number(int me, const std::vector<int>& others);

/*
 * (앱으로서 설명) 미니맵 위의 한 점이 마름모의 어느 꼭짓점 쪽(3·6·9·12시)에 있는지 정합니다. 부대 점·시야 사각형의 방향 판정에 모두 쓰입니다.
 * (개발지식을 위한 설명) 타원형 정규화: dx/78, dy/43 처럼 축마다 반지름으로 나누면 가로로 긴 마름모를 정사각형처럼 다룰 수 있습니다.
 *   중심 가까이(0.35 미만)는 어느 쪽이라 말하기 애매해 "모름" 을 돌려주는 것이 오판보다 낫습니다.
 * (언어/문법 설명) std::optional<int> 반환: 값이 없을 때 std::nullopt 를 돌려준다. 호출자는 if (dir) 로 있음을 검사한다.
 */
// direction_at 은 ROI 좌표가 마름모 중심(117, 61)에서 본 3·6·9·12시 중 어느 방향인지 돌려줍니다.
// 마름모가 가로로 길어(반폭 78, 반높이 43) 축마다 정규화해 비교한다. 정규화 거리 0.35 미만은 방향을 정할 수 없어 nullopt.
std::optional<int> direction_at(double x, double y);

/*
 * (앱으로서 설명) 미니맵에서 "지금 화면에 보이는 영역" 을 나타내는 흰 사각형 후보를 찾습니다. 시야 중앙(카메라 위치)과 내 방향의 근거입니다.
 * (개발지식을 위한 설명) 단계: 흰색 마스크 → 3×3 닫힘 → 가로/세로로 긴 선만 남기는 방향성 열림 → 5×5 닫힘 → 연결 성분 → 크기 조건
 *   → 변마다 흰 픽셀 비율 검사(55%). 마지막 "변 검사" 가 형태학 연산이 만든 가짜 사각형을 걸러 내는 핵심입니다(BATTLE_VISION.md §3).
 */
// find_white_boxes 는 ROI(BGR, CV_8UC3)에서 흰 시야 사각형 후보(약 64×45)를 찾습니다.
// 닫힘 연산이 점을 이어 만든 가짜 사각형을 버리려고 후보마다 실제 흰 선이 있는 변을 확인해 3변 이상만 남긴다.
// 흰색: 세 채널 최솟값 >= 130, 채널 차 <= 55. 순서는 연결 성분 번호 순이다.
std::vector<WhiteBox> find_white_boxes(const cv::Mat& roi);

// WhiteBoxResult 는 detect_white_box 의 결과(me, 디버그 선분, 방향별 확인 변)입니다.
// 패턴 판독과 디버그 출력이 같은 계산 결과를 나눠 쓰게 한 묶음으로 둔다.
struct WhiteBoxResult {
    std::optional<int> me;
    std::vector<std::array<int, 4>> lines;
    std::map<int, unsigned> sides;
};

// detect_white_box 는 흰 사각형이 놓인 방향(me)을 정합니다. 사각형이 정확히 하나일 때만 me 가 있다.
// 둘 이상이면 어느 쪽이 내 시야인지 알 수 없기 때문이다.
// (언어/문법 설명) 함수 오버로드: 이름이 같고 인자 타입이 다른 두 함수. ROI 를 주면 후보를 직접 찾고, 이미 찾은 후보(캐시)를 주면 재계산하지 않는다
WhiteBoxResult detect_white_box(const cv::Mat& roi);
WhiteBoxResult detect_white_box(const std::vector<WhiteBox>& boxes);

/*
 * (앱으로서 설명) 미니맵 마름모의 안쪽(검은 지도 배경)만 255 로 표시한 마스크입니다. 부대 점은 이 안에서만 찾습니다.
 * (개발지식을 위한 설명) 볼록 껍질(convex hull): 점들을 모두 감싸는 가장 작은 볼록 다각형. 검은 조각들 사이에 부대 점 때문에 생긴 구멍이 있어도
 *   볼록 껍질로 채우면 마름모 전체가 한 덩어리가 됩니다. 마지막 침식(erode)은 테두리 근처 잡음을 한 겹 깎아 냅니다.
 */
// diamond_mask 는 미니맵 마름모의 검은 내부(255) 마스크를 돌려줍니다(CV_8U, ROI 크기).
// 장식 테두리의 밝은 JPEG 잡음을 부대 점으로 세지 않도록 검은 배경(최대 채널 < 18)의 볼록 껍질 안쪽만 남긴다.
// 80px 미만 조각은 버리고, 합이 1500px 미만이면 빈 마스크. 마지막에 5×5 침식.
cv::Mat diamond_mask(const cv::Mat& roi);

// dot_mask 는 최대 채널 >= 22 인 픽셀을 점 후보(255)로 표시한 마스크입니다.
// 채도 조건 없이 밝기만 보므로 어두운 부대 점도 놓치지 않는다(흰·회색 잡음은 호출자가 거른다).
cv::Mat dot_mask(const cv::Mat& roi);

// count_point_blobs 는 마스크의 연결 점 개수(면적 1~64px)와 전체 점 픽셀 수를 돌려줍니다.
// 디버그·묶음 기록용이다. JPEG 에서 점이 붙거나 갈라지므로 정확한 병력 수로 해석하지 않는다.
std::pair<int, int> count_point_blobs(const cv::Mat& mask);  // (언어/문법 설명) std::pair 로 두 값을 함께 반환. 호출 쪽에서 auto [blobs, pixels] = ... 처럼 구조적 바인딩으로 풀 수 있다

// OtherClusters 는 detect_other_clusters 의 결과(정렬된 상대 방향들과 묶음 목록)입니다.
// 이상이면 clusters 끝에 (-1,-1,-1) 표식이 붙는다(analyze 가 이것으로 이상을 판정한다).
struct OtherClusters {
    std::vector<int> others;
    std::vector<Cluster> clusters;
};

/*
 * (앱으로서 설명) 상대 부대가 어느 두 방향에 있는지 정합니다. 3부대(나 + 상대 둘) 배치가 아니면 이상 표식을 붙여 퇴각 사유가 됩니다.
 * (개발지식을 위한 설명) 팽창(dilate)으로 흩어진 점을 한 묶음으로 잇되, 픽셀 수는 팽창 전 마스크로 셉니다. "묶는 용도" 와 "세는 용도" 의 마스크를
 *   분리하는 것은 형태학 연산을 쓸 때 자주 쓰는 기법입니다. 기준 위치(slot_center)와의 거리·크기로 정상 배치를 검증합니다.
 */
// detect_other_clusters 는 마름모 안의 점 묶음을 찾아 상대 부대 방향을 정합니다.
// 점 개수는 JPEG 에서 믿을 수 없어, 9×9 타원 팽창으로 묶은 군집의 위치·크기로 판단한다.
// 흰 사각형이 정확히 하나가 아니면 ([], [표식]). boxes·interior 를 넘기면 다시 계산하지 않는다(결과는 같다).
OtherClusters detect_other_clusters(const cv::Mat& roi, int me);
OtherClusters detect_other_clusters(const cv::Mat& roi, int me, const std::vector<WhiteBox>& boxes,
                                    const cv::Mat& interior);

// Analysis 는 analyze 의 결과(Detection 과 잘라 낸 ROI)입니다.
// 이어서 observe_camera 를 같은 ROI 로 부르려고 ROI 를 함께 돌려준다.
struct Analysis {
    Detection detection;
    cv::Mat roi;
};

// analyze 는 1280×720 BGR 프레임에서 진입 패턴(me·others)을 판독합니다.
// 전투 진입 직후 내 부대와 상대 부대의 시작 방향을 정해야 대상 선점·추적이 가능하므로 그 첫 판독을 맡는다.
// 해상도가 다르면 바로 이상이다(ROI 는 Python 과 같게 205×110 검은 배열).
Analysis analyze(const cv::Mat& frame);

/*
 * (앱으로서 설명) 전투 중 매 프레임 부르는 추적용 판독입니다. 결과 CameraReading 의 center(시야 중앙)와 groups(방향별 점 목록)로
 *   판단 계층이 "적 부대가 화면 밖이면 어느 화살표로 시점을 옮길지", "얼마나 움직였는지(속도 학습)" 를 계산합니다.
 * (개발지식을 위한 설명) JPEG 압축과 축소로 옅은 점이 거의 흰색이 되므로 두 가지 색 조건(어두운데 채도 높음 / 밝은데 채도 약간)을 OR 로 받습니다.
 *   그래도 못 찾은 방향(dim_directions)은 밝기만으로 2차 탐색해 놓침을 줄입니다(1차는 정밀, 2차는 관대한 단계적 검출).
 * (언어/문법 설명) "= {}" 는 기본 인자입니다. 인자를 생략하면 빈 vector 가 넘어갑니다. 기본 인자는 선언(헤더)에만 적습니다.
 */
// observe_camera 는 ROI 에서 흰 시야 사각형 중심과 방향별 개별 색 점 위치를 읽습니다(사각형 안쪽 점 포함).
// 전투 중 추적·공격 판정은 묶음이 아니라 개별 점과 사각형 중심이 필요해 analyze 와 따로 둔다.
// groups 의 키 0 은 방향을 정할 수 없는 점(Python None)이다. dim_directions 의 방향에서 색 점을 못 찾으면 밝기만으로 다시 찾는다.
msg::CameraReading observe_camera(const cv::Mat& roi, const std::vector<int>& dim_directions = {});

// MinimapCache 는 같은 ROI 에서 여러 번 쓰는 중간 결과(흰 사각형 후보·마름모 내부)입니다.
// Python 은 한 프레임에서 find_white_boxes 를 세 번, diamond_mask 를 두 번 계산한다. 결과가 같으므로 한 번만 계산해 Pi 의 판독 시간을 줄인다.
struct MinimapCache {
    std::vector<WhiteBox> boxes;
    cv::Mat interior;  // diamond_mask 결과
};

// make_cache 는 ROI 의 MinimapCache 를 계산합니다.
// analyze·observe_camera 를 같은 ROI 로 잇따라 부르는 classify 경로에서 쓴다.
MinimapCache make_cache(const cv::Mat& roi);

// analyze_roi·observe_camera(cache) 는 미리 계산한 MinimapCache 를 쓰는 판독입니다.
// 결과는 캐시 없는 판독과 같다(골든 테스트가 두 경로를 모두 확인한다).
Detection analyze_roi(const cv::Mat& roi, const MinimapCache& cache);
msg::CameraReading observe_camera(const cv::Mat& roi, const std::vector<int>& dim_directions,
                                  const MinimapCache& cache);

}  // namespace pi::interpret::vision
