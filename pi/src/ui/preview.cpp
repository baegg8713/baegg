/*
 * [파일 개요] ui/preview.cpp
 * (앱으로서 설명) 미리보기 JPEG 디코딩과 크기 맞추기 구현. 실패하면 조용히 nullopt 를 돌려주고, 화면은 이전 이미지를 유지한다.
 * (개발지식을 위한 설명) OpenCV 를 사용한다. cv::imdecode 는 메모리 안의 압축 이미지(JPEG)를 풀어 BGR 순서 행렬(cv::Mat)을 만든다.
 *   OpenGL 은 RGBA 순서를 기대하므로 cvtColor 로 채널 순서를 바꾼다.
 */
#include "ui/preview.hpp"

#include <algorithm>
#include <cmath>
#include <exception>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace pi::ui {

/*
 * (언어/문법 설명) msg::Bytes 는 shared_ptr<const vector<uint8_t>> 이다. '!jpeg' 는 포인터가 비었는지, '->' 는 가리키는 vector 접근.
 *   cv::Mat encoded(...) 는 데이터를 복사하지 않고 기존 버퍼를 감싸기만 한다. OpenCV API 가 non-const 포인터를 받아서
 *   const_cast 로 const 를 떼지만, imdecode 는 읽기만 하므로 안전하다.
 *   try/catch: OpenCV 는 잘못된 입력에 cv::Exception(std::exception 파생)을 던질 수 있어 잡아서 nullopt 로 바꾼다.
 */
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
        image.pixels.assign(rgba.data, rgba.data + rgba.total() * rgba.elemSize());  // (언어/문법 설명) 포인터 구간 [시작, 끝) 을 vector 로 복사. total()=픽셀 수, elemSize()=픽셀당 바이트(4).
        return image;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

/*
 * (개발지식을 위한 설명) 비율 유지 축소: 가로·세로 각각의 축소 비율 중 작은 값을 쓰고, 1.0 을 함께 넣어 확대는 하지 않는다.
 * (언어/문법 설명) std::min({a, b, c}) 는 initializer_list 판 min. std::lround 는 반올림 후 long 으로.
 */
std::pair<int, int> fit_within(int width, int height, int max_width, int max_height) {
    if (width <= 0 || height <= 0 || max_width <= 0 || max_height <= 0) return {0, 0};
    double scale = std::min({1.0, static_cast<double>(max_width) / width, static_cast<double>(max_height) / height});
    int fitted_width = std::max(1, static_cast<int>(std::lround(width * scale)));
    int fitted_height = std::max(1, static_cast<int>(std::lround(height * scale)));
    return {std::min(fitted_width, max_width), std::min(fitted_height, max_height)};
}

}  // namespace pi::ui
