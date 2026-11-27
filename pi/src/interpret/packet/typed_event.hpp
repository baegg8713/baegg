/*
 * [파일 개요] typed_event.hpp — JSON 해석 결과 → 타입 있는 사건(msg::Decoded) 변환 선언
 *
 * (앱으로서 설명) decode.cpp 의 결과는 Python 과 똑같은 키의 JSON 이다. 상태 계층(state/)이 문자열 키를 직접 읽으면
 *   키 이름 오타를 컴파일러가 못 잡고 계층 사이 결합이 커진다. 그래서 상태 계층이 쓰는 kind 만 messages/packet.hpp 의 struct
 *   (예: 위치 갱신, 전투 진입, 포만감)로 바꿔 PacketEvent.decoded 에 싣는다. 나머지 kind 는 OtherKind 다.
 *
 * (개발지식을 위한 설명) "경계에서 한 번 파싱하라(parse, don't validate)" 원칙: 느슨한 데이터(JSON)를 계층 경계에서
 *   엄격한 타입으로 바꾸면, 안쪽 코드는 타입 시스템의 보호를 받는다.
 * (언어/문법 설명) msg::Decoded 는 std::variant<여러 struct...> 로, 여러 타입 중 정확히 하나를 담는 타입 안전 union 이다.
 *   받는 쪽은 std::visit 이나 std::get_if 로 어떤 타입인지 보고 처리한다.
 */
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
