// legacy/tests/test_pi_app.py 에서 패킷 해석(decode·PacketEvidence)을 쓰던 시나리오를 옮겼다.
#include <catch2/catch_test_macros.hpp>

#include "helpers.hpp"
#include "interpret/packet/decode.hpp"
#include "interpret/packet/evidence.hpp"
#include "interpret/packet/typed_event.hpp"

using namespace pi::interpret::packet;
using packet_test::Json;

namespace {

ByteVec pack_u32(std::uint32_t value) {
    return {static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value >> 16),
            static_cast<std::uint8_t>(value >> 24)};
}

}  // namespace

TEST_CASE("Client battle rejection notice decodes the two masked values") {
    const ByteVec captured = from_hex("100028b95572416f73616e67353438f5");
    const std::pair<std::uint32_t, std::uint32_t> samples[] = {{4, 0}, {1, 3}, {2, 2}, {256, 65537}};
    for (auto [first, second] : samples) {
        ByteVec plain = pack_u32(first);
        ByteVec more = pack_u32(second);
        plain.insert(plain.end(), more.begin(), more.end());
        ByteVec raw(captured.begin(), captured.begin() + 7);
        for (std::size_t i = 0; i < plain.size(); ++i) {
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
        auto typed = std::get<pi::msg::BattleRejectionNoticeCandidate>(
            to_decoded((*out.result)["kind"].get<std::string>(), *out.result));
        CHECK(typed.first == first);
        CHECK(typed.second == second);
    }
}

TEST_CASE("Client rejection notice requires the captured direction port and message size") {
    const ByteVec raw = from_hex("100028b95572416f73616e67353438f5");
    const ByteVec server_message = from_hex("100000de300000040000000000000000");
    ByteVec shorter(raw.begin(), raw.end() - 1);
    ByteVec wrong_length = raw;
    wrong_length[0] = 0x0F;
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

TEST_CASE("Battle result snapshot compact entries next to the player record are recovered in offset order") {
    EntityMatch own;
    own.body_offset = 0;
    own.length = 22;
    own.entity_id = 0x13D0001;
    own.x = 10;
    own.y = 10;
    own.type_raw = 0x42;
    own.subtype_raw = 14;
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
    body.insert(body.end(), a.begin(), a.end());
    body.insert(body.end(), b.begin(), b.end());

    auto details = PacketEvidence::adjacent_compact_entities(body, {own});

    REQUIRE(details.size() == 2);
    CHECK(details[0].subtype_raw == 0x84);
    CHECK(details[1].subtype_raw == 0x8A);
    CHECK(details[1].entity_id == (0x13D0000 | matching));
    CHECK(to_json(details[0])["body_offset"] == 22);
}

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
