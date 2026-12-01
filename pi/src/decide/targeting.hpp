/*
 * [파일 개요: decide/targeting.hpp]
 * (앱으로서 설명) 필드 자동 사냥(Hunter)이 "이 몬스터를 우클릭해도 되나"를 판정하는 규칙 모음입니다.
 *   UI 의 객체 목록(entity_rows)도 같은 규칙으로 "왜 제외됐는지" 열을 보여 주므로, 화면에 보이는 사유와
 *   실제 사냥 판단이 어긋나지 않습니다. 입력은 상태 계층이 낸 불변 스냅숏(msg::StateSnapshot)뿐입니다.
 * (개발지식을 위한 설명) "판정 규칙은 한 곳에" 원칙(Single Source of Truth). 규칙이 두 군데 복제되면
 *   하나만 고쳐져 버그가 생깁니다. 또 순수 함수(입력 → 출력, 부작용 없음)라 버스 없이 바로 테스트할 수 있습니다.
 * (언어/문법 설명) std::optional<std::string> 을 "사유가 있으면 문자열, 없으면 비어 있음(후보 통과)"의 의미로 씁니다.
 */
// 필드 자동 우클릭 대상이 될 수 있는지 판정하는 공용 규칙입니다.
// 원본: legacy/pi_app/targeting.py(exclusion_reason), legacy/pi_app/world.py(is_monster, is_typed_monster, battle_exclusion_reason),
//       legacy/pi_app/hunting.py(monster_type). Hunter 와 객체 목록(entity_rows)이 같은 규칙을 쓰게 한 곳에 둔다.
// 시각 now 는 epoch 초(패킷 캡처 시각과 같은 시계)다.
#pragma once

#include <optional>  // (언어/문법 설명) std::optional<T>: 값이 있을 수도 없을 수도 있는 타입(C++17). 포인터·특수값(-1, "") 대신 쓴다.
#include <string>

#include "messages/state.hpp"

namespace pi::decide {

// kMovementWindowSeconds 는 "최근 실제로 움직인 객체"로 인정하는 시간 창(초)입니다.
// 정지한 몬스터는 이미 다른 유저와 전투 중이거나 사라졌을 가능성이 커서 이 시간 안에 움직인 객체만 누른다.
inline constexpr double kMovementWindowSeconds = 0.5;  // (언어/문법 설명) inline constexpr 변수(C++17): 컴파일 시간 상수이며 헤더에 정의해도 여러 .cpp 에서 중복 정의 오류가 나지 않는다.

/*
 * (앱으로서 설명) 거상의 몬스터 종류를 (type_code, subtype) 쌍으로 표현합니다. 사냥은 처음 누른 몬스터와
 *   같은 종류만 계속 노리므로(유형 기준), 두 몬스터가 같은 종류인지 비교하는 데 씁니다.
 * (개발지식을 위한 설명) 값 객체(Value Object): 필드 값이 같으면 같은 것으로 취급합니다.
 * (언어/문법 설명) struct 의 기본 멤버 초기화(= 0), 그리고 C++20 의 defaulted 비교 연산자(operator== = default)로
 *   모든 멤버를 차례로 비교하는 == 를 컴파일러가 만들어 줍니다.
 */
// MonsterType 은 몬스터 유형 서명 (type_code, subtype)입니다.
// 자동 우클릭이 처음 누른 몬스터와 같은 유형만 노리므로 유형 비교에 쓰는 한 가지 형태를 정해 둔다.
struct MonsterType {
    int type_code = 0;
    std::optional<int> subtype;
    std::string name;   // 0x03FD 로 받은 몬스터 이름(없으면 빈 값). 같은 종류 판정(matches)에만 쓴다
    // operator== 는 (유형 코드, 하위 유형)만 비교합니다(이름은 보지 않는다).
    // 유형 기준이 "바뀌었는지" 로그·취소 판단은 예전과 같은 엄격한 비교를 쓰려는 것이다.
    bool operator==(const MonsterType& other) const { return type_code == other.type_code && subtype == other.subtype; }
    // matches 는 같은 종류의 몬스터인지 봅니다: 이름이 같으면 같은 종류, 유형 코드가 다르면 다른 종류,
    // 하위 유형을 한쪽이라도 모르면 같은 종류로 본다. 하위 유형을 늦게 받은 같은 몬스터가 (68, None)·(68, 5) 로
    // 갈려 자동 우클릭이 멈추던 것을 막는다.
    bool matches(const MonsterType& other) const;
    // text 는 Python 튜플 표기("(68, 5)", 하위 유형이 없으면 "(68, None)")입니다.
    // 로그·사유 문구를 Python 판과 같게 하려고 둡니다.
    std::string text() const;
};

// is_monster 는 유형 코드가 유저 코드(0x42·0x43)가 아닌 객체를 몬스터로 봅니다(유형 미수신도 몬스터).
// 유저를 클릭 대상에서 빼는 가장 바깥 규칙이다.
bool is_monster(const msg::EntitySnapshot& entity);  // (언어/문법 설명) 함수 선언만 있고 정의는 targeting.cpp 에 있다(헤더/소스 분리). const 참조(const T&)로 받아 복사를 피한다.

// is_typed_monster 는 유형 코드가 알려진 몬스터 코드(0x44·0x48·0x49·0x4A·0x4D)인지 봅니다.
// 유형이 확인된 몬스터만 믿어야 하는 표시(객체 목록 분류)에 쓴다.
bool is_typed_monster(const msg::EntitySnapshot& entity);

// monster_type 은 몬스터의 유형 서명을 돌려주고, 유저이거나 유형을 모르면 비어 있습니다.
// 유형 기준 비교가 사냥과 객체 목록에서 같은 모양을 쓰게 한 곳에서 만든다.
std::optional<MonsterType> monster_type(const msg::EntitySnapshot& entity);

// battle_exclusion_reason 은 다른 전투에 묶인 것으로 보이는 몬스터의 제외 사유입니다(없으면 비어 있음).
// 교전 신호·직접 대기(2초)·연속 신호(11초) 중 하나라도 있으면 그 몬스터를 누르면 전투로 이어지지 않는 것으로 보여 뺀다.
std::optional<std::string> battle_exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                                   double now);

/*
 * (앱으로서 설명) 자동 우클릭 후보 판정의 최종 관문입니다. 반환값이 비어 있으면 "누를 수 있는 몬스터"입니다.
 *   검사 순서: 내 캐릭터 → 유저 → 좌표 없음 → 다른 전투에 묶임(battle_exclusion_reason) → 최근 0.5초 안에 움직이지 않음.
 *   마지막 조건은 "움직이는 몬스터는 아직 아무도 잡지 않은 몬스터"라는 경험 규칙입니다.
 * (개발지식을 위한 설명) 가드 절(guard clause)을 차례로 두고 처음 걸린 사유 하나만 돌려주는 구조라
 *   사유의 우선순위가 코드 순서 그대로 드러납니다. now 는 패킷 캡처 시각과 같은 epoch 초 시계입니다.
 */
// exclusion_reason 은 객체를 자동 우클릭 후보에서 빼야 하는 이유입니다(후보면 비어 있음).
// 검사 순서: 내 캐릭터 → 유저 → 좌표 없음 → 전투/대기 신호 → 최근 0.5초 내 이동. 먼저 걸린 사유 하나만 돌려준다.
std::optional<std::string> exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                            double now);

}  // namespace pi::decide
