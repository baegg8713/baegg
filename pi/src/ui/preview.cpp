#include "ui/preview.hpp"

#include <algorithm>
#include <cmath>
#include <exception>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace pi::ui {

std::optional<RgbaImage> decode_jpeg_rgba(const msg::Bytes& jpeg) {
    if (!jpeg || jpeg->empty()) return std::nullopt;
    try {
        cv::Mat encoded(1, static_cast<int>(jpeg->size()), CV_8UC1, const_cast<std::uint8_t*>(jpeg->data()));
        cv::Mat bgr = cv::imdecode(encoded, cv::IMREAD_COLOR);
        if (bgr.empty()) return std::nullopt;
        cv::Mat rgba;
        cv::cvtColor(bgr, rgba, cv::COLOR_BGR2RGBA);
        RgbaImage image;
        image.width = rgba.cols;
        image.height = rgba.rows;
        image.pixels.assign(rgba.data, rgba.data + rgba.total() * rgba.elemSize());
        return image;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::pair<int, int> fit_within(int width, int height, int max_width, int max_height) {
    if (width <= 0 || height <= 0 || max_width <= 0 || max_height <= 0) return {0, 0};
    double scale = std::min({1.0, static_cast<double>(max_width) / width, static_cast<double>(max_height) / height});
    int fitted_width = std::max(1, static_cast<int>(std::lround(width * scale)));
    int fitted_height = std::max(1, static_cast<int>(std::lround(height * scale)));
    return {std::min(fitted_width, max_width), std::min(fitted_height, max_height)};
}

}  // namespace pi::ui
