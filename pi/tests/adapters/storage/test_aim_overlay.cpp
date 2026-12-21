// 조준 진단 이미지(aim_overlay) 그리기 테스트.
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include "adapters/storage/aim_overlay.hpp"

using namespace pi;

namespace {

msg::Bytes gray_jpeg() {
    cv::Mat image(720, 1280, CV_8UC3, cv::Scalar(60, 60, 60));
    std::vector<std::uint8_t> out;
    cv::imencode(".jpg", image, out);
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(out));
}

}  // namespace

TEST_CASE("aim overlay draws the aim marker at the desktop point scaled to the frame") {
    const nlohmann::ordered_json overlay = {{"monster", {600, 300}}, {"ally", {1200, 750}}, {"aim", {760, 420}},
                                            {"target_box", {350, 150, 100, 100}}, {"direction", 9}};
    const msg::Bytes drawn = adapters::storage_detail::draw_aim_overlay(gray_jpeg(), overlay);
    REQUIRE(drawn);
    const cv::Mat image = cv::imdecode(*drawn, cv::IMREAD_COLOR);
    REQUIRE(image.cols == 1280);
    // 노트북 (760, 420) → 프레임 (507, 280) 에 노란 십자(B 낮음, G·R 높음).
    const cv::Vec3b aim = image.at<cv::Vec3b>(280, 507);
    CHECK(aim[0] < 120);
    CHECK(aim[1] > 180);
    CHECK(aim[2] > 180);
}

TEST_CASE("aim overlay keeps the original bytes when the image cannot be decoded") {
    const msg::Bytes broken = std::make_shared<const std::vector<std::uint8_t>>(std::vector<std::uint8_t>{1, 2, 3});
    CHECK(adapters::storage_detail::draw_aim_overlay(broken, nlohmann::ordered_json::object()) == broken);
}
