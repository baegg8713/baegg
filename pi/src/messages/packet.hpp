/*
 * [파일 개요] src/messages/packet.hpp — 게임 패킷 경로의 메시지
 *
 * (앱으로서 설명)
 *   이 앱의 "귀" 에 해당한다. 노트북의 게임 트래픽이 Pi 를 지나가므로(Pi 가 라우터 역할) 캡처할 수 있다.
 *   흐름: CaptureAdapter(캡처 스레드, libpcap)가 TCP 세그먼트를 CapturedPacket 으로 publish
 *         → PacketInterpreter(엔진 스레드)가 TCP 재조립·opcode 해석 후 PacketEvent publish
 *         → StateModel 이 받아 월드(몬스터 좌표·전투 상태·포만감 등)를 갱신하고 StateChanged publish.
 *   또 해석 계층은 "몇 개 처리했는지" 를 PacketsInterpreted 로 캡처 adapter 에 돌려보내 역압(backpressure)을 건다.
 *
 * (개발지식을 위한 설명)
 *   - 원시 바이트 → 타입 있는 사건(typed event)으로 바꿔, 상태 계층이 opcode·바이트 오프셋을 전혀 몰라도 되게 한다(추상화 경계).
 *   - "_candidate" 접미사: 리버스 엔지니어링으로 추정한 해석이라 확정이 아니라는 표시다.
 *   - 역압(backpressure): 생산자(캡처)가 소비자(해석)보다 빠를 때 생산자를 멈춰 메모리 폭주를 막는 기법.
 *     여기서는 "보낸 수 - 확인된 수 < 4096" 일 때만 보내도록 한다.
 *
 * (언어/문법 설명)
 *   std::variant(여러 타입 중 하나를 담는 타입 안전 공용체), inline constexpr 상수, static_assert(컴파일 시간 검사)가 핵심이다.
 */
// 패킷 경로의 메시지입니다: 캡처 adapter → 해석 계층(interpret) → 상태 계층(state), 해석 → 캡처 adapter(역압).
// 해석 결과를 타입 있는 사건(PacketEvent)으로 정해, 상태 계층이 opcode·바이트 위치·문자열 키를 몰라도 되게 합니다.
// 원본 Python: legacy/packet_monitor_core.py(MonitorDecoder.record, decode), legacy/pi_app/packet_input.py.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "messages/common.hpp"

namespace pi::msg {

// ---------------------------------------------------------------- 캡처 adapter → 해석

/*
 * (앱으로서 설명) libpcap 이 잡은 TCP 세그먼트 하나. 게임 서버 포트 8000(본 연결)·4011(말하기 등 보조 연결)만 캡처한다.
 *   payload 는 TCP 데이터 부분만이고, 게임 메시지 경계와 일치하지 않을 수 있어 해석 계층이 재조립한다.
 * (개발지식을 위한 설명) TCP 는 바이트 스트림이라 "메시지 하나 = 세그먼트 하나" 가 아니다. seq(순서 번호)로 이어 붙여야 한다.
 * (언어/문법 설명) std::uint16_t 포트(0~65535), std::uint32_t 시퀀스 번호처럼 프로토콜 필드 크기에 맞춘 고정 폭 정수를 쓴다.
 */
// CapturedPacket 은 캡처 adapter 가 받은 TCP 세그먼트 하나입니다(Python gersang_pcap_offline_decoder.Packet).
// 해석 계층이 libpcap·tshark 를 모른 채 같은 형태로 재조립하게 하려고, 캡처 방식과 무관한 값만 담습니다.
struct CapturedPacket {
    std::uint64_t capture = 0;   // 캡처 세대(CaptureStarted.capture). 이전 캡처의 늦은 패킷을 버리는 데 쓴다.
    std::int64_t frame = 0;      // 캡처 안의 프레임 번호(1부터)
    double time_wall = 0;        // 캡처 시각 epoch 초
    double captured_mono = 0;    // 같은 순간의 steady 초(전투 와치독 기준점)
    std::string src;
    std::string dst;
    std::uint16_t sport = 0;
    std::uint16_t dport = 0;
    std::uint32_t seq = 0;
    std::uint32_t ack = 0;
    std::uint8_t flags = 0;      // TCP flags (FIN=1, SYN=2, RST=4, ...)
    Bytes payload;
};

// (앱으로서 설명) UI 의 "캡처 시작" → CaptureAdapter 가 publish. capture 는 캡처 세대 번호로 캡처할 때마다 1씩 오른다.
// CaptureStarted 는 새 캡처가 시작됐음을 알립니다.
// 상태 계층이 이전 캡처의 세션·엔티티·전투 번호를 버리고 새로 시작하게 합니다(Python DecisionRuntime.start_capture).
struct CaptureStarted {
    std::uint64_t capture = 0;
    std::string interface_name;
    std::string server;          // 서버 IPv4 필터(비어 있으면 전체)
};

// CaptureEnded 는 캡처가 끝났음을 알립니다(사용자 중지·tshark/pcap 오류·해석 오류).
// 상태 계층이 OFFLINE 으로 바뀌고 판단 계층이 자동 입력을 멈추게 합니다.
struct CaptureEnded {
    std::uint64_t capture = 0;
    std::string reason;          // 비어 있으면 정상 중지
};

// ConnectionClosed 는 서버 포트 8000 연결에서 FIN/RST 를 본 것입니다.
// 게임 연결이 끊기면 자동 입력을 바로 멈춰야 해서, 해석 결과를 기다리지 않고 따로 알립니다.
struct ConnectionClosed {
    std::uint64_t capture = 0;
    std::string src;
    std::uint16_t sport = 0;
    std::string dst;
    std::uint16_t dport = 0;
};

// ---------------------------------------------------------------- 해석 → 상태: 타입 있는 사건

// (앱으로서 설명) S2C = 서버→클라이언트(게임이 보내 준 정보), C2S = 클라이언트→서버(내가 게임에서 한 행동).
enum class Direction { S2C, C2S };

/*
 * (앱으로서 설명) 모든 PacketEvent 에 붙는 공통 정보: 어느 연결(session)·방향·시각·opcode 인지, 원본 바이트.
 * (언어/문법 설명) std::optional<std::uint16_t> opcode: TCP 조각처럼 opcode 를 모르는 레코드는 값이 비어 있다.
 */
// RecordMeta 는 해석한 메시지 하나의 공통 머리입니다(Python record 의 최상위 필드).
// 상태 계층이 세션·방향·시각만으로 거를 수 있게, 사건 종류와 상관없는 값을 한곳에 모읍니다.
struct RecordMeta {
    std::uint64_t capture = 0;
    Direction direction = Direction::S2C;
    std::uint16_t server_port = 0;
    std::string src;
    std::uint16_t sport = 0;
    std::string dst;
    std::uint16_t dport = 0;
    std::int64_t session = 0;            // 연결 식별자. 재접속하면 바뀐다.
    double unix_s = 0;                   // 첫 세그먼트의 캡처 epoch 초
    double captured_mono = 0;            // 같은 순간의 steady 초
    std::optional<std::uint16_t> opcode; // "0x%04X" 로 표시하는 값
    std::string status;                  // decoded | partial | unknown
    Bytes raw;                           // 메시지 원본(길이 헤더 포함)
};

// (앱으로서 설명) 게임 화면의 캐릭터·몬스터 같은 객체를 "엔티티" 라 부른다. x, y 는 게임 타일 좌표 후보.
// EntityRef 는 엔티티 레코드 하나(위치·유형 후보)입니다.
// 여러 사건(위치 갱신·컨테이너·맵 이동·전투 결과)이 같은 형태의 엔티티 목록을 실어 보내므로 하나로 둡니다.
// entity_id 는 원본 32비트 값이다. 상태 계층은 & 0xFFFF 로 객체 ID 를 쓰고, >> 16 을 그룹 비교에 쓴다.
struct EntityRef {
    std::uint32_t entity_id = 0;
    std::optional<int> x;          // x_candidate (게임 타일)
    std::optional<int> y;          // y_candidate
    std::optional<int> type_raw;
    std::optional<int> subtype_raw;
};

/*
 * (앱으로서 설명)
 *   아래 struct 하나하나가 "게임에서 일어난 일" 의 종류다. 예: CombatMode(전투모드 켜짐/꺼짐), BattleEntryCandidate(전투 진입),
 *   SatietyCandidate(포만감 수치), EntityPositionUpdates(몬스터 위치 갱신). 줄 끝 주석은 그 사건을 만드는 opcode 다.
 *   변환 코드는 src/interpret/packet/typed_event.cpp, 사용하는 곳은 src/state/world.cpp·character_state.cpp.
 * (언어/문법 설명) 한 줄 struct 정의(struct X { int a = 0; };)도 일반 struct 와 같다. 빈 struct 는 "그 사건이 있었다" 는 표시만 한다.
 */
// 아래는 상태 계층이 쓰는 decoded.kind 별 사건이다. 이름은 Python kind 를 따른다.
// 상태 계층이 쓰지 않는 kind 는 OtherKind 로 오고, 원래 필드는 PacketEvent::fields(JSON)에 있다.

struct PlayerIdCandidate { std::uint32_t entity_id = 0; };                       // S2C 0x061B
struct CharacterSelectionCandidate {};                                             // S2C 0x753A
struct SecondaryLoginScreenCandidate {};                                           // S2C 0x7535
struct SecondaryLoginTransitionCandidate {};                                       // S2C 0x0034
struct GameEntryCandidate {};                                                      // S2C 0x3201
struct MapTransitionCandidate {                                                    // S2C 0x0709 / 0x0407
    std::optional<std::string> map_name;   // map_name_candidate
    std::optional<std::uint32_t> entry_entity_id;
    std::optional<int> x;                  // 진입 엔티티 x_candidate
    std::optional<int> y;
    std::vector<EntityRef> embedded_entities;
    std::vector<EntityRef> compact_entities;
};
struct EntityPositionUpdates { std::vector<EntityRef> updates; };                 // S2C 0x03EE
struct EntityDetailCandidate { EntityRef entity; };                                // S2C 0x03F9
struct EntityContainerCandidate {                                                  // S2C 0x03F8
    std::vector<EntityRef> embedded_entities;
    std::vector<EntityRef> compact_entities;
};
struct EntityNameOrMetadata {
    std::uint32_t id_u32 = 0;                       // id_u32_candidate
    std::string name;                               // name_cp949 (UTF-8 로 변환한 값)
    std::optional<std::uint32_t> player_id_by_name; // 디코더가 4011 이름과 맞춰 본캐로 판정한 ID
};
struct EntityUpdateCandidate { std::uint32_t entity_id = 0; };                    // S2C 0x03FA
struct EntityIdCandidate { std::uint32_t id_u32 = 0; std::uint16_t id_low16 = 0; };
struct BattleWaitSignalCandidate { std::uint32_t entity_id = 0; };                // S2C 0x0622
struct BattleRosterCandidate { std::uint32_t entity_id = 0; std::vector<int> types_raw; };  // S2C 0x044D
struct BattleParticipantsCandidate { std::vector<int> types_raw; };               // S2C 0x044E
struct BattleEntryCandidate {                                                      // S2C 0x03F0
    std::optional<int> battle_marker;
    std::vector<int> types_raw;
};
struct BattleEndCandidate {                                                        // S2C 0x308C
    std::vector<EntityRef> embedded_entities;
    std::vector<EntityRef> compact_entities;
};
struct BattleEndNoticeCandidate {                                                  // S2C 0x32DF
    std::vector<EntityRef> embedded_entities;
    std::vector<EntityRef> compact_entities;
};
struct BattleResultSnapshotCandidate {                                             // S2C 0x0FA4
    std::optional<std::int64_t> experience_total;
    std::vector<int> experience_slots;
    std::vector<std::int64_t> experience_gains;
    std::vector<EntityRef> embedded_entities;
    std::vector<EntityRef> compact_entities;
};
struct SatietyCandidate { std::optional<int> current; };                          // S2C 0x1772
struct CombatMode { std::uint32_t entity_id = 0; bool combat = false; };          // S2C 0x0619
struct BattleStartRequestCandidate {};                                             // C2S
struct BattleRejectionNoticeCandidate { std::uint32_t first = 0; std::uint32_t second = 0; };  // C2S 0x30DE values_raw
struct BattleRejectionResponse { int code_raw = 0; };                              // 교차 확인한 전투 거절(코드 14 등)
struct ClientMovementCandidate {};                                                 // C2S 이동 요청
struct OtherKind {};                                                               // 위에 없는 kind (fields 참고)

/*
 * (앱으로서 설명) PacketEvent 하나는 위 사건 타입 중 정확히 하나를 담는다.
 * (개발지식을 위한 설명)
 *   상속 + 가상 함수 대신 "닫힌 합 타입(sum type)" 을 쓴다. 받는 쪽은 std::visit 이나 std::get_if<T> 로 꺼내며,
 *   새 사건을 추가할 때 처리 누락을 찾기 쉽다. 힙 할당도 없다.
 * (언어/문법 설명)
 *   std::variant<A, B, C> 는 A/B/C 중 하나의 값을 담는다. 기본 생성 시 첫 번째 타입(OtherKind)으로 초기화되므로
 *   기본 생성 가능한 빈 타입을 맨 앞에 둔다. 예: if (auto* m = std::get_if<msg::CombatMode>(&event.decoded)) { ... }
 */
using Decoded = std::variant<
    OtherKind, PlayerIdCandidate, CharacterSelectionCandidate, SecondaryLoginScreenCandidate,
    SecondaryLoginTransitionCandidate, GameEntryCandidate, MapTransitionCandidate, EntityPositionUpdates,
    EntityDetailCandidate, EntityContainerCandidate, EntityNameOrMetadata, EntityUpdateCandidate,
    EntityIdCandidate, BattleWaitSignalCandidate, BattleRosterCandidate, BattleParticipantsCandidate,
    BattleEntryCandidate, BattleEndCandidate, BattleEndNoticeCandidate, BattleResultSnapshotCandidate,
    SatietyCandidate, CombatMode, BattleStartRequestCandidate, BattleRejectionNoticeCandidate,
    BattleRejectionResponse, ClientMovementCandidate>;

/*
 * (앱으로서 설명) PacketInterpreter → StateModel. 상태 계층은 decoded(타입 있는 사건)와 meta 만 읽는다.
 *   kind·fields 는 Python 판과 같은 JSON 해석이라 진단 파일·골든 테스트 비교에만 쓴다.
 */
// PacketEvent 는 해석 계층이 메시지 하나를 해석한 결과입니다(Python record 한 줄).
// decoded 는 상태 계층이 쓰는 타입 있는 사건, kind·fields 는 Python 과 같은 이름·값의 전체 해석(진단·골든 비교용)이다.
// 상태 계층은 fields 를 읽지 않는다(읽어야 하면 Decoded 에 타입을 더한다).
struct PacketEvent {
    RecordMeta meta;
    std::string kind;   // decoded.kind (예: "player_id_candidate"), 해석 불가면 "unknown"/"decode_error"
    Decoded decoded;
    Json fields;        // decoded dict 전체(Python 과 같은 키)
};

// (앱으로서 설명) 해석 중 예상 못 한 예외가 나 디코더 상태가 깨졌을 수 있을 때. CaptureAdapter 가 받아 캡처를 멈춘다(잘못된 해석으로 입력하지 않게).
// PacketDecodeFailed 는 해석 계층이 복구할 수 없는 오류로 캡처를 멈춰야 함을 알립니다.
// Python 은 해석 예외가 나면 캡처를 멈췄다. 캡처 adapter 가 받아 캡처를 끝낸다.
struct PacketDecodeFailed {
    std::uint64_t capture = 0;
    std::string error;
};

// ---------------------------------------------------------------- 해석 → 캡처 adapter: 역압

/*
 * (개발지식을 위한 설명)
 *   누적 값(processed) 을 보내는 이유: "+256 개 처리했다" 같은 증분은 메시지 하나를 잃으면 영원히 어긋나지만,
 *   누적 값은 다음 메시지가 오면 저절로 맞춰진다(멱등·자기 교정). 네트워크·비동기 설계에서 자주 쓰는 요령이다.
 */
// PacketsInterpreted 는 해석 계층이 한 캡처에서 지금까지 처리한 CapturedPacket 누적 개수를 알립니다.
// 캡처 adapter 가 "보냈지만 아직 해석하지 않은 패킷" 수를 알아 kCaptureBacklogLimit 에서 캡처를 멈추게 하려는 것이다
// (Python 은 캡처→해석 큐 maxsize=4096 의 put 이 막혀 역압이 걸렸다). 버스 큐가 상한 없이 쌓이는 것을 막는다.
// 누적 값이라 알림 하나를 놓치거나 늦게 받아도 다음 알림으로 바로 맞춰진다. 해석이 버린 패킷(해석 오류 뒤)도 처리로 센다.
struct PacketsInterpreted {
    std::uint64_t capture = 0;     // CaptureStarted.capture. 다른 세대의 알림은 캡처 adapter 가 버린다
    std::uint64_t processed = 0;   // 이 캡처에서 처리한 CapturedPacket 누적 개수
};

// (언어/문법 설명) inline constexpr 변수(C++17): 컴파일 시간 상수이면서 헤더에 두어도 모든 .cpp 가 같은 하나의 변수를 공유한다.
// kCaptureBacklogLimit 은 캡처 adapter 가 해석 확인 없이 앞서 보낼 수 있는 CapturedPacket 수입니다.
// 이만큼 앞서 있으면 캡처 스레드가 다음 패킷을 보내기 전에 PacketsInterpreted 를 기다린다(Python 큐 maxsize 4096 과 같다).
inline constexpr std::uint64_t kCaptureBacklogLimit = 4096;

// kPacketsInterpretedEvery 는 해석 계층이 PacketsInterpreted 를 보내는 간격(처리한 패킷 수)입니다.
// 패킷마다 보내면 버스 메시지가 두 배가 되므로 묶어 보낸다. 상한보다 작아야 캡처가 멈춘 뒤에도 반드시 알림이 와서 풀린다:
// 해석이 버스에 쌓인 패킷을 다 처리하면 마지막 알림 뒤 확인되지 않은 패킷은 간격-1(255) 개 이하라 상한 아래로 내려간다.
inline constexpr std::uint64_t kPacketsInterpretedEvery = 256;
// (언어/문법 설명) static_assert(조건, "메시지"): 컴파일할 때 조건을 검사해 거짓이면 빌드를 실패시킨다. 상수를 잘못 바꾸는 실수를 막는다.
static_assert(kPacketsInterpretedEvery > 0 && kPacketsInterpretedEvery <= kCaptureBacklogLimit,
              "알림 간격이 역압 상한보다 크면 캡처가 멈춘 뒤 풀리지 않는다");

}  // namespace pi::msg
