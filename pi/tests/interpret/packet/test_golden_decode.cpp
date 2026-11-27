// Python decode 골든 사례(tests/data/packet/decode_cases.jsonl)와 C++ decode 를 필드 단위로 비교한다.
/*
 * [파일 개요] tests/interpret/packet/test_golden_decode.cpp
 * (앱으로서 설명) decode() 는 재조립된 메시지 하나(바이트열)를 opcode 별 구조(JSON)로 바꾸는 패킷 해석의 핵심 함수다.
 *   이 테스트는 3000개가 넘는 실제·변형 메시지에 대해 Python 판과 C++ 판의 해석 결과가 필드 하나까지 같은지 본다.
 * (개발지식을 위한 설명) 한 TEST_CASE 안에서 모든 사례를 돌리고 불일치 수를 센다. 하나가 틀려도 나머지를 계속 검사하고,
 *   처음 10건만 자세히 출력해 로그 폭주를 막는다. 언어를 바꾸는 이식(Python → C++)에서 많이 쓰는 차분 테스트다.
 * (언어/문법 설명) try 블록에서 DecodeError(예상한 형식 오류)와 std::exception(예상 못한 크래시)을 구분해서 잡는다.
 *   catch 는 위에서부터 맞는 첫 블록이 실행되므로 더 구체적인 타입을 먼저 쓴다.
 */
#include <catch2/catch_test_macros.hpp>

#include "helpers.hpp"
#include "interpret/packet/decode.hpp"

// (언어/문법 설명) using namespace 는 그 이름공간의 모든 이름을 가져온다. 테스트 파일에서만 편의로 쓰고 헤더에는 쓰지 않는 것이 관례다.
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
        // (언어/문법 설명) std::optional<T> 는 "값이 있거나 없음"을 나타낸다. 본캐 ID 를 아직 모르는 경우를 nullopt 로 표현한다.
        std::optional<std::uint32_t> player_id;
        if (!row.at("player_id").is_null()) {
            player_id = row.at("player_id").get<std::uint32_t>();
        }
        Json actual;
        try {
            DecodeOutput out = decode(raw, direction, port, player_id, packet_test::lookup());
            // (언어/문법 설명) out.opcode 가 optional 이라 조건식에서 bool(값 있음)로 쓰고, *out.opcode 로 값을 꺼낸다.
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
    // (언어/문법 설명) INFO 는 이 범위 안의 단언이 실패하면 함께 출력되는 메시지다(UNSCOPED_INFO 와 달리 범위를 벗어나면 사라진다).
    INFO("compared " << compared);
    CHECK(mismatches == 0);
}
