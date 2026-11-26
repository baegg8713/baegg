// 메시지 계약에서 함께 쓰는 기본 타입입니다.
// 모든 계층이 이 디렉터리(messages/)만 공유하고 서로의 헤더를 include 하지 않게 하려고, 공통 값 타입을 여기 둡니다.
//
// 메시지 규칙
// - 메시지는 값 타입(struct)이고 만든 뒤 바꾸지 않는다. 큰 바이트열은 shared_ptr<const ...> 로 공유해 복사를 피한다.
// - 시간: *_wall 은 epoch 초(double, 패킷·로그 기준), *_mono 는 steady_clock 초(double, 간격·마감 기준).
// - 좌표계는 이름에 드러낸다: desktop(1920×1080 노트북 픽셀), frame(1280×720 수신 프레임), minimap(219×110 ROI), game(게임 타일).
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace pi::msg {

using Json = nlohmann::json;
using Bytes = std::shared_ptr<const std::vector<std::uint8_t>>;

// PointF 는 실수 좌표 한 점입니다.
// 화면 판독·조준 계산은 소수점 좌표로 하고 HID 에 보낼 때만 정수로 반올림하므로 실수 타입을 따로 둡니다.
struct PointF {
    double x = 0;
    double y = 0;
    bool operator==(const PointF&) const = default;
};

// PointI 는 정수 좌표 한 점입니다.
// 게임 타일 좌표와 HID 데스크톱 픽셀은 정수라서, 실수와 섞이지 않게 타입으로 구분합니다.
struct PointI {
    int x = 0;
    int y = 0;
    bool operator==(const PointI&) const = default;
};

// make_bytes 는 바이트열을 메시지에 실을 수 있는 공유 포인터로 만듭니다.
// JPEG·원본 패킷처럼 여러 구독자가 읽는 큰 값을 한 번만 복사하게 합니다.
inline Bytes make_bytes(std::vector<std::uint8_t> data) {
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(data));
}

}  // namespace pi::msg
