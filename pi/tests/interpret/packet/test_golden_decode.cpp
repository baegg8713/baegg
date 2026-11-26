// Python decode 골든 사례(tests/data/packet/decode_cases.jsonl)와 C++ decode 를 필드 단위로 비교한다.
#include <catch2/catch_test_macros.hpp>

#include "helpers.hpp"
#include "interpret/packet/decode.hpp"

using namespace pi::interpret::packet;
using packet_test::Json;

TEST_CASE("decode matches the Python golden results for every opcode and length branch") {
    auto cases = packet_test::read_jsonl("decode_cases.jsonl");
    REQUIRE(cases.size() > 3000);
    int mismatches = 0;
    int compared = 0;
    for (const Json& row : cases) {
        ByteVec raw = from_hex(row.at("raw").get<std::string>());
        Direction direction = row.at("direction") == "S2C" ? Direction::S2C : Direction::C2S;
        int port = row.at("port").get<int>();
        std::optional<std::uint32_t> player_id;
        if (!row.at("player_id").is_null()) {
            player_id = row.at("player_id").get<std::uint32_t>();
        }
        Json actual;
        try {
            DecodeOutput out = decode(raw, direction, port, player_id, packet_test::lookup());
            actual["opcode"] = out.opcode ? Json(*out.opcode) : Json();
            actual["result"] = out.result ? *out.result : Json();
        } catch (const DecodeError& error) {
            actual["error"] = error.what();
        } catch (const std::exception& error) {
            actual["crash"] = error.what();
        }
        Json expected;
        if (row.contains("error")) {
            // Python 은 ValueError(UnicodeDecodeError 포함)만 냈다. C++ 는 같은 문구의 DecodeError 다.
            REQUIRE(row["error"]["value_error"] == true);
            expected["error"] = row["error"]["message"];
        } else {
            expected["opcode"] = row.at("opcode");
            expected["result"] = row.at("result");
        }
        ++compared;
        std::string diff = packet_test::first_difference(expected, actual);
        if (!diff.empty()) {
            ++mismatches;
            if (mismatches <= 10) {
                UNSCOPED_INFO("note=" << row["note"] << " raw=" << row["raw"].get<std::string>().substr(0, 120)
                                      << "\n expected=" << expected.dump().substr(0, 400)
                                      << "\n actual=" << actual.dump().substr(0, 400) << "\n diff=" << diff);
            }
        }
    }
    INFO("compared " << compared);
    CHECK(mismatches == 0);
}
