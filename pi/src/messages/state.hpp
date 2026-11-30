/*
 * [파일 개요] src/messages/state.hpp — 상태 계층이 내보내는 스냅숏과 사건, 상태 계층이 받는 명령
 *
 * (앱으로서 설명)
 *   이 앱의 "기억" 에 해당한다. StateModel(src/state/state_model.cpp)이 PacketEvent·캡처 시작/종료·UI 플래그를 받을 때마다
 *   "지금 게임이 어떤 상태인가" 를 통째로 담은 StateSnapshot 을 만들어 StateChanged 로 publish 한다.
 *   예: 내 캐릭터 ID, 맵 이름, 전투 중인지, 몇 번째 전투인지, 포만감, 주변 몬스터 목록과 좌표.
 *   DecisionEngine(판단)과 UI 는 이 스냅숏만 보고 사냥할지·전투 입력을 할지·화면에 무엇을 표시할지 정한다.
 *
 * (개발지식을 위한 설명)
 *   - 불변 스냅숏(immutable snapshot): 상태를 바꾸는 쪽(상태 계층)과 읽는 쪽(판단·UI)을 분리한다. 읽는 쪽은
 *     shared_ptr<const StateSnapshot> 을 들고 있으면 나중에 상태가 바뀌어도 자기가 본 시점의 값이 그대로 남는다.
 *     함수형 프로그래밍/Redux 의 "state → new state" 와 비슷한 사고방식이다.
 *   - 스냅숏에 담기 어려운 "순간적 전이"(전투 종료, 거절 14 등)는 별도 사건 메시지로 같은 입력의 StateChanged 보다 먼저 보낸다.
 *
 * (언어/문법 설명)
 *   inline 함수, struct 안의 const 멤버 함수, 범위 for, 포인터 반환(nullptr = 없음), std::pair 가 쓰인다.
 */
// 상태 계층(state)이 내보내는 메시지입니다: 월드·내 캐릭터 상태의 스냅숏과 상태 전이 사건.
// 판단 계층이 상태 객체의 멤버를 직접 읽지 않고, 불변 스냅숏과 사건으로만 상태를 알게 합니다.
// 원본 Python: legacy/pi_app/world.py(GameState, Entity), legacy/pi_app/state.py(CharacterState, Phase).
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "messages/common.hpp"
#include "messages/packet.hpp"

namespace pi::msg {

/*
 * (앱으로서 설명)
 *   Offline=캡처 꺼짐/연결 끊김, FieldReady=필드에서 전투 가능(자동 사냥 가능), FieldUnconfirmed=전투모드 패킷을 아직 못 받음,
 *   FieldBlocked=사망·포만감 0·거절 등으로 전투 불가, Waiting=전투 대기, Battle=전투 중, Unknown=아직 확인 중.
 *   우선순위 규칙은 CharacterState::phase(src/state/character_state.cpp) 에 있다.
 * (개발지식을 위한 설명) 상태 기계(state machine)의 상태를 enum 으로 표현하면 분기 누락을 컴파일러 경고로 잡을 수 있다.
 */
// Phase 는 내 캐릭터 단계입니다(Python state.Phase). 표시 문구는 phase_text 로 얻는다.
// 판단은 문구가 아니라 이 값으로 분기한다(문구를 바꿔도 동작이 바뀌지 않게).
enum class Phase { Unknown, Offline, FieldReady, FieldUnconfirmed, FieldBlocked, Waiting, Battle };

// (언어/문법 설명) 한국어 문자열 리터럴은 소스 파일이 UTF-8 이므로 UTF-8 바이트로 저장된다. ImGui 도 UTF-8 을 그대로 그린다.
// phase_text 는 Phase 의 화면 문구입니다(Python Phase 의 값과 같다).
inline const char* phase_text(Phase phase) {
    switch (phase) {
        case Phase::Unknown: return "확인 중";
        case Phase::Offline: return "캡처 중지 / 연결 종료";
        case Phase::FieldReady: return "일반 필드 · 전투 가능";
        case Phase::FieldUnconfirmed: return "일반 필드 · 전투모드 미수신";
        case Phase::FieldBlocked: return "일반 필드 · 전투 불가";
        case Phase::Waiting: return "전투 대기";
        case Phase::Battle: return "전투";
    }
    return "";
}

// (앱으로서 설명) "다른 유저가 이 몬스터와 싸우는 중" 신호. 남의 몬스터를 우클릭하지 않도록 사냥 대상에서 일정 시간 뺀다.
// Engagement 는 엔티티에 걸린 교전 신호입니다(Python GameState.engagements[id]).
// actor 는 교전 상대(유저) 객체 ID, 없으면 상대 미확인. hold_s 동안 클릭에서 제외한다.
struct Engagement {
    std::optional<std::uint16_t> actor;
    double stamp = 0;     // epoch 초
    double hold_s = 0;
};

/*
 * (앱으로서 설명) 화면 주변의 몬스터·유저 한 개체. Hunter 는 이 목록에서 targeting::exclusion_reason 이 빈(제외 사유 없는)
 *   몬스터 중 가장 가까운 것을 골라 우클릭한다. 좌표가 없거나(optional 비어 있음) 최근에 안 움직인 것은 제외된다.
 * (언어/문법 설명) 여러 optional 필드: 패킷에서 그 정보를 아직 못 받은 경우를 0 같은 가짜 값 대신 "없음" 으로 표현한다.
 */
// EntitySnapshot 은 엔티티 하나의 상태입니다(Python world.Entity + 교전 신호).
// 클릭 대상 제외 규칙(판단 계층 targeting)이 필요한 신호 시각을 함께 실어, 판단이 월드 객체를 다시 묻지 않게 합니다.
struct EntitySnapshot {
    std::uint16_t id = 0;
    std::optional<int> x;            // 게임 타일
    std::optional<int> y;
    double seen = 0;                 // 마지막 좌표 수신 epoch 초
    std::optional<double> moved_at;  // 실제로 좌표가 바뀐 마지막 epoch 초
    std::optional<int> type_code;
    std::optional<int> subtype;
    std::string name;
    std::optional<Engagement> engagement;
    std::optional<double> wait_signal_at;    // 직접 대기 신호(2초 유지)
    std::optional<double> paired_signal_at;  // 유저-몬스터 연속 신호(11초 유지)
};

// (앱으로서 설명) 수동으로 시작한 전투의 상대 몬스터 유형. Hunter 가 "이 유형을 사냥 대상 기준" 으로 삼는 데 쓴다(ARCHITECTURE §9.1).
// BattleTarget 은 전투 진입 직전 내 캐릭터와 짝지어진 몬스터입니다(Python confirmed_battle_target).
struct BattleTarget {
    std::uint16_t id = 0;
    int type_code = 0;
    int subtype = 0;
};

// (언어/문법 설명) struct 안에서 enum class Source 를 선언하면서 동시에 source 멤버를 기본값 Source::Packet 으로 선언한다.
// StateCause 는 이 스냅숏을 만든 입력의 요약입니다.
// 좌상단 보정처럼 "어떤 패킷 뒤의 상태인지"가 필요한 판단이 패킷 사건을 따로 구독하지 않게 합니다.
struct StateCause {
    enum class Source { Packet, Capture, Connection, Flag, Command } source = Source::Packet;
    std::optional<Direction> direction;
    std::uint16_t server_port = 0;
    std::string kind;    // 패킷 kind (Source::Packet)
    double unix_s = 0;
    std::string dst;
};

/*
 * (앱으로서 설명) 상태 계층의 "사진 한 장". 연결·캐릭터·전투·엔티티 네 묶음으로 나뉜다. version 은 1씩 올라 몇 번째 상태인지 알려 준다.
 *   capture_epoch 는 "캡처 세대" 로, 판단 계층이 이전 캡처에서 세운 계획(전투·사냥 기준)을 버리는 데 쓴다.
 * (개발지식을 위한 설명) 판단 계층이 상태 객체를 직접 참조하지 않으니, 상태 계층 내부 구조를 바꿔도 이 struct 만 유지하면 된다.
 */
// StateSnapshot 은 상태 계층의 한 시점 전체 상태입니다(불변).
// 판단·UI 가 상태를 읽는 유일한 방법이다. 매 입력 처리 뒤 바뀌었으면 새 스냅숏을 만든다.
struct StateSnapshot {
    std::uint64_t version = 0;         // 스냅숏마다 1씩 오른다
    std::uint64_t capture_epoch = 0;   // 캡처를 새로 시작할 때마다 오른다(Python CharacterState 교체)
    StateCause cause;

    // 연결
    bool capturing = false;
    bool connection_closed = false;
    std::optional<std::int64_t> session;
    std::string server_ip;
    std::string peer;                  // "src:sport>dst:dport"
    std::string login_step;            // '접속 확인 중'·'2차 로그인 화면'·'캐릭터 선택 화면'·'현재 접속 중'

    // 캐릭터
    Phase phase = Phase::Offline;
    std::optional<std::uint16_t> player;
    std::string map_name;
    std::optional<bool> combat;        // 전투모드(미수신이면 비어 있다)
    int combat_epoch = 0;              // 전투모드가 켜질 때마다 오른다
    bool field_confirmed = false;
    bool dead = false;                 // UI 수동 전환
    bool checking_whisper = false;     // UI 수동 전환
    bool rejected = false;             // 전투 거부 응답을 받음
    std::string blocked_reason;        // '본캐릭터 사망'·'포만감 0'·'전투 거부 패킷' 또는 빈 값
    std::optional<int> satiety;
    double ended_until_mono = 0;       // 이 시각까지 '전투종료' 표시
    std::optional<std::uint32_t> rejection_notice_first;   // 0x30DE 값(표시 5초)
    std::optional<std::uint32_t> rejection_notice_second;
    double rejection_notice_until_mono = 0;

    // 전투
    bool battle = false;
    std::optional<double> waiting_since;     // epoch 초
    int battle_number = 0;
    std::optional<double> battle_started_at; // epoch 초
    std::optional<double> battle_entered_mono;
    std::optional<BattleTarget> battle_target;
    bool in_battle_cycle = false;
    std::optional<std::int64_t> last_experience;
    // (언어/문법 설명) std::pair<int, std::int64_t>: 두 값을 묶는 표준 타입(.first, .second). 여기서는 (슬롯, 경험치 증가량).
    std::vector<std::pair<int, std::int64_t>> last_gains;

    std::vector<EntitySnapshot> entities;    // id 오름차순 아님: 처음 본 순서(Python dict 순서)

    // (언어/문법 설명) 반환형 const EntitySnapshot*: 찾으면 벡터 원소의 주소, 없으면 nullptr. 스냅숏이 살아 있는 동안만 유효하다.
    // (언어/문법 설명) *player 는 optional 의 값을 꺼내는 연산자. 앞에서 if (!player) 로 비었는지 먼저 확인한다.
    // own 은 내 캐릭터 엔티티(없으면 nullptr)입니다.
    const EntitySnapshot* own() const {
        if (!player) return nullptr;
        for (const auto& entity : entities)
            if (entity.id == *player) return &entity;
        return nullptr;
    }
    // find 는 id 의 엔티티(없으면 nullptr)입니다.
    const EntitySnapshot* find(std::uint16_t id) const {
        for (const auto& entity : entities)
            if (entity.id == id) return &entity;
        return nullptr;
    }
};

// (앱으로서 설명) StateModel → DecisionEngine. 입력 하나를 처리할 때마다 한 번 온다(초당 수백 번일 수 있다).
// StateChanged 는 새 스냅숏이 만들어졌음을 알립니다.
// 스냅숏을 shared_ptr 로 공유해 구독자가 여럿이어도 복사하지 않는다.
struct StateChanged {
    std::shared_ptr<const StateSnapshot> snapshot;
};

// (개발지식을 위한 설명) 순서 보장: 버스는 FIFO 라 사건을 StateChanged 보다 먼저 publish 하면 받는 쪽에서도 먼저 처리된다.
// (개발지식을 위한 설명) DecisionEngine 은 이 사건들을 모아 두었다가(flush_deferred) 다음 StateChanged 에서 "반영된 상태" 와 함께 처리한다.
// 아래는 스냅숏만으로는 놓치기 쉬운 순간적인 상태 전이 사건이다. 같은 입력에서 나온 사건은 그 입력의 StateChanged 보다 먼저 온다.

// CharacterOrMapChanged 는 S2C 맵 이동·캐릭터 선택·본캐 ID 패킷을 받았음을 알립니다(상태 반영 전).
// 진행 중인 좌상단 보정 기록을 취소해야 하기 때문입니다(Python DecisionRuntime.apply_record 첫 부분).
struct CharacterOrMapChanged {
    std::string kind;
};

// BattleEnded 는 전투 종료를 판정했음을 알립니다(Python end_evidence).
// source 는 근거 kind, field_entity 는 필드 몬스터 재출현으로 판정했을 때 그 객체.
struct BattleEnded {
    std::string source;
    std::optional<std::uint16_t> opcode;
    std::optional<std::uint16_t> field_entity;
    double packet_time = 0;
    int battle_number = 0;
};

// (앱으로서 설명) 거절 코드 14 는 서버가 자동 입력을 의심한 신호로 보고, 모든 자동 입력을 멈추고 증거 사진(logs/14/reason.png)을 남긴다.
// BattleRejected 는 현재 세션에서 서버가 전투 거절 코드를 보냈음을 알립니다.
// 코드 14 면 판단 계층이 모든 입력을 멈추고 사진을 요청한다.
struct BattleRejected {
    int code = 0;
    double unix_s = 0;
    double captured_mono = 0;
};

// RejectionNoticeSeen 은 클라이언트의 전투 불가 신호(C2S 0x30DE, 포트 8000)를 본 것입니다.
// 판단 계층이 20초 영상 기록을 시작한다.
struct RejectionNoticeSeen {
    std::uint32_t first = 0;
    std::uint32_t second = 0;
    double unix_s = 0;
};

// ---------------------------------------------------------------- 상태 계층이 받는 명령

// (앱으로서 설명) UI 의 "본캐 사망"·"귓속말 확인" 토글 → StateModel. 상태 계층만 상태를 바꾼다는 원칙(단일 소유자)을 지키려 명령 메시지로 보낸다.
// SetManualFlag 는 사람이 직접 바꾸는 상태(본캐 사망·귓속말 확인)를 뒤집습니다.
// 패킷으로 확정할 수 없는 상태라 UI 버튼으로 바꾸지만, 상태의 주인은 상태 계층이므로 명령으로 보냅니다.
struct SetManualFlag {
    enum class Flag { Dead, CheckingWhisper } flag = Flag::Dead;
    std::optional<bool> value;   // 비어 있으면 뒤집기
};

// (앱으로서 설명) DecisionEngine::start_hunting(사용자가 자동 우클릭을 다시 켬)이 publish → StateModel 이 rejected 를 푼다.
// AcknowledgeRejection 은 전투 거부 상태를 해제합니다(Python start_hunting 이 state.rejected=False).
// 사용자가 게임에서 확인하고 자동 사냥을 다시 켰다는 판단 계층의 결정을 상태에 반영합니다.
struct AcknowledgeRejection {};

}  // namespace pi::msg
