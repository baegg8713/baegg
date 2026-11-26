#pragma once

#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "interpret/packet/bytes.hpp"
#include "interpret/packet/game_lookup.hpp"
#include "interpret/packet/monitor_decoder.hpp"
#include "messages/common.hpp"

namespace packet_test {

using pi::msg::Json;

inline std::vector<Json> read_jsonl(const std::string& name) {
    std::ifstream file(std::string(PI_TEST_DATA) + "/packet/" + name);
    std::vector<Json> rows;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty()) {
            rows.push_back(Json::parse(line));
        }
    }
    return rows;
}

inline const pi::interpret::packet::GameLookup& lookup() {
    static const auto table = pi::interpret::packet::GameLookup::load(std::string(PI_SOURCE_DIR) + "/gersang_lookup.json");
    return table;
}

inline std::string lookup_path() { return std::string(PI_SOURCE_DIR) + "/gersang_lookup.json"; }

inline void fix_timezone() {
    setenv("TZ", "KST-9", 1);
    tzset();
}

inline pi::interpret::packet::Packet packet_from_json(const Json& row, const std::string& capture) {
    pi::interpret::packet::Packet packet;
    packet.capture = capture;
    packet.frame = row.at("frame").get<std::int64_t>();
    packet.time_s = row.at("time_s").get<double>();
    packet.src = row.at("src").get<std::string>();
    packet.dst = row.at("dst").get<std::string>();
    packet.sport = row.at("sport").get<std::uint16_t>();
    packet.dport = row.at("dport").get<std::uint16_t>();
    packet.proto = row.at("proto").get<std::string>();
    packet.seq = row.at("seq").get<std::uint32_t>();
    packet.ack = row.at("ack").get<std::uint32_t>();
    packet.flags = row.at("flags").get<std::uint8_t>();
    packet.payload = pi::msg::make_bytes(pi::interpret::packet::from_hex(row.at("payload").get<std::string>()));
    return packet;
}

// first_difference 는 두 JSON 의 첫 차이를 사람이 읽을 문자열로 돌려준다(같으면 빈 문자열).
inline std::string first_difference(const Json& expected, const Json& actual) {
    if (expected == actual) {
        return {};
    }
    Json patch = Json::diff(expected, actual);
    return patch.dump().substr(0, 600);
}

}  // namespace packet_test
