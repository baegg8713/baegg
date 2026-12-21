// 색상 식별 모드 판독(색상 부대 검출·흰 사각형 테두리 매칭·배경 이동량) 테스트. 합성 이미지는 JPEG 로 한 번 압축해 실제 수신 프레임처럼 만든다.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "interpret/vision/border_match.hpp"
#include "interpret/vision/camera_motion.hpp"
#include "interpret/vision/color_detector.hpp"
#include "interpret/vision/frame_analysis.hpp"

namespace vision = pi::interpret::vision;
namespace msg = pi::msg;
using Catch::Approx;

namespace {

const cv::Scalar kMagenta(255, 0, 255);

cv::Mat jpeg_round_trip(const cv::Mat& image, int quality = 80) {
    std::vector<std::uint8_t> bytes;
    cv::imencode(".jpg", image, bytes, {cv::IMWRITE_JPEG_QUALITY, quality});
    return cv::imdecode(bytes, cv::IMREAD_COLOR);
}

// 갈색·녹색 계열 무늬의 전투 배경(1280×720). 무늬가 있어야 위상 상관이 이동량을 잰다.
cv::Mat textured_frame(int seed = 7) {
    cv::Mat noise(720, 1280, CV_8UC3);
    cv::RNG rng(seed);
    rng.fill(noise, cv::RNG::UNIFORM, cv::Scalar(30, 60, 70), cv::Scalar(70, 120, 120));
    cv::GaussianBlur(noise, noise, cv::Size(0, 0), 3);
    return noise;
}

void blob(cv::Mat& frame, int x, int y, int rx = 14, int ry = 22, cv::Scalar color = kMagenta) {
    cv::ellipse(frame, cv::Point(x, y), cv::Size(rx, ry), 0, 0, 360, color, cv::FILLED);
}

msg::ColorDetectParams magenta() { return msg::ColorDetectParams{}; }

}  // namespace

TEST_CASE("color scene groups nearby magenta monsters into one squad per area") {
    cv::Mat frame = textured_frame();
    for (int x : {380, 410, 440}) blob(frame, x, 200);   // A 부대(세 마리가 붙어 있음)
    for (int x : {380, 410}) blob(frame, x, 250);
    for (int x : {880, 915}) blob(frame, x, 450);         // B 부대
    blob(frame, 700, 100, 2, 2);                          // 면적이 작은 잡음
    const auto scene = vision::observe_color_scene(jpeg_round_trip(frame), magenta());
    REQUIRE(scene.clusters.size() == 2);
    CHECK_FALSE(scene.center_overlay);
    const auto& a = scene.clusters[0];
    CHECK(a.pixels > scene.clusters[1].pixels);
    // 밀도 중심은 A 부대의 몬스터들이 모인 범위(380~440, 200~250) 안에 있다.
    CHECK(a.center.x > 380);
    CHECK(a.center.x < 440);
    CHECK(a.center.y > 200);
    CHECK(a.center.y < 250);
    CHECK_FALSE(a.edge);
    const auto& b = scene.clusters[1];
    CHECK(b.center.x == Approx(897).margin(8));
    CHECK(b.center.y == Approx(450).margin(5));
}

TEST_CASE("density center stays on the main squad when one monster stands apart") {
    cv::Mat frame = textured_frame();
    for (int x : {500, 530, 560})
        for (int y : {300, 345}) blob(frame, x, y);
    blob(frame, 640, 320);  // 묶음 간격(30px) 안이지만 주력에서 떨어진 한 마리
    auto params = magenta();
    params.group_gap_px = 60;
    const auto scene = vision::observe_color_scene(jpeg_round_trip(frame), params);
    REQUIRE(scene.clusters.size() == 1);
    const auto& squad = scene.clusters[0];
    // 전체 무게중심은 떨어진 한 마리 쪽으로 끌리지만, 밀도 중심은 주력(500~560, 300~345) 안에 남는다.
    CHECK(squad.centroid.x > 540);
    CHECK(squad.center.x < squad.centroid.x);
    CHECK(squad.center.x > 490);
    CHECK(squad.center.x < 560);
    CHECK(squad.center.y > 290);
    CHECK(squad.center.y < 355);
}

TEST_CASE("hue range wraps around 179 for red skins") {
    cv::Mat frame = textured_frame();
    blob(frame, 600, 300, 20, 30, cv::Scalar(0, 0, 255));
    auto params = magenta();
    params.h_min = 170;
    params.h_max = 10;
    const auto scene = vision::observe_color_scene(jpeg_round_trip(frame), params);
    REQUIRE(scene.clusters.size() == 1);
    CHECK(scene.clusters[0].center.x == Approx(600).margin(3));
}

TEST_CASE("color clusters touching the playfield border are marked as cut") {
    cv::Mat frame = textured_frame();
    blob(frame, 165, 300, 20, 30);
    const auto scene = vision::observe_color_scene(jpeg_round_trip(frame), magenta());
    REQUIRE(scene.clusters.size() == 1);
    CHECK(scene.clusters[0].edge);
}

TEST_CASE("color scene reports the center banner instead of clusters") {
    cv::Mat frame = textured_frame();
    blob(frame, 400, 200);
    cv::rectangle(frame, cv::Rect(548, 328, 184, 65), cv::Scalar(230, 230, 230), cv::FILLED);
    const auto scene = vision::observe_color_scene(frame, magenta());
    CHECK(scene.center_overlay);
    CHECK(scene.clusters.empty());
}

TEST_CASE("border matching recovers a view box whose lines are partly hidden") {
    cv::Mat roi = cv::Mat::zeros(110, 219, CV_8UC3);
    const cv::Scalar white(235, 235, 235);
    const cv::Rect box(80, 30, 64, 45);
    cv::rectangle(roi, box, white, 1);
    // 부대 점과 JPEG 손실로 위 변 일부와 왼쪽 변 절반이 사라진 상황.
    cv::line(roi, {95, 30}, {120, 30}, cv::Scalar(0, 0, 0), 1);
    cv::line(roi, {80, 50}, {80, 74}, cv::Scalar(0, 0, 0), 1);
    cv::circle(roi, {143, 50}, 3, cv::Scalar(255, 200, 0), cv::FILLED);
    const auto match = vision::match_box_border(jpeg_round_trip(roi, 90), 0.6);
    REQUIRE(match);
    CHECK(match->center.x == Approx(80 + 31.5).margin(1));
    CHECK(match->center.y == Approx(30 + 22).margin(1));
    CHECK(match->score > 0.6);
}

TEST_CASE("border matching refuses a minimap without a view box or with a white blob") {
    CHECK_FALSE(vision::match_box_border(cv::Mat::zeros(110, 219, CV_8UC3), 0.6));
    cv::Mat roi = cv::Mat::zeros(110, 219, CV_8UC3);
    cv::rectangle(roi, cv::Rect(80, 30, 64, 45), cv::Scalar(240, 240, 240), cv::FILLED);
    CHECK_FALSE(vision::match_box_border(roi, 0.6));
}

TEST_CASE("phase correlation measures the camera movement opposite to the background shift") {
    const cv::Mat before = textured_frame(11);
    // 카메라가 오른쪽으로 30px·위로 12px 가면 배경은 왼쪽으로 30px·아래로 12px 간다.
    cv::Mat after;
    const cv::Mat shift = (cv::Mat_<double>(2, 3) << 1, 0, -30, 0, 1, 12);
    cv::warpAffine(before, after, shift, before.size(), cv::INTER_LINEAR, cv::BORDER_REFLECT);
    blob(after, 600, 300);  // 움직이는 몬스터 하나가 끼어도 구역 중앙값으로 버틴다
    const auto estimate = vision::estimate_motion(vision::motion_gray(jpeg_round_trip(before)),
                                                  vision::motion_gray(jpeg_round_trip(after)), 0.1);
    REQUIRE(estimate);
    CHECK(estimate->shift.x == Approx(30).margin(1.5));
    CHECK(estimate->shift.y == Approx(-12).margin(1.5));
    CHECK(estimate->agreeing >= 2);
}

TEST_CASE("phase correlation gives up on unrelated frames") {
    // 장면이 바뀐 것과 같은 상황: 같은 무늬를 뒤집으면 두 프레임 사이에 평행 이동 관계가 없다.
    const cv::Mat before = textured_frame(1);
    cv::Mat after;
    cv::flip(before, after, -1);
    const auto estimate = vision::estimate_motion(vision::motion_gray(before), vision::motion_gray(after), 0.1);
    if (estimate) WARN("shift " << estimate->shift.x << "," << estimate->shift.y << " r " << estimate->response << " n " << estimate->agreeing);
    CHECK_FALSE(estimate);
}

TEST_CASE("camera reading in color mode adds color clusters and a motion image instead of health bars") {
    cv::Mat frame = textured_frame();
    blob(frame, 500, 300);
    const auto analysis = vision::classify_decoded(jpeg_round_trip(frame), msg::ReadingMode::Camera, 0, magenta());
    REQUIRE(analysis.camera);
    CHECK_FALSE(analysis.scene);
    REQUIRE(analysis.color);
    CHECK(analysis.color->clusters.size() == 1);
    CHECK_FALSE(analysis.motion_gray.empty());
    // 색 조건이 없으면 기존 체력바 판독 그대로다.
    const auto hp = vision::classify_decoded(jpeg_round_trip(frame), msg::ReadingMode::Camera, 0);
    CHECK(hp.scene);
    CHECK_FALSE(hp.color);
    CHECK(hp.motion_gray.empty());
}
