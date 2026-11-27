/*
 * [파일 개요] tests/bus/test_messages_compile.cpp
 * (앱으로서 설명) 계층 사이 계약인 src/messages 의 .hpp 들 가 한 번역 단위에서 함께 컴파일되는지 보는 "컴파일 테스트"다.
 *   메시지 헤더끼리 이름이 충돌하거나 include 가 빠지면 여기서 먼저 깨진다.
 * (개발지식을 위한 설명) 실행 결과보다 "컴파일된다"는 사실 자체가 검사 대상인 테스트다. 메시지가 복사 가능한 값 타입인지도 함께 본다
 *   (버스는 메시지를 값으로 복사해 큐에 넣으므로 값 타입이어야 한다).
 */
#include <catch2/catch_test_macros.hpp>

#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

// (앱으로서 설명) PacketEvent 의 decoded(variant)에 CombatMode 를 넣고 복사해도 값이 유지되는지, Phase 문구가 한국어로 나오는지 본다.
TEST_CASE("Message headers compile together and are value types") {
    pi::msg::PacketEvent event;
    // (언어/문법 설명) decoded 는 std::variant 다. 대입하면 그 타입이 "현재 들어 있는 대안"이 된다.
    event.decoded = pi::msg::CombatMode{0x10, true};
    // (언어/문법 설명) 복사 초기화: 기본 복사 생성자가 모든 멤버를 값으로 복사한다.
    pi::msg::PacketEvent copy = event;
    // (언어/문법 설명) std::get<T>(variant) 는 지금 들어 있는 대안이 T 일 때 그 값을, 아니면 std::bad_variant_access 예외를 던진다.
    CHECK(std::get<pi::msg::CombatMode>(copy.decoded).combat);
    CHECK(std::string(pi::msg::phase_text(pi::msg::Phase::Battle)) == "전투");
}
