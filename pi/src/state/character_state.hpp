/*
 * [파일 개요] src/state/character_state.hpp
 * (앱으로서 설명) "내 캐릭터가 지금 무엇을 하고 있는가" 를 판정하는 상태 머신입니다. 월드(GameState) 위에 다음을 얹습니다.
 *   - 단계(Phase): 오프라인 / 확인 중 / 필드(전투 가능·미확인·불가) / 전투 대기 / 전투. 판단 계층의 자동 사냥·영상 요청 속도가 이것으로 정해진다.
 *   - 전투 주기: 전투 번호(battle_number), 진입 시각(16초 퇴각 감시 기준), 종료 근거(EndEvidence), '전투종료' 1초 표시.
 *   - 사용자 수동 표시(dead, checking_whisper)와 전투 거절(rejected).
 * (개발지식을 위한 설명) 상태 머신을 "현재 단계 변수" 로 저장하지 않고 여러 사실(플래그)로부터 매번 phase() 로 계산합니다.
 *   우선순위 규칙 하나로 단계가 정해져 모순된 상태가 생기지 않습니다(파생 상태, derived state).
 *   시간은 시계를 읽지 않고 호출자가 now_mono 로 넘깁니다 → 테스트에서 시간을 마음대로 조작할 수 있습니다(시간 주입).
 * (언어/문법 설명) 기본 비교 연산자 "= default"(C++20), optional<bool> 의 3상태(없음/false/true) 같은 문법이 나옵니다.
 */
// 내 캐릭터 상태 머신입니다(Python legacy/pi_app/state.py 의 CharacterState).
// 월드(GameState) 위에 자기 캐릭터의 단계(접속·필드·전투 대기·전투·전투 불가)와 전투 주기(번호·시작 시각)를 관리한다.
// 시계를 읽지 않는다: Python 이 time.monotonic() 을 부르던 곳은 호출자가 넘긴 now_mono(마지막 Tick)를 쓴다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "state/world.hpp"

namespace pi::state {

// EndEvidence 는 전투 종료로 판정한 근거입니다(Python apply 가 돌려주는 dict(source, opcode, field_entity)).
// 판단 계층이 로그·진단 기록에 종료 근거를 남기려면 어떤 패킷으로 끝났는지가 필요합니다.
struct EndEvidence {
    std::string source;
    std::optional<std::uint16_t> opcode;
    std::optional<std::uint16_t> field_entity;
};

// Peer 는 추적 중인 게임 TCP 연결(src, sport, dst, dport)입니다(Python CharacterState.peer 튜플).
// FIN/RST 사건이 지금 추적 중인 연결의 것인지 대조하려고 둡니다.
struct Peer {
    std::string src;
    std::uint16_t sport = 0;
    std::string dst;
    std::uint16_t dport = 0;
    bool operator==(const Peer&) const = default;  // (언어/문법 설명) C++20 기본 비교: 모든 멤버를 순서대로 == 비교하는 연산자를 컴파일러가 만든다
};

// CharacterState 는 자기 캐릭터의 단계와 전투 주기를 패킷으로 갱신하는 상태 머신입니다.
// GameState 는 순수 객체 모델이라 자동 입력에 필요한 판단(필드 확정·전투 번호·종료 근거)을 따로 둡니다.
// 새 캡처는 이 객체를 새로 만든다(Python DecisionRuntime.start_capture). Python 의 pattern 은 판단 계층이 가진다.
class CharacterState {
public:
    // apply 는 패킷 사건 하나를 월드와 캐릭터 상태에 반영하고, 전투 종료로 판정했으면 그 근거를 돌려줍니다.
    // 월드 반영 전후의 상태를 비교해야 전투 진입·세션 변경·종료를 알 수 있어 한 함수에서 순서대로 처리합니다.
    // now_mono 는 Python time.monotonic() 대신 쓰는 지금 steady 초(ended_until·rejection_notice_until 계산).
    std::optional<EndEvidence> apply(const msg::PacketEvent& event, double now_mono);

    /*
     * (앱으로서 설명) UI 의 상태 문구('일반 필드 · 전투 가능' 등)와 자동 입력 허용 여부의 근원입니다. FieldReady 일 때만 자동 우클릭이 의미가 있습니다.
     * (개발지식을 위한 설명) 우선순위 사슬(if → return 의 연속)로 상태를 정하는 패턴. 위에 있을수록 강한 조건입니다(예: 연결 끊김이면 다른 건 볼 필요 없음).
     */
    // phase 는 현재 캐릭터 단계를 우선순위대로 판정합니다.
    // 여러 조건이 겹칠 수 있어 오프라인 > 사망 > 전투 > 전투 불가 > 대기 > 미확인 > 전투모드 순으로 하나만 고릅니다.
    msg::Phase phase() const;

    // blocked_reason 은 전투를 시작하면 안 되는 사유 문구입니다(없으면 빈 문자열).
    // 사망·포만감 0·전투 거부는 자동 우클릭을 멈춰야 하는 조건이라 phase 와 화면 표시가 같은 문구를 쓰게 한 곳에 둡니다.
    std::string blocked_reason() const;

    // field_return_signal 은 전투 중 받은 패킷에서 일반 필드 몬스터 객체를 찾아 그 ID 를 돌려줍니다.
    // 종료/결과 패킷이 빠져도 같은 세션에 필드 몬스터 패킷이 다시 오면 전투가 끝났다고 보려고 존재합니다.
    // 0x8000 비트가 켜진 ID 를 몬스터로 보는 규칙은 관찰에 따른 것입니다.
    std::optional<std::uint16_t> field_return_signal(const msg::Decoded& decoded) const;

    // finish_battle 은 전투를 끝내고 일반 필드 상태로 되돌립니다.
    // 전투 중 객체(전투 맵 좌표)가 필드 판단에 섞이지 않게 엔티티를 비우고 전투 전 내 필드 좌표를 복원하며,
    // 엔티티 정리·'전투종료' 1초 표시는 한 전투 주기에 한 번만 해 중복 종료 패킷이 새 필드 몬스터를 지우지 않게 합니다.
    void finish_battle(double now_mono);

    // (개발지식을 위한 설명) 아래 public 멤버들은 StateModel::make_snapshot 이 읽어 불변 스냅숏으로 복사한다. 판단 계층은 이 객체를 직접 보지 않는다
    GameState world;  // (언어/문법 설명) 포함(composition): CharacterState 가 GameState 를 값으로 소유한다
    std::optional<bool> combat;           // 본캐 전투모드(0x0619): 미수신이면 비어 있다
    // (언어/문법 설명) optional<bool> 은 "모름 / 꺼짐 / 켜짐" 세 상태를 표현한다. if (combat) 는 "값 있음", if (*combat) 는 "켜짐" 이니 혼동에 주의
    int combat_epoch = 0;                 // 전투모드가 켜질 때마다 오른다
    bool capturing = false;
    double last_packet = 0;               // 마지막으로 반영한 S2C 패킷 epoch 초
    bool field_confirmed = false;
    std::optional<Entity> field_position; // 전투 전 마지막 필드 위치(복사본)
    bool in_battle_cycle = false;
    bool connection_closed = false;
    std::optional<Peer> peer;
    std::string login_step = "접속 확인 중";  // (앱으로서 설명) 접속 진행 문구(로그인 화면·캐릭터 선택 등). 필드 확정 전 UI 에 보인다
    bool rejected = false;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> rejection_notice;
    double rejection_notice_until = 0;    // steady 초
    bool dead = false;
    bool checking_whisper = false;
    int battle_number = 0;
    std::optional<ConfirmedTarget> battle_target;
    std::optional<double> battle_started_at;
    std::optional<double> battle_entered_monotonic;  // (앱으로서 설명) 전투 진입 패킷의 steady 시각. 판단 계층의 "16초 넘으면 퇴각" 감시 기준
    double ended_until = 0;               // steady 초
};

}  // namespace pi::state
