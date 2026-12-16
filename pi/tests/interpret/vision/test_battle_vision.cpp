// legacy/tests/test_battle_vision.py 의 판독 시나리오(합성 이미지)를 옮긴 테스트.
// 조준 계산(visible_enemy_group·attack_cursor) 시나리오는 판단 계층 담당이 옮긴다.
/*
 * [파일 개요] tests/interpret/vision/test_battle_vision.cpp
 * (앱으로서 설명) 전투 화면 판독(미니맵의 흰 시점 사각형·부대 점, 체력바, 퇴각 창)을 검사한다.
 *   판단 계층은 이 판독 결과로 전투 배치(내 위치·상대 방향)를 정하고 시점 이동·조준·퇴각을 진행한다.
 * (개발지식을 위한 설명) 실제 게임 캡처 대신 OpenCV 로 검은 1280x720 프레임에 사각형·선을 그린 합성 이미지를 쓴다.
 *   입력을 정확히 통제할 수 있어 "이 모양이면 이렇게 읽어야 한다"는 규칙 하나씩을 검사하기 좋다.
 *   JPEG 로 인코딩해서 넣는 것은 실제 경로(노트북이 JPEG 를 보냄)의 압축 손실까지 포함하려는 것이다.
 * (언어/문법 설명) catch_approx.hpp 의 Approx(값).margin(m) 은 실수 비교에서 ±m 오차를 허용한다.
 */
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "interpret/vision/battle_scene.hpp"
#include "interpret/vision/frame_analysis.hpp"
#include "interpret/vision/minimap.hpp"

// (언어/문법 설명) 이름공간 별칭: 긴 pi::interpret::vision 을 vision 으로 부른다.
namespace vision = pi::interpret::vision;
namespace msg = pi::msg;
using Catch::Approx;

namespace {

// (개발지식을 위한 설명) OpenCV 의 색 순서는 RGB 가 아니라 BGR 이다. cv::Scalar(B, G, R).
const cv::Scalar kGray(200, 200, 200);

// (언어/문법 설명) cv::Mat::zeros(행, 열, CV_8UC3) 는 0 으로 채운 8비트 3채널(BGR) 이미지다. 행이 y(높이), 열이 x(폭)다.
cv::Mat blank_roi() { return cv::Mat::zeros(110, 219, CV_8UC3); }  // (앱으로서 설명) 미니맵 ROI 크기 219x110.

cv::Mat blank_frame() { return cv::Mat::zeros(720, 1280, CV_8UC3); }

// (개발지식을 위한 설명) frame(Range, Range) 는 복사 없이 원본의 부분 영역을 가리키는 뷰(ROI)를 만든다. ROI 에 그리면 원본 프레임에 그려진다.
cv::Mat roi_of(cv::Mat& frame) {
    return frame(cv::Range(vision::kCropY1, vision::kCropY2), cv::Range(vision::kCropX1, vision::kCameraX2));
}

// (개발지식을 위한 설명) 테스트 helper 안에서도 REQUIRE 를 쓸 수 있다. 실패하면 이 helper 를 부른 TEST_CASE 가 멈춘다.
std::vector<std::uint8_t> jpeg(const cv::Mat& frame, int quality = 95) {
    std::vector<std::uint8_t> data;
    REQUIRE(cv::imencode(".jpg", frame, data, {cv::IMWRITE_JPEG_QUALITY, quality}));
    return data;
}

void fill(cv::Mat& frame, int y1, int y2, int x1, int x2, cv::Vec3b color) {
    frame(cv::Range(y1, y2), cv::Range(x1, x2)).setTo(cv::Scalar(color[0], color[1], color[2]));
}

// 흰 사각형(12시)과 아군 덩어리, 그리고 주어진 방향의 상대 묶음을 그린 프레임.
cv::Mat opening_frame(const std::vector<int>& others) {
    cv::Mat frame = blank_frame();
    cv::Mat roi = roi_of(frame);
    cv::rectangle(roi, {77, 15}, {139, 59}, kGray, 1);
    cv::rectangle(roi, {112, 31}, {124, 39}, cv::Scalar(31, 26, 22), -1);
    for (int d : others) {
        const cv::Point slot = vision::slot_center(d);
        cv::rectangle(roi, slot - cv::Point(4, 3), slot + cv::Point(4, 3), cv::Scalar(30, 70, 115), -1);
    }
    return frame;
}

}  // namespace

// (앱으로서 설명) 부대 점이 사각형 아래로 붙어 있어도 시점 사각형의 실제 아래 변으로 중심을 계산하는지 확인한다.
TEST_CASE("Minimap rectangle uses the real bottom when unit dots extend the bounds") {
    cv::Mat roi = blank_roi();
    cv::rectangle(roi, {110, 42}, {173, 85}, kGray, 1);
    cv::line(roi, {110, 86}, {110, 89}, kGray, 1);
    const auto camera = vision::observe_camera(roi);
    // (언어/문법 설명) camera.center 는 optional 이라 -> 로 안의 값에 접근한다(값이 없으면 정의되지 않은 동작이므로 앞에서 has_value 를 REQUIRE).
    REQUIRE(camera.center.has_value());
    CHECK(camera.center->x == Approx(141.5).margin(1));
    CHECK(camera.center->y == Approx(63.5).margin(1));
}

// (앱으로서 설명) 어두운 부대 점은 그 방향을 찾으라고 지시받았을 때만 부대로 센다(잡음 오검출 방지).
TEST_CASE("Dim minimap group is found only with dim directions and the white viewport is not counted") {
    cv::Mat roi = blank_roi();
    cv::rectangle(roi, {110, 42}, {173, 85}, kGray, 1);
    cv::rectangle(roi, {74, 62}, {76, 64}, cv::Scalar(30, 27, 25), -1);
    CHECK_FALSE(vision::observe_camera(roi).groups.contains(9));
    const auto camera = vision::observe_camera(roi, {3, 6, 9, 12});
    REQUIRE(camera.center.has_value());
    REQUIRE(camera.groups.size() == 1);
    REQUIRE(camera.groups.contains(9));
    CHECK(camera.groups.at(9) == std::vector<msg::PointF>{{75, 63}});
}

// (앱으로서 설명) 전투 시작 배치(Pattern) 판독: 내 위치 12시, 상대 3·6시를 읽고 "10번" 패턴 문구를 만든다.
TEST_CASE("Opening pattern keeps a compact merged ally group") {
    cv::Mat frame = blank_frame();
    cv::Mat roi = roi_of(frame);
    cv::rectangle(roi, {77, 15}, {139, 59}, kGray, 1);
    cv::rectangle(roi, {112, 31}, {124, 39}, cv::Scalar(31, 26, 22), -1);
    cv::rectangle(roi, {172, 58}, {180, 64}, cv::Scalar(30, 70, 115), -1);
    cv::rectangle(roi, {113, 83}, {121, 89}, cv::Scalar(110, 70, 30), -1);
    const auto result = vision::classify_battle_frame(jpeg(frame, 95), msg::ReadingMode::Pattern);
    REQUIRE(result.pattern.has_value());
    CHECK(result.pattern->me == 12);
    CHECK(result.pattern->others == std::vector<int>{3, 6});
    CHECK_FALSE(result.pattern->exception);
    CHECK(result.pattern->text == "10번 · 내 위치 12시 / 상대 3·6시");
    REQUIRE(result.pattern->allies.size() == 1);
    CHECK(result.pattern->allies[0].x == Approx(118).margin(1));
    CHECK(result.pattern->allies[0].y == Approx(35).margin(1));
    CHECK(result.detail == "미니맵 판독 완료");
    CHECK(result.direction == 12);
}

// (앱으로서 설명) 시점 사각형의 한 변이 거의 안 보여도 나머지 세 변으로 중심을 구한다.
TEST_CASE("Camera reads a full size viewport with one faint side") {
    cv::Mat roi = blank_roi();
    cv::line(roi, {103, 57}, {166, 57}, kGray, 1);
    cv::line(roi, {103, 57}, {103, 101}, kGray, 1);
    cv::line(roi, {103, 101}, {166, 101}, kGray, 1);
    const auto camera = vision::observe_camera(roi);
    REQUIRE(camera.center.has_value());
    CHECK(camera.center->x == Approx(134.5).margin(1));
    CHECK(camera.center->y == Approx(79).margin(1));
}

// (앱으로서 설명) 체력바는 붉은 줄 + 바로 아래 줄무늬 쌍으로 판정한다. 줄무늬가 없는 붉은 효과는 체력바가 아니다.
TEST_CASE("Detects two bar sizes including a partly depleted bar") {
    cv::Mat frame = blank_frame();
    fill(frame, 250, 254, 605, 662, {43, 90, 220});
    fill(frame, 255, 258, 605, 662, {210, 171, 140});
    fill(frame, 215, 221, 425, 469, {43, 90, 220});
    fill(frame, 222, 226, 425, 531, {210, 171, 140});
    fill(frame, 280, 285, 700, 800, {43, 90, 220});  // 아래 줄무늬가 없는 붉은 효과(체력바가 아니다)
    const auto result = vision::classify_battle_frame(jpeg(frame, 88), msg::ReadingMode::Camera);
    REQUIRE(result.scene.has_value());
    REQUIRE(result.scene->bars.size() == 2);
    CHECK(result.scene->bars[0].w == Approx(106).margin(2));
    CHECK(result.scene->bars[1].w == Approx(57).margin(2));
}

// (앱으로서 설명) 화면 중앙에 창(오버레이)이 떠 있으면 체력바 조준을 하지 않는다(창을 클릭하는 사고 방지).
TEST_CASE("Center overlay suppresses health bar aim") {
    cv::Mat frame = blank_frame();
    fill(frame, 320, 400, 520, 760, {187, 222, 239});
    fill(frame, 334, 378, 615, 671, {18, 36, 56});
    const auto scene = vision::observe_battle_scene(frame, 60);
    CHECK(scene.center_overlay);
    CHECK(scene.bars.empty());
}

// (앱으로서 설명) 정상 전투는 "나 + 상대 두세 부대" 뿐이다. 그 외 개수는 예외 패턴으로 보고 판단 계층이 퇴각한다.
TEST_CASE("Opening patterns allow me and two or three other groups") {
    // Python 은 판독 함수를 patch 했다. C++ 는 상대 묶음 수가 다른 실제 프레임을 그려 같은 문구를 확인한다.
    // (언어/문법 설명) 범위 기반 for 에 임시 벡터를 바로 넣어 여러 입력 사례를 돈다(간단한 표 테스트).
    for (const auto& others : std::vector<std::vector<int>>{{}, {3}, {3, 6}, {3, 6, 9}}) {
        INFO("others " << others.size());
        const auto result = vision::classify_battle_frame(jpeg(opening_frame(others)), msg::ReadingMode::Pattern);
        if (others.size() >= 2) {
            REQUIRE(result.pattern.has_value());
            CHECK(result.pattern->others == others);
        } else {
            CHECK_FALSE(result.pattern.has_value());
            const std::string expected = "아군 포함 " + std::to_string(others.size() + 1) + "부대 감지";
            CHECK(result.detail.find(expected) != std::string::npos);
            // (언어/문법 설명) std::string::starts_with 는 C++20 에 추가된 멤버 함수다.
            CHECK(result.detail.starts_with("예외 패턴 · "));
            CHECK(result.direction == 12);
        }
    }
}

// (앱으로서 설명) 게임 영역 오른쪽 끝 가까이의 체력바도 판독 범위에 들어가는지 확인한다.
TEST_CASE("Reads health bars near the right edge of the playfield") {
    cv::Mat frame = blank_frame();
    fill(frame, 180, 185, 1024, 1110, {43, 90, 220});
    fill(frame, 186, 189, 1024, 1110, {210, 171, 140});
    const auto scene = vision::observe_battle_scene(frame, 60);
    REQUIRE(scene.bars.size() == 1);
    CHECK(scene.bars[0].anchor.x == 1067);
}

// (앱으로서 설명) 몬스터 중심은 x 가 HP바 가운데, y 가 HP바 아래 끝에서 설정 거리만큼 아래다(바 너비와 무관).
TEST_CASE("Monster center sits the configured distance below the middle of the health bar") {
    cv::Mat frame = blank_frame();
    fill(frame, 180, 185, 500, 586, {43, 90, 220});
    fill(frame, 186, 189, 500, 586, {210, 171, 140});
    for (double offset : {0.0, 40.0, 120.5}) {
        const auto scene = vision::observe_battle_scene(frame, offset);
        REQUIRE(scene.bars.size() == 1);
        const auto& bar = scene.bars[0];
        CHECK(bar.anchor.x == bar.x + bar.w / 2.0);
        CHECK(bar.anchor.y == bar.y + bar.h + offset);
    }
    // 중심이 하단 UI(y >= 610) 위로 가면 클릭할 수 없으므로 대상에서 뺀다.
    CHECK(vision::observe_battle_scene(frame, 500).bars.empty());
}

// (앱으로서 설명) 크기가 다르거나 JPEG 가 깨진 입력은 판독하지 않고 Python 과 같은 사유 문구를 낸다.
TEST_CASE("Frames that are not 1280x720 are rejected with the Python reason") {
    const cv::Mat small = cv::Mat::zeros(360, 640, CV_8UC3);
    const auto result = vision::classify_battle_frame(jpeg(small), msg::ReadingMode::Camera);
    CHECK(result.detail == "입력 이미지 해상도가 1280x720이 아님");
    CHECK_FALSE(result.camera.has_value());
    const auto garbage = vision::classify_battle_frame({1, 2, 3, 4}, msg::ReadingMode::Pattern);
    CHECK(garbage.detail == "입력 이미지 해상도가 1280x720이 아님");
    const auto analysis = vision::analyze(small);
    CHECK(analysis.detection.reason == "입력 이미지 해상도가 1280x720이 아님");
    CHECK(analysis.roi.cols == 205);
    CHECK(analysis.roi.rows == 110);
}

// (앱으로서 설명) 내 위치와 상대 방향 조합을 허용된 배치 목록의 번호(1..12)로 바꾼다. 허용되지 않은 조합은 0.
TEST_CASE("Pattern numbers follow the sorted allowed placements") {
    CHECK(vision::pattern_number(3, {6, 9}) == 1);
    CHECK(vision::pattern_number(6, {3, 9}) == 4);
    CHECK(vision::pattern_number(12, {3, 6}) == 10);
    CHECK(vision::pattern_number(12, {6, 9}) == 12);
    CHECK(vision::pattern_number(12, {3, 6, 9}) == 16);
    CHECK(vision::pattern_number(12, {3, 12}) == 0);
    CHECK(vision::pattern_number(12, {3}) == 0);
    CHECK(vision::pattern_number(12, {6, 3}) == 0);
}

// (앱으로서 설명) 미니맵 마름모 중심 근처는 방향을 정하지 않고, 바깥은 3·6·9·12시로 나눈다.
TEST_CASE("Direction is undefined near the diamond center and split by normalized axes") {
    CHECK_FALSE(vision::direction_at(117, 61).has_value());
    CHECK(vision::direction_at(176, 61) == 3);
    CHECK(vision::direction_at(117, 86) == 6);
    CHECK(vision::direction_at(59, 61) == 9);
    CHECK(vision::direction_at(117, 31) == 12);
}

// (앱으로서 설명) 퇴각(Retreat) 모드에서 Esc 메뉴·확인창 윤곽을 그려 퇴각 확인창을 읽어 내는지 확인한다.
TEST_CASE("Retreat mode reports the overlay with the Python detail text") {
    cv::Mat frame = blank_frame();
    const cv::Scalar light(220, 220, 220);
    // (언어/문법 설명) {300, 419} 는 std::initializer_list<int> 라 범위 기반 for 로 바로 돌 수 있다.
    for (int y : {300, 419}) cv::line(frame, {548, y}, {730, y}, light, 1);
    for (int x : {535, 744}) cv::line(frame, {x, 305}, {x, 412}, light, 1);
    for (int y : {389, 405}) {
        for (int x : {614, 684}) cv::line(frame, {x - 2, y}, {x + 46, y}, light, 1);
    }
    const auto dialog = vision::classify_battle_frame(jpeg(frame), msg::ReadingMode::Retreat);
    CHECK(dialog.retreat == msg::RetreatOverlay::Dialog);
    CHECK(dialog.detail == "퇴각 확인창 확인");
    CHECK(dialog.camera.has_value());
    CHECK_FALSE(dialog.scene.has_value());
    const auto nothing = vision::classify_battle_frame(jpeg(blank_frame()), msg::ReadingMode::Retreat);
    CHECK(nothing.retreat == msg::RetreatOverlay::NoOverlay);
    CHECK(nothing.detail == "퇴각 메뉴·확인창 미검출");
}

TEST_CASE("camera reconstructs the missing side at either horizontal ROI boundary") {
    for (int x : {-13, 168}) {
        auto roi = blank_roi();
        cv::rectangle(roi, cv::Rect(x, 35, 64, 45), kGray, 1);
        const auto read = vision::observe_camera(roi);
        REQUIRE(read.center);
        CHECK(read.center->x == Approx(x+31.5).margin(1));
        CHECK(read.center->y == Approx(57).margin(1));
    }
}

TEST_CASE("one full horizontal or vertical viewport edge identifies a unique map center") {
    auto roi = blank_roi();
    cv::line(roi, {85, 18}, {148, 18}, kGray);
    auto reading = vision::observe_camera(roi);
    REQUIRE(reading.center);
    CHECK(reading.center->x == Approx(116.5).margin(1));
    CHECK(reading.center->y == Approx(40).margin(1));
    roi = blank_roi();
    cv::line(roi, {60, 39}, {60, 83}, kGray);
    reading = vision::observe_camera(roi);
    REQUIRE(reading.center);
    CHECK(reading.center->x == Approx(91.5).margin(1));
    CHECK(reading.center->y == Approx(61).margin(1));
    roi = blank_roi();
    cv::line(roi, {85, 61}, {148, 61}, kGray);
    CHECK_FALSE(vision::observe_camera(roi).center);
}

TEST_CASE("portrait brightness is measured even without visible borders") {
    const auto read = [](const std::string& name) {
        auto frame = cv::imread(std::string(PI_SOURCE_DIR) + "/../F_image/" + name);
        REQUIRE_FALSE(frame.empty());
        return vision::classify_decoded(frame, msg::ReadingMode::Portraits).portraits.value();
    };
    const cv::Mat flat(720, 1280, CV_8UC3, cv::Scalar::all(60));
    const auto reading = vision::classify_decoded(flat, msg::ReadingMode::Portraits).portraits.value();
    for (double brightness : reading.brightness) CHECK(brightness == Approx(60));
    const auto baseline = read("활성화1.jpg");
    for (int n = 2; n <= 5; ++n) {
        const auto current = read("활성화" + std::to_string(n) + ".jpg");
        for (int slot = 0; slot < msg::kPortraitSlots; ++slot)
            CHECK(current.brightness[slot] > baseline.brightness[slot] * 0.9);
    }
    const auto dim = read("활성화_사망.png");
    CHECK(dim.brightness[0] < baseline.brightness[0] * 0.6);
}
