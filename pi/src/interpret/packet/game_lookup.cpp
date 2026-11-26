#include "game_lookup.hpp"

#include <fstream>
#include <sstream>

namespace pi::interpret::packet {

namespace {

// null_value 는 찾지 못했을 때 참조로 돌려줄 null 입니다.
// map() 이 복사 없이 참조를 돌려주므로 수명이 긴 값이 필요합니다.
const Json& null_value() {
    static const Json value;
    return value;
}

// section 은 data[name] 이 객체·배열이면 그것을, 아니면 null 을 돌려줍니다.
// Python index.get("maps", {}) 처럼 없는 구역을 빈 값으로 다루려고 둡니다.
const Json& section(const Json& data, const char* name) {
    auto it = data.find(name);
    if (it == data.end()) {
        return null_value();
    }
    return *it;
}

}  // namespace

bool py_truthy(const Json& value) {
    switch (value.type()) {
        case Json::value_t::null: return false;
        case Json::value_t::boolean: return value.get<bool>();
        case Json::value_t::number_integer: return value.get<std::int64_t>() != 0;
        case Json::value_t::number_unsigned: return value.get<std::uint64_t>() != 0;
        case Json::value_t::number_float: return value.get<double>() != 0;
        case Json::value_t::string: return !value.get_ref<const std::string&>().empty();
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
    Json data = Json::parse(text.str(), nullptr, false);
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
    return it == maps.end() ? null_value() : *it;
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

Json GameLookup::related_portals(std::int64_t x, std::int64_t y) const {
    Json matches = Json::array();
    const Json& portals = section(data_, "portals");
    if (!portals.is_array()) {
        return matches;
    }
    for (const Json& portal : portals) {
        const Json& start = portal.at("start");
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
