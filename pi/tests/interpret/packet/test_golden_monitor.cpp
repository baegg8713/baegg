// Python MonitorDecoder 골든 시나리오(monitor_cases.jsonl)와 pcapng 골든을 C++ 디코더 결과와 비교한다.
#include <catch2/catch_test_macros.hpp>

#include "helpers.hpp"
#include "interpret/packet/pcapng.hpp"

using namespace pi::interpret::packet;
using packet_test::Json;

namespace {

std::vector<Json> run(const std::vector<Packet>& packets, const std::string& server, const std::string& source, bool live) {
    std::vector<Json> records;
    MonitorDecoder decoder(server, source, [&](Record record) { records.push_back(record_to_json(record)); },
                           packet_test::lookup(), live);
    for (const Packet& packet : packets) {
        decoder.feed(packet);
    }
    decoder.finish();
    return records;
}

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

TEST_CASE("read_pcapng parses the golden capture like the Python reader") {
    auto expected = packet_test::read_jsonl("pcapng_packets.jsonl");
    auto packets = read_pcapng_file(std::string(PI_TEST_DATA) + "/packet/capture.pcapng");
    REQUIRE(packets.size() == expected.size());
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const Packet& p = packets[i];
        Json actual{{"capture", p.capture}, {"frame", p.frame}, {"time_s", p.time_s}, {"src", p.src},
                    {"dst", p.dst},         {"sport", p.sport}, {"dport", p.dport},   {"proto", p.proto},
                    {"seq", p.seq},         {"ack", p.ack},     {"flags", p.flags},   {"payload", to_hex(p.data())}};
        INFO("packet " << i << " diff " << packet_test::first_difference(expected[i], actual));
        CHECK(actual == expected[i]);
    }
}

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

TEST_CASE("read_pcapng rejects a truncated block") {
    ByteVec bytes = {0x0A, 0x0D, 0x0D, 0x0A, 0x1C, 0, 0, 0, 0x4D, 0x3C, 0x2B, 0x1A, 1, 0};
    try {
        read_pcapng(bytes, "x");
        FAIL("예외가 나야 한다");
    } catch (const DecodeError& error) {
        CHECK(std::string(error.what()) == "Corrupt PCAPNG block offset=0 length=28");
    }
}

TEST_CASE("local_time formats milliseconds and the fixed offset like Python") {
    packet_test::fix_timezone();
    CHECK(local_time(1764000000.123456) == "2025-11-25T01:00:00.123+09:00");
    CHECK(local_time(0.9999996) == "1970-01-01T09:00:01.000+09:00");
    CHECK(local_time(1.0000005) == "1970-01-01T09:00:01.000+09:00");
}
