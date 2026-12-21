// 조준 진단 이미지 그리기 구현입니다(aim_overlay.hpp 설명 참고).
#include "adapters/storage/aim_overlay.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace pi::adapters::storage_detail {

namespace {

// kFrameScale 은 노트북 px → 진단 이미지(1280×720 frame) px 배율입니다.
// 판단 계층은 조준 값을 노트북 px 로 보내고, 이미지는 노트북이 줄여 보낸 프레임이라 1/1.5 로 되돌린다.
constexpr double kFrameScale = 1280.0 / 1920.0;

// point_of 는 overlay 의 [x, y] 를 이미지 좌표로 바꿉니다(desktop 이면 배율 적용, 형식이 틀리면 비어 있음).
// 값 하나가 빠져도 나머지는 그리도록 칸마다 따로 읽는다.
std::optional<cv::Point> point_of(const nlohmann::ordered_json& overlay, const char* key, bool desktop = true) {
    if (!overlay.contains(key)) return std::nullopt;
    const auto& value = overlay.at(key);
    if (!value.is_array() || value.size() != 2 || !value[0].is_number() || !value[1].is_number()) return std::nullopt;
    const double scale = desktop ? kFrameScale : 1.0;
    return cv::Point(cvRound(value[0].get<double>() * scale), cvRound(value[1].get<double>() * scale));
}

// box_of 는 overlay 의 [x, y, w, h](frame px)를 사각형으로 바꿉니다(형식이 틀리면 빈 사각형).
// 색 묶음 상자는 판독 좌표(frame px) 그대로 온다.
cv::Rect box_of(const nlohmann::ordered_json& value) {
    if (!value.is_array() || value.size() != 4) return {};
    for (const auto& item : value)
        if (!item.is_number()) return {};
    return {value[0].get<int>(), value[1].get<int>(), value[2].get<int>(), value[3].get<int>()};
}

// text_of 는 문구 한 줄에 넣을 값을 문자열로 바꿉니다(없으면 '-').
// 수치 문구가 JSON 형식 그대로 보이게 dump 를 쓴다.
std::string text_of(const nlohmann::ordered_json& overlay, const char* key) {
    if (!overlay.contains(key)) return "-";
    const auto& value = overlay.at(key);
    return value.is_string() ? value.get<std::string>() : value.dump();
}

}  // namespace

msg::Bytes draw_aim_overlay(const msg::Bytes& jpeg, const nlohmann::ordered_json& overlay) {
    if (!jpeg || jpeg->empty()) return jpeg;
    try {
        cv::Mat image = cv::imdecode(cv::Mat(1, static_cast<int>(jpeg->size()), CV_8U, const_cast<std::uint8_t*>(jpeg->data())),
                                     cv::IMREAD_COLOR);
        if (image.empty()) return jpeg;
        const cv::Scalar green(0, 200, 0), white(255, 255, 255), red(0, 0, 255), blue(255, 80, 0), cyan(255, 255, 0),
            yellow(0, 255, 255);
        if (overlay.contains("clusters"))
            for (const auto& box : overlay.at("clusters")) cv::rectangle(image, box_of(box), green, 1);
        if (overlay.contains("target_box")) cv::rectangle(image, box_of(overlay.at("target_box")), green, 2);
        const auto ally = point_of(overlay, "ally");
        const auto monster = point_of(overlay, "monster");
        if (ally && monster) cv::line(image, *monster, *ally, cyan, 1, cv::LINE_AA);  // 조준선(화면 밖 아군까지 자르지 않고 그린다)
        if (const auto p = point_of(overlay, "skin_center")) cv::circle(image, *p, 5, white, 2);
        if (monster) cv::drawMarker(image, *monster, red, cv::MARKER_SQUARE, 10, 2);
        if (const auto p = point_of(overlay, "ally_raw")) cv::drawMarker(image, *p, blue, cv::MARKER_STAR, 14, 2);
        if (ally) cv::drawMarker(image, *ally, cyan, cv::MARKER_DIAMOND, 12, 2);
        if (const auto p = point_of(overlay, "aim")) cv::drawMarker(image, *p, yellow, cv::MARKER_CROSS, 16, 2);
        const std::vector<std::string> lines = {
            "BATTLE DEBUG (color)",
            "Target     : " + text_of(overlay, "direction") + " / index " + text_of(overlay, "index"),
            "Camera     : " + text_of(overlay, "camera_source"),
            "Monster    : " + text_of(overlay, "monster"),
            "Ally       : " + text_of(overlay, "ally"),
            "Aim        : " + text_of(overlay, "aim"),
            "Lead       : " + text_of(overlay, "lead_px") + " -> " + text_of(overlay, "applied_lead_px"),
            "Line error : " + text_of(overlay, "line_error_px"),
        };
        int y = 18;
        for (const auto& line : lines) {
            cv::putText(image, line, {image.cols - 420, y}, cv::FONT_HERSHEY_SIMPLEX, 0.45, cv::Scalar(0, 0, 0), 3, cv::LINE_AA);
            cv::putText(image, line, {image.cols - 420, y}, cv::FONT_HERSHEY_SIMPLEX, 0.45, white, 1, cv::LINE_AA);
            y += 18;
        }
        std::vector<std::uint8_t> out;
        if (!cv::imencode(".jpg", image, out)) return jpeg;
        return std::make_shared<const std::vector<std::uint8_t>>(std::move(out));
    } catch (const cv::Exception&) {
        return jpeg;
    }
}

}  // namespace pi::adapters::storage_detail
