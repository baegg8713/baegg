// 맵·아이템·포털 이름표(gersang_lookup.json)입니다(Python game_lookup, related_portals).
// 해석 결과에 사람이 읽을 이름을 붙이고, 맵 index 가 표에 있는지로 메시지 구조를 확인하는 데 씁니다.
#pragma once

#include <cstdint>
#include <string>

#include "messages/common.hpp"

namespace pi::interpret::packet {

using Json = msg::Json;

// GameLookup 은 읽어 둔 이름표 JSON 하나입니다.
// Python 은 모듈 전역 캐시(lru_cache)였지만, 테스트·도구가 경로를 정할 수 있게 객체로 두고 해석 함수에 넘깁니다.
// 파일이 없거나 깨졌으면 빈 표가 되어 이름 없이 해석을 이어 간다(Python 과 같다).
class GameLookup {
public:
    // GameLookup 은 빈 표를 만듭니다.
    // 이름표 없이도 해석은 되어야 하므로(이름 필드는 null) 기본 생성을 허용합니다.
    GameLookup() = default;

    // GameLookup 은 이미 읽은 JSON 으로 표를 만듭니다.
    // 테스트가 작은 표를 직접 넣을 수 있게 합니다. 객체가 아니면 빈 표로 본다.
    explicit GameLookup(Json data);

    // load 는 path 의 JSON 을 읽어 표를 만듭니다.
    // 읽기·파싱 실패를 예외로 올리지 않고 빈 표를 돌려준다(Python game_lookup 의 OSError·ValueError 처리와 같다).
    static GameLookup load(const std::string& path);

    // map 은 maps[str(index)] 를 돌려줍니다(없으면 null).
    // 맵 index 가 표에 있을 때만 맵 이동으로 인정하는 분기가 truthy 검사에 씁니다.
    const Json& map(std::uint64_t index) const;

    // map_name 은 maps.get(str(index), {}).get("name") 입니다(없으면 null).
    // 목적지 목록처럼 이름이 없어도 항목을 남기는 곳에 씁니다.
    Json map_name(std::uint64_t index) const;

    // item_name 은 items.get(str(id)) 입니다(없으면 null).
    // 아이템 이름은 표시용이고 없으면 null 로 기록합니다.
    Json item_name(std::uint64_t id) const;

    // related_portals 는 (x, y) 가 출발점이나 도착점인 포털 목록에 맵 이름을 붙여 돌려줍니다.
    // 맵 전환 직후 캐릭터 좌표로 어느 포털을 탔는지 짐작하게 합니다(좌표는 게임 맵 좌표).
    Json related_portals(std::int64_t x, std::int64_t y) const;

    // empty 는 표가 비었는지 알려 줍니다(진단용).
    // 이름표를 못 읽은 채 해석하는 상황을 로그로 알리려고 둡니다.
    bool empty() const { return data_.empty(); }

private:
    Json data_ = Json::object();
};

// py_truthy 는 Python 의 bool(value) 를 JSON 값에 적용합니다.
// `if map_info:` 처럼 이름표 값의 참거짓으로 분기하는 곳을 같은 의미로 옮기려고 둡니다.
bool py_truthy(const Json& value);

}  // namespace pi::interpret::packet
