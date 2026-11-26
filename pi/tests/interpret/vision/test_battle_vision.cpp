// legacy/tests/test_battle_vision.py 의 판독 시나리오(합성 이미지)를 옮긴 테스트.
// 조준 계산(visible_enemy_group·attack_cursor) 시나리오는 판단 계층 담당이 옮긴다.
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

namespace vision = pi::interpret::vision;
namespace msg = pi::msg;
using Catch::Approx;

namespace {

const cv::Scalar kGray(200, 200, 200);

cv::Mat blank_roi() { return cv::Mat::zeros(110, 219, CV_8UC3); }

cv::Mat blank_frame() { return cv::Mat::zeros(720, 1280, CV_8UC3); }

cv::Mat roi_of(cv::Mat& frame) {
    return frame(cv::Range(vision::kCropY1, vision::kCropY2), cv::Range(vision::kCropX1, vision::kCameraX2));
}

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

TEST_CASE("Minimap rectangle uses the real bottom when unit dots extend the bounds") {
    cv::Mat roi = blank_roi();
    cv::rectangle(roi, {110, 42}, {173, 85}, kGray, 1);
    cv::line(roi, {110, 86}, {110, 89}, kGray, 1);
    const auto camera = vision::observe_camera(roi);
    REQUIRE(camera.center.has_value());
    CHECK(camera.center->x == Approx(141.5).margin(1));
    CHECK(camera.center->y == Approx(63.5).margin(1));
}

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

TEST_CASE("Center overlay suppresses health bar aim") {
    cv::Mat frame = blank_frame();
    fill(frame, 320, 400, 520, 760, {187, 222, 239});
    fill(frame, 334, 378, 615, 671, {18, 36, 56});
    const auto scene = vision::observe_battle_scene(frame);
    CHECK(scene.center_overlay);
    CHECK(scene.bars.empty());
}

TEST_CASE("Opening patterns allow only me and two other groups") {
    // Python 은 판독 함수를 patch 했다. C++ 는 상대 묶음 수가 다른 실제 프레임을 그려 같은 문구를 확인한다.
    for (const auto& others : std::vector<std::vector<int>>{{}, {3}, {3, 6}, {3, 6, 9}}) {
        INFO("others " << others.size());
        const auto result = vision::classify_battle_frame(jpeg(opening_frame(others)), msg::ReadingMode::Pattern);
        if (others.size() == 2) {
            REQUIRE(result.pattern.has_value());
            CHECK(result.pattern->others == std::vector<int>{3, 6});
        } else {
            CHECK_FALSE(result.pattern.has_value());
            const std::string expected = "아군 포함 " + std::to_string(others.size() + 1) + "부대 감지";
            CHECK(result.detail.find(expected) != std::string::npos);
            CHECK(result.detail.starts_with("예외 패턴 · "));
            CHECK(result.direction == 12);
        }
    }
}

TEST_CASE("Reads health bars near the right edge of the playfield") {
    cv::Mat frame = blank_frame();
    fill(frame, 180, 185, 1024, 1110, {43, 90, 220});
    fill(frame, 186, 189, 1024, 1110, {210, 171, 140});
    const auto scene = vision::observe_battle_scene(frame);
    REQUIRE(scene.bars.size() == 1);
    CHECK(scene.bars[0].anchor.x == 1067);
}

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

TEST_CASE("Pattern numbers follow the sorted allowed placements") {
    CHECK(vision::pattern_number(3, {6, 9}) == 1);
    CHECK(vision::pattern_number(6, {3, 9}) == 4);
    CHECK(vision::pattern_number(12, {3, 6}) == 10);
    CHECK(vision::pattern_number(12, {6, 9}) == 12);
    CHECK(vision::pattern_number(12, {3, 12}) == 0);
    CHECK(vision::pattern_number(12, {3}) == 0);
    CHECK(vision::pattern_number(12, {6, 3}) == 0);
}

TEST_CASE("Direction is undefined near the diamond center and split by normalized axes") {
    CHECK_FALSE(vision::direction_at(117, 61).has_value());
    CHECK(vision::direction_at(176, 61) == 3);
    CHECK(vision::direction_at(117, 86) == 6);
    CHECK(vision::direction_at(59, 61) == 9);
    CHECK(vision::direction_at(117, 31) == 12);
}

TEST_CASE("Retreat mode reports the overlay with the Python detail text") {
    cv::Mat frame = blank_frame();
    const cv::Scalar light(220, 220, 220);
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
