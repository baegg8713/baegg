/*
 * [파일 개요] src/interpret/vision/battle_scene.cpp
 * (앱으로서 설명) 전투 화면에서 적 체력바를 찾는 판독(observe_battle_scene)의 구현입니다.
 *   판독 스레드(FrameInterpreter::run)에서 Camera 모드일 때 classify_battle_frame 이 부릅니다. 결과 bars[].foot 는
 *   판단 계층(decide/battle_camera.cpp)이 미니맵 부대 점과 대조해 "지금 조준할 적" 을 고르는 데 씁니다.
 *   처리 순서: 중앙 배너 확인 → 전투 영역(playfield) 자르기 → HSV 붉은색 마스크 → 막대 모양 거르기 → 아래 파란 띠 확인
 *   → 띠로 원래 너비 복원 → 발밑점 계산.
 * (개발지식을 위한 설명) 하나의 단서(붉은색)만으로는 오탐이 많아 "두 번째 독립 단서(파란 띠)" 로 교차 확인하는 것이 핵심 설계입니다.
 *   수치(색 범위, 크기, 비율)는 실제 캡처로 맞춘 경험값이며 BATTLE_VISION.md §6 에 정리돼 있습니다.
 * (언어/문법 설명) 익명 namespace(namespace { ... })에 둔 함수는 이 .cpp 안에서만 보입니다(내부 연결, C 의 static 함수와 같은 효과).
 */
// 체력바 판독 구현입니다(원본 legacy/pi_app/battle_vision.py observe_battle_scene).
#include "interpret/vision/battle_scene.hpp"

#include <algorithm>
#include <cmath>    // (언어/문법 설명) std::nearbyint, std::abs
#include <cstdint>  // (언어/문법 설명) std::uint8_t 같은 고정 폭 정수 타입
#include <vector>

#include <opencv2/imgproc.hpp>  // (언어/문법 설명) cvtColor, inRange, morphologyEx, connectedComponentsWithStats 등 영상 처리 함수

#include "common/screen_geometry.hpp"  // (앱으로서 설명) 전투 영역(playfield) 좌표 상수 kPlayfield* 를 판단 계층과 한 벌로 공유한다
#include "interpret/vision/numpy_like.hpp"

namespace pi::interpret::vision {
namespace {  // (언어/문법 설명) 익명 namespace: 아래 함수들은 다른 파일에서 보이지 않는다

// in_playfield 는 frame 좌표가 전투 영역 안(오른쪽·아래 배타)인지 돌려줍니다.
// UI 패널 위의 발밑점을 대상으로 삼으면 조준 클릭이 UI 를 누르므로 판독 단계에서 거른다.
bool in_playfield(int x, int y) {
    return common::kPlayfieldLeft <= x && x < common::kPlayfieldRight && common::kPlayfieldTop <= y &&
           y < common::kPlayfieldBottom;
}

/*
 * (앱으로서 설명) 전투가 끝날 때 화면 중앙에 뜨는 밝은 결과 배너를 감지합니다. 배너가 있으면 체력바 판독 결과를 버리고
 *   판단 계층이 공격 입력을 보내지 않게 합니다(배너 위를 클릭하면 엉뚱한 동작이 된다).
 * (개발지식을 위한 설명) 고정 영역의 "밝은 픽셀 비율" 로 판정하는 단순한 규칙 기반 검출입니다. 행 단위로 비율을 보고
 *   밝은 행의 수를 세는 2단계 투표 방식이라 몇 픽셀의 잡음에 흔들리지 않습니다.
 * (언어/문법 설명) frame.ptr<cv::Vec3b>(r) 은 r 번째 행의 첫 픽셀 포인터입니다. cv::Vec3b 는 B,G,R 세 바이트 묶음이라
 *   p[c][0] 은 c 열의 파랑 값입니다. 행 포인터로 접근하면 at<>() 보다 빠릅니다.
 */
// center_banner 는 화면 중앙 (548,328)-(732,393) 에 밝은 결과 배너가 덮였는지 돌려줍니다.
// 배너 아래의 체력바는 믿을 수 없어 조준을 멈추게 한다.
// 밝음: 채널 최소 >= 170 이고 최대 >= 206. 행의 64% 이상이 밝은 행이 32줄 이상이면 배너다.
bool center_banner(const cv::Mat& frame) {
    int bright_rows = 0;
    for (int r = 328; r < 393; ++r) {
        const auto* p = frame.ptr<cv::Vec3b>(r);  // (언어/문법 설명) auto 로 타입(const cv::Vec3b*)을 추론. 템플릿 인자로 픽셀 타입을 알려 준다
        int light = 0;
        for (int c = 548; c < 732; ++c) {
            const auto lo = std::min({p[c][0], p[c][1], p[c][2]});  // (언어/문법 설명) 중괄호 목록(initializer_list)을 받는 std::min 오버로드로 세 값의 최솟값
            const auto hi = std::max({p[c][0], p[c][1], p[c][2]});
            light += (lo >= 170 && hi >= 206);  // (언어/문법 설명) bool 은 int 로 승격될 때 true=1, false=0 이라 개수 세기에 바로 더할 수 있다
        }
        bright_rows += static_cast<double>(light) / (732 - 548) >= .64;  // (언어/문법 설명) 정수 나눗셈을 피하려고 double 로 바꾼 뒤 비율을 비교
    }
    return bright_rows >= 32;
}

}  // namespace

/*
 * (앱으로서 설명) 체력바 판독 본체입니다. 반환하는 BattleScene.bars 각각은 화면(frame) 좌표의 바 위치·크기와 발밑점입니다.
 * (개발지식을 위한 설명) 단계별 OpenCV 기법:
 *   1) ROI 자르기: frame(Range, Range) 는 데이터를 복사하지 않는 "뷰" 입니다. 판독 범위를 줄여 속도와 오탐을 함께 줄입니다.
 *   2) HSV 색공간: 밝기(V)와 색상(H)을 분리해 조명·JPEG 밝기 변화에 덜 민감하게 색을 고릅니다. OpenCV 의 H 는 0~179 입니다.
 *   3) 형태학 연산: 닫힘(close: 팽창 후 침식)은 작은 틈을 메우고, 열림(open: 침식 후 팽창)은 작은 조각을 지웁니다.
 *      커널 모양(1×13)을 가로로 길게 해 "가로 막대" 만 살아남게 합니다.
 *   4) 연결 성분 + 통계: 붙어 있는 흰 픽셀 덩어리마다 외접 사각형과 면적을 얻어 모양으로 거릅니다.
 * (언어/문법 설명) stats.at<int>(i, cv::CC_STAT_LEFT) 는 i 번째 성분의 통계 행렬 값을 int 로 읽습니다. 라벨 0 은 배경이라 i=1 부터 돕니다.
 */
msg::BattleScene observe_battle_scene(const cv::Mat& frame) {
    msg::BattleScene scene;
    if (center_banner(frame)) {
        scene.center_overlay = true;  // (앱으로서 설명) 판단 계층은 이 플래그를 보면 공격을 미룬다
        return scene;
    }
    const int left = common::kPlayfieldLeft, top = common::kPlayfieldTop;
    const cv::Mat roi = frame(cv::Range(top, common::kPlayfieldBottom), cv::Range(left, common::kPlayfieldRight));  // (개발지식을 위한 설명) 복사 없는 부분 행렬. 행 범위가 먼저, 열 범위가 다음
    cv::Mat hsv;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);  // (언어/문법 설명) OpenCV 는 기본 채널 순서가 RGB 가 아니라 BGR 이다
    // 체력바 채움색(빨강~주황). 빨강은 H 축 양 끝에 걸쳐 있어 0~19 와 173~179 두 범위를 합친다.
    cv::Mat warm, warm2;
    cv::inRange(hsv, cv::Scalar(0, 135, 130), cv::Scalar(19, 255, 255), warm);  // (개발지식을 위한 설명) 범위 안 픽셀은 255, 밖은 0 인 이진 마스크를 만든다
    cv::inRange(hsv, cv::Scalar(173, 155, 130), cv::Scalar(179, 255, 255), warm2);
    warm |= warm2;  // (언어/문법 설명) cv::Mat 의 연산자 오버로드. 픽셀별 비트 OR 로 두 마스크를 합친다
    // 1×3 닫힘으로 JPEG 로 끊긴 가로 틈을 메우고, 1×13 열림으로 가로 13px 미만인 붉은 조각을 지운다.
    cv::morphologyEx(warm, warm, cv::MORPH_CLOSE, cv::Mat::ones(1, 3, CV_8U));  // (언어/문법 설명) 입력과 출력에 같은 Mat 을 넘겨 제자리 처리. CV_8U 는 8비트 부호 없는 원소 타입
    cv::morphologyEx(warm, warm, cv::MORPH_OPEN, cv::Mat::ones(1, 13, CV_8U));
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(warm, labels, stats, centroids, 8);  // (개발지식을 위한 설명) 8-연결: 대각선 이웃도 같은 덩어리로 본다. n 은 배경 포함 라벨 수
    // 체력바 바로 아래에 붙는 파란 띠. 붉은 조각이 진짜 체력바인지 확인하는 두 번째 단서다.
    cv::Mat blue;
    cv::inRange(hsv, cv::Scalar(94, 44, 118), cv::Scalar(128, 215, 255), blue);
    cv::morphologyEx(blue, blue, cv::MORPH_CLOSE, cv::Mat::ones(1, 5, CV_8U));
    for (int i = 1; i < n; ++i) {  // (언어/문법 설명) 라벨 0 은 배경이므로 1 부터
        int x = stats.at<int>(i, cv::CC_STAT_LEFT);
        int y = stats.at<int>(i, cv::CC_STAT_TOP);
        const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
        const int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
        const int area = stats.at<int>(i, cv::CC_STAT_AREA);
        // ROI 가장자리에 닿은 조각은 잘린 바라 버린다. 너비 15~137, 높이 2~10, 외접 사각형의 65% 이상 채운 막대만 남긴다.
        if (x <= 1 || x + w >= roi.cols - 1 || !(15 <= w && w <= 137 && 2 <= h && h <= 10 && area >= w * h * .65)) {
            continue;
        }
        // 붉은 바 아래 6줄, 왼쪽 5px 여유부터 최대 바 너비(138)까지에서 파란 띠를 찾는다.
        const int start = std::max(0, x - 5);
        const int stop = std::min(blue.cols, x + 138);
        const Span rows = slice(y + h, y + h + 6, blue.rows);  // (개발지식을 위한 설명) numpy 처럼 이미지 끝을 넘으면 조용히 잘린 구간을 얻는다
        const Span cols = slice(start, stop, blue.cols);
        if (rows.size() == 0 || cols.size() == 0) continue;
        const int local_start = x - start;  // (개발지식을 위한 설명) 붉은 바의 왼쪽 끝을 cols 구간 기준 좌표로 바꾼 값
        const Span under = slice(local_start, local_start + w, cols.size());
        // 붉은 바 바로 아래 구간과 가장 많이 겹치는 줄(같으면 위쪽)을 파란 띠로 고른다.
        int best_row = rows.begin, best = -1;
        for (int r = rows.begin; r < rows.end; ++r) {
            const auto* p = blue.ptr<std::uint8_t>(r) + cols.begin;  // (언어/문법 설명) 포인터 산술: 행 시작 포인터에 cols.begin 을 더해 구간 첫 픽셀을 가리킨다
            int count = 0;
            for (int c = under.begin; c < under.end; ++c) count += p[c] != 0;
            if (count > best) {  // (개발지식을 위한 설명) 같으면 갱신하지 않으므로 먼저 본 위쪽 줄이 남는다(Python argmax 와 같은 동률 규칙)
                best = count;
                best_row = r;
            }
        }
        // 겹침이 11px 미만이거나 붉은 너비의 52% 미만이면 우연히 근처에 있던 파란색으로 본다.
        if (best < std::max(11.0, w * .52)) continue;
        // 체력이 줄면 붉은 채움은 짧아지지만 아래 띠는 전체 너비를 유지하는 경우가 많아, 띠로 원래 바 너비를 복원한다.
        // 옆 몬스터의 띠와 이어 붙지 않도록 왼쪽 끝이 붉은 바와 6px 이내인 구간만, 너비 상한을 두고 받는다.
        const auto* row = blue.ptr<std::uint8_t>(best_row) + cols.begin;
        const int width_limit = w >= 80 ? std::min(139, w + 18) : 139;  // (언어/문법 설명) 삼항 연산자 cond ? a : b
        int width = w;
        for (int a = 0; a < cols.size();) {  // (개발지식을 위한 설명) 한 줄에서 연속된 파란 구간(run)을 [a, b) 로 하나씩 훑는 run-length 스캔
            if (!row[a]) {
                ++a;
                continue;
            }
            int b = a;
            while (b < cols.size() && row[b]) ++b;
            if (std::abs(a - local_start) <= 6 && b - a <= width_limit) width = std::max(width, b - a);
            a = b;
        }
        // 복원한 너비가 37px 미만이면 체력바 크기가 아니라고 보고 버린다.
        if (width < 37) continue;
        x += left;  // (개발지식을 위한 설명) ROI 기준 좌표를 frame 전체 좌표로 되돌린다
        y += top;
        // 발밑점은 바 아래에 있다. 바 크기가 두 종류라 아래 거리를 바 너비에 비례(×1.16)시켜 둘 다 맞춘다(Python round = 짝수 반올림).
        const int foot_x = x + width / 2;  // (언어/문법 설명) 정수 나눗셈은 소수점 아래를 버린다(양수일 때 내림)
        const int foot_y = y + h + static_cast<int>(std::nearbyint(width * 1.16));  // (언어/문법 설명) std::nearbyint 는 기본 반올림 모드(짝수 반올림)로 정수 값에 맞춘다. std::round(0.5 는 올림)와 다르다
        if (in_playfield(foot_x, foot_y)) {
            scene.bars.push_back(msg::HealthBar{x, y, width, h, msg::PointF{double(foot_x), double(foot_y)}});  // (언어/문법 설명) double(foot_x) 는 함수형 캐스트. 집합 초기화로 HealthBar 를 바로 만들어 넣는다
        }
    }
    return scene;  // (언어/문법 설명) 지역 객체 반환은 복사 생략(NRVO) 또는 이동으로 처리되어 비용이 거의 없다
}

}  // namespace pi::interpret::vision
