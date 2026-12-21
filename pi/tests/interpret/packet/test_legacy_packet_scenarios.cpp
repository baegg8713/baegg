// legacy/tests/test_pi_app.py 에서 패킷 해석(decode·PacketEvidence)을 쓰던 시나리오를 옮겼다.
/*
 * [파일 개요] tests/interpret/packet/test_legacy_packet_scenarios.cpp
 * (앱으로서 설명) 전투 거절 공지(C2S 0x30DE), 전투 결과 스냅숏의 압축 엔티티, 4011 말하기 패킷의 형식 오류처럼
 *   앱의 판단에 직접 쓰이는 패킷 해석 시나리오를 손으로 만든 바이트로 확인한다.
 * (개발지식을 위한 설명) 클라이언트→서버(C2S) 8000 메시지는 17바이트 키 SHORT_CLIENT_MASK 로 XOR 마스킹되어 있다.
 *   테스트가 평문 값을 직접 마스킹해 패킷을 만들고, 디코더가 다시 풀어 같은 값을 얻는지 왕복(round-trip)으로 확인한다.
 */
#include <catch2/catch_test_macros.hpp>

#include "helpers.hpp"
#include "interpret/packet/decode.hpp"
#include "interpret/packet/evidence.hpp"
#include "interpret/packet/typed_event.hpp"

using namespace pi::interpret::packet;
using packet_test::Json;

namespace {

// (개발지식을 위한 설명) 32비트 정수를 little-endian(작은 바이트 먼저) 4바이트로 쓴다. 게임 프로토콜의 정수 형식이다.
ByteVec pack_u32(std::uint32_t value) {
    // (언어/문법 설명) static_cast<std::uint8_t> 는 하위 8비트만 남기는 명시적 변환이다. >> 8 은 오른쪽 8비트 시프트.
    return {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value >> 16),
            static_cast<std::uint8_t>(value >> 24)};
}

}  // namespace

// (앱으로서 설명) 실제 캡처한 0x30DE 메시지와 같은 바이트를 만들 수 있는지, 여러 값 조합이 typed 사건(BattleRejectionNoticeCandidate)으로 바뀌는지 본다.
TEST_CASE("Client battle rejection notice decodes the two masked values") {
    const ByteVec captured = from_hex("100028b95572416f73616e67353438f5");
    const std::pair<std::uint32_t, std::uint32_t> samples[] = {{4, 0}, {1, 3}, {2, 2}, {256, 65537}};
    // (언어/문법 설명) 구조적 바인딩(C++17): auto [first, second] 로 pair 의 두 값을 이름 붙여 꺼낸다.
    for (auto [first, second] : samples) {
        ByteVec plain = pack_u32(first);
        ByteVec more = pack_u32(second);
        plain.insert(plain.end(), more.begin(), more.end());
        ByteVec raw(captured.begin(), captured.begin() + 7);
        for (std::size_t i = 0; i < plain.size(); ++i) {
            // (개발지식을 위한 설명) XOR 은 같은 키로 두 번 하면 원래 값이 된다. 그래서 마스킹과 해제가 같은 연산이다.
            raw.push_back(plain[i] ^ SHORT_CLIENT_MASK[4 + i]);
        }
        raw.push_back(captured.back());
        if (first == 4 && second == 0) {
            CHECK(raw == captured);
        }
        auto out = decode(raw, Direction::C2S, 8000, std::nullopt, packet_test::lookup());
        REQUIRE(out.result);
        CHECK((*out.result)["opcode_raw"] == 0x30DE);
        CHECK((*out.result)["values_raw"] == Json::array({first, second}));
        // (앱으로서 설명) to_decoded 는 JSON 해석 결과를 상태·판단 계층이 쓰는 타입 있는 struct(variant 대안)로 바꾼다.
        auto typed = std::get<pi::msg::BattleRejectionNoticeCandidate>(
            to_decoded((*out.result)["kind"].get<std::string>(), *out.result));
        CHECK(typed.first == first);
        CHECK(typed.second == second);
    }
}

// (앱으로서 설명) 방향·포트·길이가 하나라도 다르면 거절 공지로 오인하지 않는다(잘못된 거절 판단은 모든 입력을 멈추게 하므로 엄격해야 한다).
TEST_CASE("Client rejection notice requires the captured direction port and message size") {
    const ByteVec raw = from_hex("100028b95572416f73616e67353438f5");
    const ByteVec server_message = from_hex("100000de300000040000000000000000");
    ByteVec shorter(raw.begin(), raw.end() - 1);
    ByteVec wrong_length = raw;
    wrong_length[0] = 0x0F;
    // (언어/문법 설명) 함수 안에 지역 struct 를 정의해 표(table) 형태의 테스트 사례를 만든다.
    struct Case {
        ByteVec data;
        Direction direction;
        int port;
    };
    const Case cases[] = {{shorter, Direction::C2S, 8000},
                          {raw, Direction::C2S, 4011},
                          {server_message, Direction::S2C, 8000},
                          {wrong_length, Direction::C2S, 8000}};
    for (const Case& c : cases) {
        auto out = decode(c.data, c.direction, c.port, std::nullopt, packet_test::lookup());
        REQUIRE(out.result);
        CHECK((*out.result)["kind"] != "battle_rejection_notice_candidate");
    }
}

// (앱으로서 설명) 전투 결과 스냅숏(0x0FA4)에서 내 캐릭터 기록 옆에 붙은 22바이트 압축 엔티티들을 순서대로 찾아내는지 본다.
TEST_CASE("Battle result snapshot compact entries next to the player record are recovered in offset order") {
    EntityMatch own;
    own.body_offset = 0;
    own.length = 22;
    own.entity_id = 0x13D0001;
    own.x = 10;
    own.y = 10;
    own.type_raw = 0x42;
    own.subtype_raw = 14;
    // (언어/문법 설명) 캡처 없는 람다 [] 를 지역 함수처럼 쓴다. 반환 타입은 return 문에서 추론된다.
    auto compact = [](std::uint32_t ident, std::uint16_t x, std::uint8_t subtype) {
        ByteVec record = pack_u32(ident);
        record.push_back(static_cast<std::uint8_t>(x));
        record.push_back(static_cast<std::uint8_t>(x >> 8));
        record.push_back(10);
        record.push_back(0);
        record.push_back(0x49);
        record.push_back(subtype);
        record.resize(22, 0);
        return record;
    };
    const std::uint32_t matching = 0xA13A;
    const std::uint32_t different = 0xB093;
    ByteVec body(22, 0);
    ByteVec a = compact(0x13D0000 | different, 10, 0x84);
    ByteVec b = compact(0x13D0000 | matching, 14, 0x8A);
    b[8] = 0x4B;
    body.insert(body.end(), a.begin(), a.end());
    body.insert(body.end(), b.begin(), b.end());

    auto details = PacketEvidence::adjacent_compact_entities(body, {own});

    REQUIRE(details.size() == 2);
    CHECK(details[0].subtype_raw == 0x84);
    CHECK(details[1].subtype_raw == 0x8A);
    CHECK(details[1].type_raw == 0x4B);
    CHECK(details[1].entity_id == (0x13D0000 | matching));
    CHECK(to_json(details[0])["body_offset"] == 22);
}

// (앱으로서 설명) Python 판에서 IndexError 로 캡처를 멈추게 했던 빈 말하기 본문이 C++ 에서는 해석 오류(DecodeError)로 처리됨을 확인한다.
TEST_CASE("Speech with an empty text never crashes and is reported as a format error") {
    // Python 판에서 알려졌던 text[0] IndexError 경로: 이름 길이 검사 덕분에 본문은 항상 2바이트 이상이다.
    ByteVec raw = {0x0F, 0x00, 0x0E, 0x00, 1, 2, 3, 4, 2, 0, 'A', 0, 0, 0, 0};
    try {
        decode(raw, Direction::S2C, 4011, std::nullopt, packet_test::lookup());
        FAIL("DecodeError 가 나야 한다");
    } catch (const DecodeError& error) {
        CHECK(std::string(error.what()) == "반복 말하기 이름 길이 불일치");
    }
    ByteVec text_mismatch = {0x10, 0x00, 0x0E, 0x00, 1, 2, 3, 4, 2, 0, 'A', 0, 0, 0, 'x', 0};
    try {
        decode(text_mismatch, Direction::S2C, 4011, std::nullopt, packet_test::lookup());
        FAIL("DecodeError 가 나야 한다");
    } catch (const DecodeError& error) {
        CHECK(std::string(error.what()) == "말하기 본문 형식 불일치");
    }
}
