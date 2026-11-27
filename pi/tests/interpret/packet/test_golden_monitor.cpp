// Python MonitorDecoder 골든 시나리오(monitor_cases.jsonl)와 pcapng 골든을 C++ 디코더 결과와 비교한다.
/*
 * [파일 개요] tests/interpret/packet/test_golden_monitor.cpp
 * (앱으로서 설명) MonitorDecoder 는 TCP 세그먼트를 연결별로 재조립하고 길이 헤더로 메시지를 잘라 Record 로 내는 부품이다.
 *   순서가 뒤바뀐 세그먼트, 중복 재전송, 32비트 seq 감김 같은 실제 네트워크 상황에서도 Python 판과 같은 레코드를 내는지 본다.
 *   pcapng 파일 읽기(read_pcapng)와 오프라인 해석(decode_pcap 도구와 같은 경로)도 여기서 검사한다.
 * (개발지식을 위한 설명) 시나리오별 입력 패킷·기대 레코드가 monitor_cases.jsonl 한 줄씩 들어 있다(데이터 주도 테스트).
 *   MonitorDecoder 는 버스를 모르는 순수 클래스라 버스 없이 콜백만 주고 직접 돌린다.
 */
#include <catch2/catch_test_macros.hpp>

#include "helpers.hpp"
#include "interpret/packet/pcapng.hpp"

using namespace pi::interpret::packet;
using packet_test::Json;

namespace {

// (개발지식을 위한 설명) run 은 디코더에 패킷을 모두 먹이고 finish 로 남은 버퍼를 흘려보낸 뒤, 나온 레코드를 JSON 목록으로 모은다.
std::vector<Json> run(const std::vector<Packet>& packets, const std::string& server, const std::string& source, bool live) {
    std::vector<Json> records;
    // (언어/문법 설명) 세 번째 인자는 레코드가 나올 때마다 불리는 콜백 람다다. [&] 로 바깥의 records 벡터를 참조로 잡아 채운다.
    MonitorDecoder decoder(server, source, [&](Record record) { records.push_back(record_to_json(record)); },
                           packet_test::lookup(), live);
    for (const Packet& packet : packets) {
        decoder.feed(packet);
    }
    decoder.finish();
    return records;
}

// (개발지식을 위한 설명) 개수부터 비교한 뒤 같은 위치끼리 비교하고, 처음 5건의 차이만 출력한다.
void compare_records(const std::string& name, const Json& expected, const std::vector<Json>& actual) {
    INFO("scenario " << name);
    CHECK(actual.size() == expected.size());
    int mismatches = 0;
    for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i) {
        std::string diff = packet_test::first_difference(expected[i], actual[i]);
        if (!diff.empty() && ++mismatches <= 5) {
            UNSCOPED_INFO("record " << i << " expected=" << expected[i].dump().substr(0, 500)
                                    << "\n actual=" << actual[i].dump().substr(0, 500) << "\n diff=" << diff);
        }
    }
    CHECK(mismatches == 0);
}

}  // namespace

// (앱으로서 설명) 재정렬·중복·seq 감김을 포함한 15개 이상의 시나리오에서 레코드가 Python 과 같은지 확인한다.
TEST_CASE("MonitorDecoder emits the same records as Python for reordered, duplicated and wrapped TCP streams") {
    packet_test::fix_timezone();
    auto scenarios = packet_test::read_jsonl("monitor_cases.jsonl");
    REQUIRE(scenarios.size() >= 15);
    std::size_t total = 0;
    for (const Json& scenario : scenarios) {
        std::vector<Packet> packets;
        for (const Json& row : scenario.at("packets")) {
            packets.push_back(packet_test::packet_from_json(row, "golden"));
        }
        auto records = run(packets, scenario.at("server"), "golden", scenario.at("live").get<bool>());
        compare_records(scenario.at("name"), scenario.at("records"), records);
        total += records.size();
    }
    CHECK(total > 500);
}

// (앱으로서 설명) pcapng 파일 형식을 직접 파싱한 결과(주소·포트·seq·플래그·payload)가 Python 리더와 같은지 확인한다.
TEST_CASE("read_pcapng parses the golden capture like the Python reader") {
    auto expected = packet_test::read_jsonl("pcapng_packets.jsonl");
    auto packets = read_pcapng_file(std::string(PI_TEST_DATA) + "/packet/capture.pcapng");
    REQUIRE(packets.size() == expected.size());
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const Packet& p = packets[i];
        // (언어/문법 설명) nlohmann::json 은 {{"키", 값}, ...} 중괄호 초기화 목록으로 JSON 객체를 만들 수 있다.
        Json actual{{"capture", p.capture}, {"frame", p.frame}, {"time_s", p.time_s}, {"src", p.src},
                    {"dst", p.dst},         {"sport", p.sport}, {"dport", p.dport},   {"proto", p.proto},
                    {"seq", p.seq},         {"ack", p.ack},     {"flags", p.flags},   {"payload", to_hex(p.data())}};
        INFO("packet " << i << " diff " << packet_test::first_difference(expected[i], actual));
        CHECK(actual == expected[i]);
    }
}

// (앱으로서 설명) live=false(오프라인 모드)는 SYN 을 못 본 연결도 해석한다. decode_pcap 도구가 쓰는 모드다.
TEST_CASE("MonitorDecoder offline mode decodes the golden pcapng like Python") {
    packet_test::fix_timezone();
    auto packets = read_pcapng_file(std::string(PI_TEST_DATA) + "/packet/capture.pcapng");
    auto records = run(packets, "", "capture", false);
    Json expected = Json::array();
    for (auto& row : packet_test::read_jsonl("pcapng_records.jsonl")) {
        expected.push_back(row);
    }
    compare_records("pcapng", expected, records);
}

// (앱으로서 설명) 잘린 pcapng 블록은 조용히 넘기지 않고 위치·길이를 담은 오류로 알린다.
TEST_CASE("read_pcapng rejects a truncated block") {
    ByteVec bytes = {0x0A, 0x0D, 0x0D, 0x0A, 0x1C, 0, 0, 0, 0x4D, 0x3C, 0x2B, 0x1A, 1, 0};
    try {
        read_pcapng(bytes, "x");
        // (언어/문법 설명) FAIL 은 무조건 테스트를 실패시키고 멈춘다. 예외가 나지 않았을 때 여기에 도달한다.
        FAIL("예외가 나야 한다");
    } catch (const DecodeError& error) {
        CHECK(std::string(error.what()) == "Corrupt PCAPNG block offset=0 length=28");
    }
}

// (앱으로서 설명) 레코드 time 필드 문자열 형식(밀리초 반올림, +09:00)을 Python 과 같게 맞췄는지 확인한다.
TEST_CASE("local_time formats milliseconds and the fixed offset like Python") {
    packet_test::fix_timezone();
    CHECK(local_time(1764000000.123456) == "2025-11-25T01:00:00.123+09:00");
    CHECK(local_time(0.9999996) == "1970-01-01T09:00:01.000+09:00");
    CHECK(local_time(1.0000005) == "1970-01-01T09:00:01.000+09:00");
}
