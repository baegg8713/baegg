/*
 * [파일 개요] game_lookup.cpp — 이름표 읽기·찾기 구현
 *
 * (앱으로서 설명) JSON 파일 구조: {"maps": {"<index>": {"name": ...}}, "items": {"<id>": "이름"}, "portals": [{"start": [맵, x, y], "destination": [맵, x, y]}, ...]}.
 *   키가 문자열이라 숫자 index 를 std::to_string 으로 바꿔 찾는다(Python 의 str(index) 와 같다).
 *
 * (개발지식을 위한 설명) "찾지 못함"을 참조로 돌려줘야 할 때 지역 변수의 참조를 돌려주면 댕글링(dangling) 참조가 된다.
 *   그래서 null_value() 가 프로그램 끝까지 사는 static null 을 하나 두고 그 참조를 돌려준다.
 */
#include "game_lookup.hpp"

#include <fstream>
#include <sstream>

namespace pi::interpret::packet {

namespace {

// null_value 는 찾지 못했을 때 참조로 돌려줄 null 입니다.
// map() 이 복사 없이 참조를 돌려주므로 수명이 긴 값이 필요합니다.
const Json& null_value() {
    static const Json value;  // (언어/문법 설명) 함수 안 static: 처음 호출 때 한 번 만들어지고 프로그램 끝까지 산다. 기본 생성된 Json 은 null.
    return value;
}

// section 은 data[name] 이 객체·배열이면 그것을, 아니면 null 을 돌려줍니다.
// Python index.get("maps", {}) 처럼 없는 구역을 빈 값으로 다루려고 둡니다.
const Json& section(const Json& data, const char* name) {
    auto it = data.find(name);  // (언어/문법 설명) auto 는 타입 추론. find 는 반복자(iterator)를 돌려주고, 없으면 end() 와 같다.
    if (it == data.end()) {
        return null_value();
    }
    return *it;  // (언어/문법 설명) *it: 반복자가 가리키는 값(역참조).
}

}  // namespace

/*
 * (개발지식을 위한 설명) Python 에서 if x: 는 None·False·0·빈 문자열·빈 컨테이너를 거짓으로 본다(truthiness).
 *   C++ 에는 이런 규칙이 없으므로 JSON 값의 타입별로 직접 옮겨 적었다.
 * (언어/문법 설명) switch 의 case 를 이어 쓰면(object, array) 두 경우가 같은 코드를 탄다(fall-through).
 */
bool py_truthy(const Json& value) {
    switch (value.type()) {
        case Json::value_t::null: return false;
        case Json::value_t::boolean: return value.get<bool>();
        case Json::value_t::number_integer: return value.get<std::int64_t>() != 0;
        case Json::value_t::number_unsigned: return value.get<std::uint64_t>() != 0;
        case Json::value_t::number_float: return value.get<double>() != 0;
        case Json::value_t::string: return !value.get_ref<const std::string&>().empty();  // (언어/문법 설명) get_ref 는 복사 없이 내부 문자열의 참조를 꺼낸다(get<std::string>() 은 복사).
        case Json::value_t::object:
        case Json::value_t::array: return !value.empty();
        default: return true;
    }
}

GameLookup::GameLookup(Json data) {
    if (data.is_object()) {
        data_ = std::move(data);
    }
}

GameLookup GameLookup::load(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return GameLookup();
    }
    std::stringstream text;
    text << file.rdbuf();
    Json data = Json::parse(text.str(), nullptr, false);  // (언어/문법 설명) parse(텍스트, 콜백, allow_exceptions=false): 실패해도 예외를 던지지 않고 is_discarded() 인 값을 돌려준다.
    if (data.is_discarded()) {
        return GameLookup();
    }
    return GameLookup(std::move(data));
}

const Json& GameLookup::map(std::uint64_t index) const {
    const Json& maps = section(data_, "maps");
    if (!maps.is_object()) {
        return null_value();
    }
    auto it = maps.find(std::to_string(index));
    return it == maps.end() ? null_value() : *it;  // (언어/문법 설명) 삼항 연산자의 두 결과가 모두 const Json& 라 참조로 돌려줄 수 있다.
}

Json GameLookup::map_name(std::uint64_t index) const {
    const Json& info = map(index);
    if (!info.is_object()) {
        return nullptr;
    }
    auto it = info.find("name");
    return it == info.end() ? Json(nullptr) : *it;
}

Json GameLookup::item_name(std::uint64_t id) const {
    const Json& items = section(data_, "items");
    if (!items.is_object()) {
        return nullptr;
    }
    auto it = items.find(std::to_string(id));
    return it == items.end() ? Json(nullptr) : *it;
}

// (앱으로서 설명) 맵 이동 직후 캐릭터 좌표가 어떤 포털의 출발점/도착점과 같으면 그 포털을 후보로 붙인다(진단용 정보).
Json GameLookup::related_portals(std::int64_t x, std::int64_t y) const {
    Json matches = Json::array();
    const Json& portals = section(data_, "portals");
    if (!portals.is_array()) {
        return matches;
    }
    for (const Json& portal : portals) {
        const Json& start = portal.at("start");  // (언어/문법 설명) at() 은 키가 없으면 예외를 던진다([] 는 없으면 새로 만들거나 미정의). 표가 깨졌으면 예외가 PacketInterpreter 까지 올라간다.
        const Json& destination = portal.at("destination");
        bool at_start = start.at(1) == x && start.at(2) == y;
        bool at_destination = destination.at(1) == x && destination.at(2) == y;
        if (!at_start && !at_destination) {
            continue;
        }
        Json entry = portal;
        entry["start_map_name"] = map_name(start.at(0).get<std::uint64_t>());
        entry["destination_map_name"] = map_name(destination.at(0).get<std::uint64_t>());
        matches.push_back(std::move(entry));
    }
    return matches;
}

}  // namespace pi::interpret::packet
