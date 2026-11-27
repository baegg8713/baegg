/*
 * [파일 개요] ui/preview.hpp
 * (앱으로서 설명) 연결 탭의 '수신 화면 보기' 창과 '노트북 화면' 탭(노트북 화면 미리보기)에 쓰는 이미지 도구. 화면 adapter 가 보낸 JPEG 를
 *   GL 텍스처로 올릴 수 있는 RGBA 픽셀로 바꾸고, 창 크기에 맞춰 줄인 표시 크기를 계산한다.
 * (개발지식을 위한 설명) GL 호출(application.cpp)과 순수 계산(여기)을 떼어 놓아 GPU 없이 테스트할 수 있게 했다(관심사 분리).
 */
// 노트북 화면 미리보기용 이미지 도구입니다(JPEG → RGBA, 크기 맞추기).
// GL 텍스처로 올리기 전 단계를 GL 없이 테스트하려고 그리기 코드와 떼어 둡니다.
#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "messages/common.hpp"

namespace pi::ui {

// RgbaImage 는 한 줄에 width×4 바이트인 RGBA 이미지입니다(GL_RGBA·GL_UNSIGNED_BYTE 로 바로 올릴 수 있다).
// (개발지식을 위한 설명) RGBA 는 픽셀당 4바이트(빨강·초록·파랑·투명도). pixels 크기 = width × height × 4.
struct RgbaImage {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

// decode_jpeg_rgba 는 JPEG 바이트를 RGBA 로 풉니다. 비었거나 깨졌으면 nullopt.
// OpenCV imdecode 는 BGR 이라 GL 이 바로 쓰도록 RGBA 로 바꾼다.
// (언어/문법 설명) std::optional<T>: 값이 있거나(T) 없거나(std::nullopt). 예외나 특수값 없이 '실패할 수 있음'을 타입으로 표현한다.
std::optional<RgbaImage> decode_jpeg_rgba(const msg::Bytes& jpeg);

// fit_within 은 가로세로 비율을 지키며 max 안에 들어가는 크기입니다(줄이기만 하고 키우지 않는다).
// Python PIL thumbnail((960,540)) 처럼 '수신 화면 보기' 창이 화면보다 커지지 않게 한다.
// (언어/문법 설명) std::pair<int,int>: 두 값을 묶은 간단한 쌍. 호출 측에서 'auto [w, h] = fit_within(...)' 구조적 바인딩으로 풀 수 있다.
std::pair<int, int> fit_within(int width, int height, int max_width, int max_height);

}  // namespace pi::ui
