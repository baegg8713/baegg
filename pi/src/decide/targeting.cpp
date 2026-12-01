/*
 * [파일 개요: decide/targeting.cpp]
 * (앱으로서 설명) targeting.hpp 에 선언한 몬스터 판정 규칙의 구현입니다. 유저/몬스터 유형 코드 표는
 *   common/game_types.hpp 에 한 벌만 있고(여러 계층이 같이 씀) 여기서는 그것을 불러 씁니다.
 * (개발지식을 위한 설명) 시간 비교는 "0 <= now - t <= 창" 형태로 씁니다. 음수(신호 시각이 미래 = 시계 차이·순서 뒤바뀜)도
 *   유효하지 않은 것으로 보아 안전한 쪽으로 판정합니다.
 */
// 자동 우클릭 대상 판정 구현입니다(targeting.hpp 설명 참고).
#include "decide/targeting.hpp"  // (언어/문법 설명) 자기 헤더를 맨 먼저 include 하면 헤더가 혼자서도 컴파일되는지(필요한 include 누락 여부) 확인된다.

#include "common/game_types.hpp"

namespace pi::decide {

std::string MonsterType::text() const {
    return "(" + std::to_string(type_code) + ", " + (subtype ? std::to_string(*subtype) : std::string("None")) + ")";  // (언어/문법 설명) 삼항 연산자 cond ? a : b. std::to_string 은 정수를 문자열로, *subtype 은 optional 안의 값을 꺼낸다.
}

bool MonsterType::matches(const MonsterType& other) const {
    if (!name.empty() && name == other.name) return true;
    if (type_code != other.type_code) return false;
    return !subtype || !other.subtype || *subtype == *other.subtype;
}

bool is_monster(const msg::EntitySnapshot& entity) { return !common::is_user_type(entity.type_code); }  // (언어/문법 설명) 한 줄짜리 함수 정의. ! 는 논리 부정. type_code 가 optional 이라 판정은 game_types 의 함수가 맡는다.

bool is_typed_monster(const msg::EntitySnapshot& entity) { return common::is_monster_type(entity.type_code); }

std::optional<MonsterType> monster_type(const msg::EntitySnapshot& entity) {
    if (entity.type_code && is_monster(entity)) return MonsterType{*entity.type_code, entity.subtype, entity.name};  // (언어/문법 설명) optional 은 bool 문맥에서 "값이 있음"이면 true. 중괄호 초기화 MonsterType{...} 로 집합체(aggregate)를 만든다.
    return std::nullopt;  // (언어/문법 설명) std::nullopt: 비어 있는 optional 을 뜻하는 상수.
}

std::optional<std::string> battle_exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                                   double now) {
    if (entity.engagement) {
        const auto& actor = entity.engagement->actor;
        const char* owner = actor && actor != world.player ? "다른 유저" : actor ? "자기 캐릭터" : "상대 미확인";  // (언어/문법 설명) 중첩 삼항 연산자: actor 가 있고 본캐가 아니면 "다른 유저", 본캐면 "자기 캐릭터", 없으면 "상대 미확인". const char* 는 C 문자열 리터럴 포인터.
        return std::string(owner) + " 전투/대기 신호 · 클릭 제외";  // (앱으로서 설명) 교전 신호(유저 ID 뒤 20ms 안의 몬스터 ID)가 걸린 몬스터는 이미 누군가와 싸우는 중이라 누르지 않는다.
    }
    if (entity.wait_signal_at && 0 <= now - *entity.wait_signal_at && now - *entity.wait_signal_at <= 2)  // (앱으로서 설명) 0x0622 직접 전투 대기 신호는 2초 동안 유효(state/constants.hpp 수치와 같은 의미).
        return std::string("직접 전투 대기 신호 · 클릭 제외");
    if (entity.paired_signal_at && 0 <= now - *entity.paired_signal_at && now - *entity.paired_signal_at <= 11)  // (앱으로서 설명) 유저-몬스터 짝 신호는 11초 동안 교전으로 본다.
        return std::string("유저-몬스터 연속 신호 · 클릭 제외");
    return std::nullopt;
}

std::optional<std::string> exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                            double now) {
    if (world.player && entity.id == *world.player) return std::string("내 캐릭터");
    if (!is_monster(entity)) return std::string("유저");
    if (!entity.x || !entity.y) return std::string("좌표 없음");
    if (auto busy = battle_exclusion_reason(world, entity, now)) return busy;  // (언어/문법 설명) if 문 안 초기화: busy 를 선언하고 값이 있으면(optional true) 그대로 반환. busy 의 범위는 이 if 문 안뿐.
    // 최초 출현·같은 좌표 재수신은 moved_at 을 바꾸지 않으므로 실제 좌표 변화만 "이동"으로 센다. 음수(미래 시각)도 제외한다.
    if (!entity.moved_at || !(0 <= now - *entity.moved_at && now - *entity.moved_at <= kMovementWindowSeconds))
        return std::string("최근 0.5초 내 실제 이동 없음");
    return std::nullopt;
}

}  // namespace pi::decide
