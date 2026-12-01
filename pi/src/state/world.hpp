/*
 * [파일 개요] src/state/world.hpp
 * (앱으로서 설명) 게임 서버가 보낸 패킷으로 재구성한 "게임 세계(월드)" 모델입니다.
 *   누가(본캐 ID) 어느 맵에 있고, 주변 몬스터·유저가 어디에 무슨 유형으로 있는지, 지금 전투 대기/진입/종료 중인지, 다른 유저가 어떤 몬스터와
 *   교전 중인지, 포만감·경험치가 얼마인지를 담습니다. 자동 사냥(Hunter)이 "어느 몬스터를 우클릭할지" 고르는 재료가 모두 여기서 나옵니다.
 *   흐름: PacketInterpreter --PacketEvent--> StateModel → CharacterState::apply → GameState::apply → 스냅숏(StateSnapshot).
 * (개발지식을 위한 설명) 이벤트 소싱과 비슷한 구조입니다. 상태를 직접 받는 것이 아니라 사건(event)을 순서대로 적용(apply)해 상태를 만듭니다.
 *   그래서 같은 패킷 기록을 다시 넣으면 같은 상태가 재현되고, Python 판과 골든 비교(tests/data/state/golden.jsonl)가 가능합니다.
 * (언어/문법 설명) 이 헤더는 std::optional·std::unordered_map·std::map·std::pair 를 이용한 데이터 모델링 예시입니다.
 */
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

/*
 * (앱으로서 설명) 화면 속 객체(몬스터, 다른 유저, 내 캐릭터) 하나. type_code 로 몬스터/유저를 구분하고, moved_at 으로 "최근에 실제로 움직였는지" 를 봅니다.
 *   자동 사냥은 최근 0.5초 안에 움직이지 않은 몬스터(다른 전투에 묶였을 가능성)를 클릭 대상에서 뺍니다(targeting::exclusion_reason).
 * (개발지식을 위한 설명) 부분 갱신 데이터 모델: 패킷마다 일부 필드만 오므로 "모름" 과 "0" 을 구분해야 합니다. 그래서 optional 을 씁니다.
 * (언어/문법 설명) std::optional<int> x; 는 기본으로 "값 없음" 상태로 시작합니다.
 */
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

/*
 * (앱으로서 설명) 맵 위 모든 객체를 ID(16비트)로 찾는 표입니다. 순서까지 기억하는 이유는 "같은 거리의 몬스터가 둘이면 먼저 본 것을 고른다" 같은
 *   동률 규칙이 Python 판과 같아야 하기 때문입니다.
 * (개발지식을 위한 설명) 삽입 순서 보존 맵 = "순서 배열(vector) + 해시 표(unordered_map)". 조회는 O(1), 순회는 삽입 순서입니다.
 *   개별 삭제가 없다는 사용 패턴(통째로만 비움) 덕분에 이렇게 단순하게 만들 수 있었습니다. 요구 사항에 맞춰 자료구조를 고르는 좋은 예입니다.
 * (언어/문법 설명) find 가 const/non-const 두 벌 있는 것은 "const 오버로드" 관용구입니다. const 객체에서는 const Entity* 를, 아니면 Entity* 를 돌려줍니다.
 *   Entity& 반환(get_or_insert)은 표 안의 원소를 직접 고칠 수 있게 참조를 주는 것입니다.
 *   unordered_map 원소의 참조는 삽입·재해시(rehash)에도 유효하지만 clear() 로 지우면 무효가 되므로 오래 쥐지 않습니다.
 */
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
    const std::vector<std::uint16_t>& order() const { return order_; }  // (언어/문법 설명) 클래스 안에 정의한 멤버 함수는 암시적으로 inline. const 참조를 돌려줘 복사 없이 읽기만 허용

    // size 는 엔티티 수입니다(테스트·진단용).
    // 스냅숏 벡터의 용량을 미리 잡는 데도 씁니다.
    std::size_t size() const { return order_.size(); }

private:
    std::vector<std::uint16_t> order_;
    std::unordered_map<std::uint16_t, Entity> entities_;
};

/*
 * (앱으로서 설명) "다른 유저가 이 몬스터와 싸우려는 중" 이라는 신호입니다. 자동 사냥이 남이 잡으려는 몬스터를 클릭하지 않게 합니다.
 * (개발지식을 위한 설명) 시간 기반 상태(TTL): 신호가 온 시각(stamp)과 유지 시간(hold_s)을 함께 저장해, 시간이 지나 실제 이동이 보이면 해제합니다.
 */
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

/*
 * (앱으로서 설명) 월드 모델 본체입니다. 상태는 두 수명으로 나뉩니다.
 *   - 세션 단위(session, server_ip, clock): TCP 연결이 바뀔 때만 바뀐다.
 *   - 캐릭터 단위(player ~ last_gains): 캐릭터 선택·새 세션 때 reset_character 로 통째로 지운다.
 *   필드 이름이 곧 게임 개념입니다: battle(전투 중), waiting_since(전투 대기 시작), allies/opponents(전투 로스터), satiety(포만감),
 *   wait_signals/engagements(다른 유저의 교전 신호) 등.
 * (개발지식을 위한 설명) 멤버를 public 으로 열어 CharacterState 가 직접 읽고 고칩니다. 캡슐화보다 원본(Python)과의 1:1 대조를 택한 설계 결정입니다.
 *   이 객체는 엔진 스레드만 만지므로 락이 없습니다(ARCHITECTURE §6).
 * (언어/문법 설명) 생성자 GameState() 는 .cpp 에서 정의합니다(reset_character 를 불러 초기 상태를 만든다).
 *   std::map 은 키 정렬, std::unordered_map 은 해시 기반(순서 없음)입니다. 정렬 순서가 결과에 영향을 주는 opponents 만 map 을 씁니다.
 */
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

    // learn_name 은 이름과 유형을 서로 맞춥니다: 유형을 아는 몬스터면 이름별 유형을 기억하고, 유형을 모르면 기억에서 채웁니다.
    // 상세 패킷을 놓친 몬스터도 같은 이름의 몬스터 유형으로 분류하려는 것이다. 전투 중에는 하지 않는다(전투 맵 객체).
    void learn_name(Entity& entity);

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
    // 이름 → 유형(type_code, subtype). 같은 맵에서 이름으로 확인한 몬스터 유형이고 맵 이동·캐릭터 변경 때 비운다.
    // 상세 패킷 없이 위치·이름만 받은 몬스터에 같은 이름 몬스터의 유형을 붙이려는 것이다.
    std::unordered_map<std::string, std::pair<int, int>> field_monster_names;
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
    std::optional<std::pair<std::uint16_t, double>> pending_wait_actor;  // (앱으로서 설명) 짝 신호의 앞쪽(유저 ID, 시각). 20ms 안에 몬스터 ID 가 오면 교전 짝이 된다
    std::vector<int> pending_roster;
    double roster_time = 0;
    std::optional<int> satiety;
    std::optional<int> satiety_before;
    std::optional<int> satiety_after;
    std::optional<std::int64_t> last_experience;
    std::vector<std::pair<int, std::int64_t>> last_gains;
};

}  // namespace pi::state
