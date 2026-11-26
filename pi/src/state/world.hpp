// 패킷에서 만든 월드 모델입니다(Python legacy/pi_app/world.py 의 GameState, Entity).
// 서버(TCP 8000)가 보낸 S2C 사건으로 세션·본캐 ID·맵·엔티티 좌표/유형, 전투 대기·진입·종료 신호,
// 다른 유저와 몬스터의 교전 신호, 포만감·경험치를 갱신한다. 시각 stamp 는 패킷 캡처 epoch 초다.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "messages/packet.hpp"

namespace pi::state {

// Entity 는 객체 하나의 마지막 좌표·수신 시각·유형입니다(Python world.Entity).
// 패킷마다 일부 필드만 오므로(위치만, 유형만) 모두 비어 있을 수 있게 optional 로 둡니다.
// x,y: 게임 좌표, seen: 마지막 좌표 수신 epoch 초, moved_at: 좌표가 실제로 바뀐 마지막 시각.
struct Entity {
    std::optional<int> x;
    std::optional<int> y;
    double seen = 0;
    std::optional<int> type_code;
    std::optional<int> subtype;
    std::string name;
    std::optional<double> moved_at;
};

// is_typed_monster 는 엔티티의 유형 코드가 알려진 몬스터 코드인지 봅니다(Python world.is_typed_monster).
// 짝 신호 해석·유형 기억·전투 종료 추정에서 유형이 확인된 몬스터만 믿으려고 존재합니다.
bool is_typed_monster(const Entity& entity);

// EntityTable 은 처음 넣은 순서를 지키는 ID → Entity 표입니다.
// Python dict 의 삽입 순서를 스냅숏 entities 순서로 그대로 내보내야 하고(가까운 대상 고르기의 동률 처리 등),
// 원본은 엔티티를 하나씩 지우지 않고 통째로만 비우므로 순서 배열 + 해시 표로 충분합니다.
class EntityTable {
public:
    // get_or_insert 는 id 의 엔티티를 돌려주고, 없으면 빈 엔티티를 끝에 넣습니다(Python setdefault).
    // 위치·이름 패킷이 처음 본 객체를 만들 때 순서를 기록하려고 둡니다.
    Entity& get_or_insert(std::uint16_t id);

    // find 는 id 의 엔티티(없으면 nullptr)입니다(Python dict.get).
    // 존재 여부만 보고 새로 만들면 안 되는 판정(교전 짝·필드 복귀 신호)에 씁니다.
    Entity* find(std::uint16_t id);
    const Entity* find(std::uint16_t id) const;

    // assign 은 id 에 엔티티를 대입합니다(Python entities[id] = value).
    // 전투 종료 때 전투 전 필드 좌표를 복원하는 데 쓰며, 이미 있으면 순서를 유지합니다.
    void assign(std::uint16_t id, const Entity& entity);

    // clear 는 모든 엔티티와 순서를 지웁니다.
    // 맵 이동·전투 종료로 객체 ID 공간이 바뀌었을 때 이전 객체가 남지 않게 합니다.
    void clear();

    // order 는 삽입 순서의 ID 목록입니다.
    // 스냅숏을 만들 때 Python dict 와 같은 순서로 내보내려고 공개합니다.
    const std::vector<std::uint16_t>& order() const { return order_; }

    // size 는 엔티티 수입니다(테스트·진단용).
    // 스냅숏 벡터의 용량을 미리 잡는 데도 씁니다.
    std::size_t size() const { return order_.size(); }

private:
    std::vector<std::uint16_t> order_;
    std::unordered_map<std::uint16_t, Entity> entities_;
};

// EngagementState 는 몬스터 하나에 걸린 교전 신호입니다(Python engagements[id] dict).
// actor 가 비어 있으면 상대 미확인이다. stamp 뒤 hold_s 가 지난 뒤의 실제 이동에서만 교전을 푼다.
struct EngagementState {
    std::optional<std::uint16_t> actor;
    double stamp = 0;
    double hold_s = 0;
};

// FieldTypeMemory 는 필드에서 확인한 몬스터 유형 한 건입니다(Python field_monster_types[id] 튜플).
// 위치 패킷에는 유형이 없어, 상세 패킷에서 확인한 유형을 ID 별로 기억했다가 복원하려고 둡니다.
struct FieldTypeMemory {
    int type_code = 0;
    int subtype = 0;
    double stamp = 0;
};

// ConfirmedTarget 은 전투 진입 직전 본캐와 짝지어진 몬스터 하나입니다(Python confirmed_battle_target 반환값).
// 수동으로 전투를 시작해도 최근 전투 상대 유형을 자동 우클릭 기준으로 삼으려고 존재합니다.
struct ConfirmedTarget {
    std::uint16_t id = 0;
    int type_code = 0;
    int subtype = 0;
};

// GameState 는 한 게임 세션의 객체·전투 신호를 담는 월드 모델입니다(Python world.GameState).
// 캐릭터 상태 머신(CharacterState)이 반영 전후를 비교해 전투 진입·종료를 판정하므로 월드 갱신만 따로 둡니다.
// 세션이 바뀌면 캐릭터 단위 상태를 모두 초기화합니다. 멤버는 CharacterState 가 직접 읽고 고친다(원본과 같은 관계).
class GameState {
public:
    GameState();

    // reset_character 는 캐릭터·맵에 딸린 모든 상태를 비웁니다.
    // 캐릭터 선택이나 새 세션 뒤에 이전 캐릭터의 객체·전투 신호가 남으면 엉뚱한 대상을 판단하므로 통째로 초기화합니다.
    void reset_character();

    // position 은 객체의 게임 좌표를 갱신하고 실제 이동 여부를 기록합니다. ident 는 하위 16비트만 쓴다.
    // 재조립 순서상 더 오래된 패킷이 늦게 올 수 있어 seen 보다 이른 stamp 는 무시하고,
    // "최근에 실제로 움직인 몬스터"만 클릭하는 규칙을 위해 좌표가 바뀐 때만 moved_at 을 바꿉니다.
    Entity& position(std::uint32_t ident, std::optional<int> x, std::optional<int> y, double stamp);

    // describe 는 객체 상세(좌표+유형) 한 건을 반영하고 필드 몬스터 유형 기억을 갱신합니다.
    // 위치 패킷에는 유형이 없으므로 상세 패킷에서 확인한 유형을 ID 별로 기억해 두어야 나중에 복원할 수 있습니다.
    void describe(const msg::EntityRef& detail, double stamp);

    // confirmed_battle_target 은 전투 진입 직전 본캐와 짝지어진 몬스터가 정확히 하나면 그것을 돌려줍니다.
    // 후보가 여럿이면 잘못 고를 수 있어 비워 둡니다. 짝 신호 유효 시간은 11초(PAIRED_HOLD_SECONDS)입니다.
    std::optional<ConfirmedTarget> confirmed_battle_target(double stamp) const;

    // apply 는 S2C(서버 포트 8000) 사건 하나를 월드에 반영합니다.
    // 세션이 바뀐 직후 이전 연결의 늦은 패킷이 새 캐릭터 상태를 오염시키지 않도록, 로그인·캐릭터 전환 신호로만 새 세션을 받아들입니다.
    void apply(const msg::PacketEvent& event);

    // 세션 단위(reset_character 로 지우지 않는다)
    std::optional<std::int64_t> session;
    std::string server_ip;
    std::optional<double> clock;

    // 캐릭터 단위(reset_character 로 지운다)
    std::optional<std::uint16_t> player;
    std::string map_name;
    EntityTable entities;
    std::unordered_map<std::uint16_t, FieldTypeMemory> field_monster_types;
    bool battle = false;
    std::optional<double> waiting_since;
    bool awaiting_result = false;
    std::optional<int> marker;
    std::vector<int> allies;
    std::map<int, double> opponents;   // 상대 유형 코드 → 마지막으로 본 시각
    std::optional<int> opponent_entries;
    std::unordered_map<std::uint16_t, double> wait_signals;
    std::unordered_map<std::uint16_t, double> paired_wait_signals;
    std::unordered_map<std::uint16_t, EngagementState> engagements;
    std::optional<std::pair<std::uint16_t, double>> pending_wait_actor;
    std::vector<int> pending_roster;
    double roster_time = 0;
    std::optional<int> satiety;
    std::optional<int> satiety_before;
    std::optional<int> satiety_after;
    std::optional<std::int64_t> last_experience;
    std::vector<std::pair<int, std::int64_t>> last_gains;
};

}  // namespace pi::state
