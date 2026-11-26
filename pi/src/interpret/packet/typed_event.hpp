// 해석 결과 dict(JSON)를 상태 계층이 쓰는 타입 있는 사건(msg::Decoded)으로 바꾸는 함수입니다.
// 상태 계층이 문자열 키를 몰라도 되게 하려는 것이고, 키 이름(x_candidate 등)을 아는 곳을 해석 계층 하나로 모은다.
#pragma once

#include <string>

#include "game_lookup.hpp"
#include "messages/packet.hpp"

namespace pi::interpret::packet {

// to_decoded 는 kind 와 decoded dict 를 msg::Decoded 로 바꿉니다.
// 상태 계층이 쓰지 않는 kind(그리고 tcp_fragment·decode_error)는 OtherKind 이다. 필드가 빠졌으면 기본값으로 둔다.
// 정수는 메시지 타입의 폭으로 자른다(예: 위치 갱신 x 가 32비트를 넘으면 int 로 잘린다. 실제 좌표는 16비트 이하).
msg::Decoded to_decoded(const std::string& kind, const Json& fields);

}  // namespace pi::interpret::packet
