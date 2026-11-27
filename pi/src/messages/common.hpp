/*
 * [파일 개요] src/messages/common.hpp — 모든 메시지가 공유하는 기본 값 타입
 *
 * (앱으로서 설명)
 *   다른 messages/ 아래 .hpp (packet, state, frame, hid, storage, ui) 가 모두 이 파일을 include 한다.
 *   JSON 타입 별칭(Json), 큰 바이트열 공유 타입(Bytes: JPEG 사진·원본 패킷), 좌표 점(PointF/PointI)이 여기 있다.
 *
 * (개발지식을 위한 설명)
 *   messages/ 는 계층 사이의 "계약(contract)" 이다. 계층끼리는 서로의 헤더를 include 하지 못하고(tools/check_layers.cmake 가 검사)
 *   오직 messages/·bus/·common/ 만 공유한다. 그래서 공통 타입은 반드시 이쪽에 있어야 한다.
 *   메시지는 "불변 값 객체(immutable value object)" 로 다룬다. 만든 뒤 바꾸지 않으니 여러 계층이 동시에 읽어도 안전하다.
 *   큰 데이터는 shared_ptr<const ...> 로 한 벌만 두고 여러 구독자가 포인터만 나눠 가진다(복사 비용 절감).
 *
 * (언어/문법 설명)
 *   using 별칭, shared_ptr<const T>(가리키는 대상을 바꿀 수 없는 공유 포인터), C++20 기본 비교 연산자(= default) 가 쓰인다.
 */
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
#include <optional>  // (언어/문법 설명) std::optional<T>: "값이 있거나 없거나" 를 표현하는 C++17 타입. null 대신 쓴다.
#include <string>
#include <vector>

#include <nlohmann/json.hpp>  // (개발지식을 위한 설명) 외부 라이브러리 nlohmann/json. 헤더만으로 쓰는 JSON 라이브러리.

namespace pi::msg {

using Json = nlohmann::json;  // (언어/문법 설명) 타입 별칭. 이후 msg::Json 으로 짧게 쓴다.
/*
 * (앱으로서 설명) 노트북에서 받은 JPEG, 캡처한 원본 TCP 페이로드 같은 큰 바이트열을 메시지에 실을 때 쓰는 타입.
 * (개발지식을 위한 설명) 버스는 메시지를 "값으로 복사" 하므로, vector 를 그대로 넣으면 수백 KB 가 매번 복사된다.
 *   shared_ptr 이면 복사해도 포인터와 참조 계수만 늘어난다. const 라서 아무도 내용을 바꿀 수 없어 스레드 간 공유가 안전하다.
 * (언어/문법 설명) std::uint8_t 는 0~255 부호 없는 8비트 정수, 즉 바이트.
 */
using Bytes = std::shared_ptr<const std::vector<std::uint8_t>>;

/*
 * (앱으로서 설명) 화면 판독 결과(미니맵 점, 체력바 발밑점)와 조준 계산에 쓰는 소수 좌표.
 * (언어/문법 설명)
 *   bool operator==(const PointF&) const = default; 는 C++20 "기본 비교". 모든 멤버를 순서대로 == 비교하는 코드를
 *   컴파일러가 만들어 준다. 테스트에서 REQUIRE(a == b) 처럼 쓸 수 있다.
 */
// PointF 는 실수 좌표 한 점입니다.
// 화면 판독·조준 계산은 소수점 좌표로 하고 HID 에 보낼 때만 정수로 반올림하므로 실수 타입을 따로 둡니다.
struct PointF {
    double x = 0;
    double y = 0;
    bool operator==(const PointF&) const = default;
};

/*
 * (앱으로서 설명) 게임 타일 좌표(패킷에서 온 캐릭터·몬스터 위치)와 HID 로 보낼 노트북 화면 픽셀 좌표.
 * (개발지식을 위한 설명) 같은 "x, y" 라도 정수/실수를 타입으로 나눠, 반올림 안 한 값이 HID 로 새는 실수를 컴파일러가 막게 한다.
 */
// PointI 는 정수 좌표 한 점입니다.
// 게임 타일 좌표와 HID 데스크톱 픽셀은 정수라서, 실수와 섞이지 않게 타입으로 구분합니다.
struct PointI {
    int x = 0;
    int y = 0;
    bool operator==(const PointI&) const = default;
};

/*
 * (앱으로서 설명) 화면 adapter 가 JPEG 를, 캡처 adapter 가 원본 패킷을 메시지에 넣을 때 부른다.
 * (언어/문법 설명)
 *   - inline: 헤더에 함수 정의를 두어도 여러 .cpp 에서 include 할 때 "중복 정의" 링크 오류가 나지 않게 한다.
 *   - 매개변수를 값으로 받고(std::vector data) std::move 로 make_shared 에 넘긴다. 호출자가 std::move 로 넘기면
 *     복사가 한 번도 일어나지 않는다("값으로 받아 이동" 관용구, sink argument).
 */
// make_bytes 는 바이트열을 메시지에 실을 수 있는 공유 포인터로 만듭니다.
// JPEG·원본 패킷처럼 여러 구독자가 읽는 큰 값을 한 번만 복사하게 합니다.
inline Bytes make_bytes(std::vector<std::uint8_t> data) {
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(data));
}

}  // namespace pi::msg
