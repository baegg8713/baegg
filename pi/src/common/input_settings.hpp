/*
 * [파일 개요: common/input_settings.hpp]
 * (앱으로서 설명) 입력 설정(input_settings.json): HID 로 나가는 입력 종류마다의 우선순위(1~8, 퇴각은 9 고정)와,
 *   코드에 있던 짧은 시퀀스(A·F·Tab·45초 복구 앞부분·본캐 사망 회복 앞부분·거절 14 커서 이동·사냥 우클릭 형태)를 담는다.
 *   UI 의 '입력 설정' 탭이 이 값을 고치고, 판단 계층이 받아 바로 쓴다(재시작 없이 반영).
 * (개발지식을 위한 설명) UI 와 판단 계층이 서로의 헤더를 include 할 수 없어(계층 규칙), 목록·기본값·검사를 common 에 한 벌만 둔다.
 */
// 입력 종류별 우선순위와 편집 가능한 시퀀스 설정입니다(판단 계층·UI 공용).
// 두 계층이 같은 목록·기본값·검사를 쓰게 해, UI 에서 통과한 설정이 판단 계층에서 거절되는 일이 없게 합니다.
#pragma once

#include <array>
#include <map>
#include <string>

#include <nlohmann/json.hpp>

namespace pi::common {

// InputKind 는 HID 로 나가는 입력의 종류입니다.
// 우선순위를 종류마다 따로 정할 수 있어야, 예를 들어 포만감 회복이 전투 시작에 끊기지 않게 하는 식의 조정이 가능하다.
enum class InputKind {
    HunterClick,       // 사냥 우클릭
    CombatMode,        // 전투모드 A
    CombatSetup,       // 초상화 켜기 F
    Satiety,           // 포만감 회복(포만감 낮음)
    IdleRecovery,      // 45초 정체 복구(앞부분 + 포만감)
    PortraitBaseline,  // 초상화 활성 확인 후 최초 포만감
    LeaderRevive,      // 본캐 사망 회복(앞부분 + 포만감)
    MemberRevive,      // 일반 캐릭터 사망 회복(포만감)
    Manual,            // 수동 실행(시퀀스 탭·휴대폰·미리보기)
    Reconnect,         // 재접속 시퀀스 1·2
    RejectionMove,     // 거절 14 사진 전 커서 이동
    RejectionNotice,   // 거절 14 공지 입력
    LoginTab,          // 접속 후 첫 전투 Tab
    Battle,            // 전투 입력(시작·시점 이동·공격)
    Retreat,           // 퇴각
};

// SequenceSource 는 그 입력의 시퀀스를 어디서 고치는지입니다.
// 입력 설정 탭이 행마다 편집 방법(이 설정·포만감 파일·재접속 파일·전투 탭·편집 없음)을 다르게 보여 주려고 둔다.
enum class SequenceSource { Settings, SatietyFile, ReconnectFiles, BattleTab, Generated };

// InputKindInfo 는 입력 종류 하나의 설정 키·이름·기본 우선순위·시퀀스 출처입니다.
// 목록 한 곳에서 설정 파일 키와 화면 문구를 함께 정해, 종류를 더할 때 빠뜨리는 곳이 없게 한다.
struct InputKindInfo {
    InputKind kind;
    const char* key;
    const char* label;
    int default_priority;
    SequenceSource source;
    const char* note;   // 화면에 보일 시퀀스 설명(출처가 Settings 가 아닐 때)
};

// kMinInputPriority·kMaxInputPriority 는 고칠 수 있는 우선순위 범위, kRetreatPriority 는 퇴각의 고정 우선순위입니다.
// 퇴각은 전투를 끝내는 유일한 길이라 항상 다른 모든 입력보다 높아야 해서 고칠 수 없게 범위 밖의 값으로 둔다.
inline constexpr int kMinInputPriority = 1;
inline constexpr int kMaxInputPriority = 8;
inline constexpr int kRetreatPriority = 9;

// kTargetPoint 는 사냥 우클릭 시퀀스에서 goto 에 좌표 대신 쓰는 이름입니다(실행 때 고른 몬스터 좌표로 바뀐다).
// 우클릭 형태(대기·버튼)는 고치게 하되 좌표는 매번 계산해야 해서 자리표시 이름으로 둔다.
inline constexpr const char* kTargetPoint = "target";

// kInputKinds 는 모든 입력 종류의 표입니다(화면에 보이는 순서).
// 설정 파일의 키와 화면 문구, 기본 우선순위(사냥 1 · 수동 3 · 전투 5 · 퇴각 9)가 모두 여기서 나온다.
inline constexpr std::array<InputKindInfo, 15> kInputKinds = {{
    {InputKind::HunterClick, "hunter_click", "사냥 우클릭", 1, SequenceSource::Settings, ""},
    {InputKind::CombatMode, "combat_mode", "전투모드 A", 1, SequenceSource::Settings, ""},
    {InputKind::CombatSetup, "combat_setup", "초상화 켜기 F", 1, SequenceSource::Settings, ""},
    {InputKind::Satiety, "satiety", "포만감 회복", 1, SequenceSource::SatietyFile, "포만감.json"},
    {InputKind::IdleRecovery, "idle_recovery", "45초 정체 복구", 1, SequenceSource::Generated, "Enter → 포만감.json"},
    {InputKind::PortraitBaseline, "portrait_baseline", "초상화 활성 확인 후 최초 포만감", 1, SequenceSource::Generated, "포만감.json 사용"},
    {InputKind::LeaderRevive, "leader_revive", "본캐 사망 회복", 1, SequenceSource::Settings, "이 시퀀스 뒤에 포만감.json"},
    {InputKind::MemberRevive, "member_revive", "일반 캐릭터 사망 회복", 1, SequenceSource::Generated, "포만감.json 사용"},
    {InputKind::Manual, "manual", "수동 실행", 3, SequenceSource::Generated, "시퀀스 탭·휴대폰에서 실행한 시퀀스"},
    {InputKind::Reconnect, "reconnect", "재접속", 3, SequenceSource::ReconnectFiles, "재접속 시퀀스 1·2 파일"},
    {InputKind::RejectionMove, "rejection_move", "거절 14 커서 이동", 3, SequenceSource::Settings, ""},
    {InputKind::RejectionNotice, "rejection_notice", "거절 14 공지", 3, SequenceSource::Generated, "결과.txt 의 문구를 입력"},
    {InputKind::LoginTab, "login_tab", "접속 후 Tab", 5, SequenceSource::Settings, ""},
    {InputKind::Battle, "battle", "전투 입력", 5, SequenceSource::BattleTab, "전투 탭에서 편집"},
    {InputKind::Retreat, "retreat", "퇴각", kRetreatPriority, SequenceSource::BattleTab, "전투 탭에서 편집"},
}};

// input_kind_info 는 종류의 표 항목을 돌려줍니다.
// 표가 종류 순서와 같다고 가정하지 않고 찾아, 표 순서를 화면 순서대로 바꿔도 틀리지 않게 한다.
const InputKindInfo& input_kind_info(InputKind kind);

// default_input_steps 는 출처가 Settings 인 종류의 기본 시퀀스입니다(아니면 std::invalid_argument).
// 설정 파일이 없거나 그 키가 빠졌을 때, 그리고 화면의 '기본값' 버튼이 이 값을 쓴다. 예전 코드에 박혀 있던 값과 같다.
nlohmann::json default_input_steps(InputKind kind);

// validate_input_steps 는 종류의 시퀀스를 검사합니다(틀리면 std::invalid_argument).
// 사냥 우클릭은 goto "target" 이 하나 이상 있어야 하고, 검사는 그 자리에 화면 중앙을 넣어 한다.
void validate_input_steps(InputKind kind, const nlohmann::json& steps);

// resolve_target 은 goto "target" 을 주어진 좌표로 바꾼 시퀀스를 돌려줍니다.
// 사냥 우클릭 시퀀스는 고른 몬스터마다 좌표가 달라 제출 직전에 바꾼다.
nlohmann::json resolve_target(const nlohmann::json& steps, int x, int y);

// InputSettings 는 종류별 우선순위와 Settings 출처 시퀀스입니다(모든 종류가 채워져 있다).
// 판단 계층은 이 값으로 선점 여부와 실제 시퀀스를 정하고, UI 는 같은 값을 고쳐 저장 명령으로 보낸다.
struct InputSettings {
    std::map<InputKind, int> priorities;
    std::map<InputKind, nlohmann::json> sequences;

    // defaults 는 모든 종류를 기본값으로 채운 설정입니다.
    // 설정 파일이 없을 때 예전과 같은 동작을 하게 한다.
    static InputSettings defaults();
    // from_json 은 설정 파일 내용을 검사해 읽습니다. 빠진 키는 기본값, 모르는 키·범위 밖 값·잘못된 시퀀스는 std::invalid_argument.
    // 일부가 틀린 설정을 반쯤 적용하면 무엇이 쓰이는지 알 수 없어, 하나라도 틀리면 전체를 거절한다.
    static InputSettings from_json(const nlohmann::json& data);
    // to_json 은 저장할 JSON 입니다(퇴각은 항상 9).
    // 화면과 파일이 같은 모양을 쓰게 한다.
    nlohmann::json to_json() const;

    // priority·steps 는 종류의 우선순위와 시퀀스입니다(steps 는 Settings 출처만, 아니면 std::invalid_argument).
    // 맵을 직접 읽으면 빠진 키에서 기본값을 만들어 버리므로 확인하는 접근자를 둔다.
    int priority(InputKind kind) const;
    const nlohmann::json& steps(InputKind kind) const;
};

}  // namespace pi::common
