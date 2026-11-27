/*
 * [파일 개요] tests/interpret/packet/helpers.hpp
 * (앱으로서 설명) 패킷 해석 계층(interpret/packet) 테스트들이 함께 쓰는 준비 도구 모음이다.
 *   골든 데이터(jsonl) 읽기, 맵·아이템 이름표(gersang_lookup.json) 열기, 시간대 고정, JSON 행을 Packet 으로 바꾸기, JSON 차이 출력을 제공한다.
 * (개발지식을 위한 설명) 골든 데이터는 tests/golden/packet_decode.py 가 legacy Python 해석기를 실제로 돌려 만든 기대값이다.
 *   C++ 결과를 JSON 으로 만들어 그 기대값과 통째로 비교하는 "스냅숏/골든 테스트" 기법의 도구가 여기 있다.
 * (언어/문법 설명) 헤더에 함수 정의를 두므로 모두 inline 이다(여러 .cpp 가 include 해도 링크 때 중복 정의 오류가 나지 않게).
 */
#pragma once  // (언어/문법 설명) 같은 번역 단위에서 이 헤더를 두 번 include 해도 한 번만 처리하게 하는 지시어다.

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

// (언어/문법 설명) 테스트 도구를 packet_test 이름공간에 넣어 운영 코드의 이름과 섞이지 않게 한다.
namespace packet_test {

using pi::msg::Json;

// (개발지식을 위한 설명) JSONL(JSON Lines)은 한 줄에 JSON 하나인 형식이다. 줄 단위로 읽고 빈 줄은 건너뛴다.
inline std::vector<Json> read_jsonl(const std::string& name) {
    // (개발지식을 위한 설명) PI_TEST_DATA 는 CMake 의 target_compile_definitions 가 넣는 tests/data 절대 경로 매크로다.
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

// (개발지식을 위한 설명) 이름표 파일은 크므로(약 420KB) 한 번만 읽어 모든 테스트가 공유한다.
inline const pi::interpret::packet::GameLookup& lookup() {
    // (언어/문법 설명) 함수 안 static 지역 변수는 처음 호출될 때 한 번만 초기화되고(C++11 부터 스레드 안전) 프로그램 끝까지 산다.
    static const auto table = pi::interpret::packet::GameLookup::load(std::string(PI_SOURCE_DIR) + "/gersang_lookup.json");
    return table;
}

inline std::string lookup_path() { return std::string(PI_SOURCE_DIR) + "/gersang_lookup.json"; }

// (앱으로서 설명) 레코드의 시각 문자열이 실행한 PC 의 시간대에 따라 달라지지 않게 KST(+9)로 고정한다. 골든 생성 때도 TZ=KST-9 였다.
// (개발지식을 위한 설명) setenv 는 프로세스 전역 상태를 바꾼다. 테스트 사이 간섭을 피하려고 모든 호출이 같은 값으로만 바꾼다.
inline void fix_timezone() {
    setenv("TZ", "KST-9", 1);
    tzset();
}

// (앱으로서 설명) 골든 jsonl 의 한 행을 캡처 adapter 가 만드는 것과 같은 Packet 값으로 바꾼다(실제 캡처 없이 디코더를 돌리려고).
inline pi::interpret::packet::Packet packet_from_json(const Json& row, const std::string& capture) {
    pi::interpret::packet::Packet packet;
    packet.capture = capture;
    // (언어/문법 설명) Json::at 는 키가 없으면 예외를 던지고(operator[] 와 달리 키를 만들지 않음), get<T>() 는 그 값을 T 로 변환한다.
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
    // (개발지식을 위한 설명) Json::diff 는 RFC 6902 JSON Patch(어디를 어떻게 바꾸면 같아지는지)를 만든다. 실패 원인을 짧게 보여 주는 용도다.
    Json patch = Json::diff(expected, actual);
    return patch.dump().substr(0, 600);
}

}  // namespace packet_test
