/*
 * [파일 개요] game_lookup.hpp — 게임 숫자 id → 사람이 읽는 이름 표
 *
 * (앱으로서 설명) 패킷에는 맵·아이템이 숫자(index·id)로만 실린다. pi/gersang_lookup.json 에 미리 모아 둔
 *   {maps, items, portals} 표로 "맵 123 = 한양" 같은 이름을 붙여 로그·UI·진단에서 읽기 쉽게 한다.
 *   또한 decode.cpp 가 "이 index 가 실제 맵 표에 있는가"로 메시지 구조 추정이 맞는지 확인하는 근거로도 쓴다.
 *   PacketInterpreter 가 생성 때 한 번 load 하고, MonitorDecoder → decode 에 참조로 넘긴다.
 *
 * (개발지식을 위한 설명) nlohmann::json(msg::Json) 은 C++ 에서 JSON 을 동적 타입 값처럼 다루게 하는 라이브러리다.
 *   Python dict/list 와 비슷하게 j["key"], j.find, j.is_object() 를 쓸 수 있어 Python 코드를 옮기기 쉽다.
 *   실패를 예외 대신 "빈 표"로 처리하는 설계(graceful degradation): 이름표가 없어도 핵심 해석은 계속된다.
 */
// 맵·아이템·포털 이름표(gersang_lookup.json)입니다(Python game_lookup, related_portals).
// 해석 결과에 사람이 읽을 이름을 붙이고, 맵 index 가 표에 있는지로 메시지 구조를 확인하는 데 씁니다.
#pragma once

#include <cstdint>
#include <string>

#include "messages/common.hpp"

namespace pi::interpret::packet {

using Json = msg::Json;  // (언어/문법 설명) 다른 namespace 의 타입에 짧은 별칭을 준다. 이 namespace 안에서 Json 이라고만 써도 된다.

// GameLookup 은 읽어 둔 이름표 JSON 하나입니다.
// Python 은 모듈 전역 캐시(lru_cache)였지만, 테스트·도구가 경로를 정할 수 있게 객체로 두고 해석 함수에 넘깁니다.
// 파일이 없거나 깨졌으면 빈 표가 되어 이름 없이 해석을 이어 간다(Python 과 같다).
class GameLookup {
public:
    // GameLookup 은 빈 표를 만듭니다.
    // 이름표 없이도 해석은 되어야 하므로(이름 필드는 null) 기본 생성을 허용합니다.
    GameLookup() = default;  // (언어/문법 설명) = default: 컴파일러가 만드는 기본 생성자를 그대로 쓰겠다고 명시. 멤버 초기값(data_ = Json::object())이 적용된다.

    // GameLookup 은 이미 읽은 JSON 으로 표를 만듭니다.
    // 테스트가 작은 표를 직접 넣을 수 있게 합니다. 객체가 아니면 빈 표로 본다.
    explicit GameLookup(Json data);  // (언어/문법 설명) explicit: Json 이 GameLookup 으로 몰래 자동 변환되는 것을 막는다(인자 하나짜리 생성자의 안전 관례).

    // load 는 path 의 JSON 을 읽어 표를 만듭니다.
    // 읽기·파싱 실패를 예외로 올리지 않고 빈 표를 돌려준다(Python game_lookup 의 OSError·ValueError 처리와 같다).
    static GameLookup load(const std::string& path);  // (언어/문법 설명) static 멤버 함수: 객체 없이 GameLookup::load(...) 로 부르는 "이름 있는 생성 함수"(factory).

    // map 은 maps[str(index)] 를 돌려줍니다(없으면 null).
    // 맵 index 가 표에 있을 때만 맵 이동으로 인정하는 분기가 truthy 검사에 씁니다.
    const Json& map(std::uint64_t index) const;  // (언어/문법 설명) 끝의 const: 이 메서드는 객체를 바꾸지 않는다는 약속. const GameLookup& 로도 부를 수 있다. 반환이 참조라 큰 JSON 을 복사하지 않는다.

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
    bool empty() const { return data_.empty(); }  // (언어/문법 설명) 클래스 정의 안에 본문을 쓴 멤버 함수는 암묵적으로 inline 이다.

private:
    Json data_ = Json::object();  // (언어/문법 설명) 기본 멤버 초기화자(C++11): 생성자가 따로 정하지 않으면 빈 JSON 객체 {} 로 시작한다. 끝의 _ 는 멤버 변수 표시 관례.
};

// py_truthy 는 Python 의 bool(value) 를 JSON 값에 적용합니다.
// `if map_info:` 처럼 이름표 값의 참거짓으로 분기하는 곳을 같은 의미로 옮기려고 둡니다.
bool py_truthy(const Json& value);

}  // namespace pi::interpret::packet
