/*
 * [파일 개요] src/state/state_model.hpp
 * (앱으로서 설명) 상태 계층이 버스에 붙는 유일한 클래스입니다.
 *   받는 메시지: CaptureStarted/CaptureEnded(캡처 adapter), PacketEvent/ConnectionClosed(패킷 해석 계층), Tick(app),
 *               SetManualFlag(UI: 사망·귓속말 확인), AcknowledgeRejection(판단: 사냥 재시작 때 거절 해제).
 *   보내는 메시지: CharacterOrMapChanged, BattleEnded, BattleRejected, RejectionNoticeSeen(사건) → StateChanged(불변 스냅숏) 순서.
 *   판단 계층(DecisionEngine)과 UI 는 오직 StateChanged 의 스냅숏으로만 게임 상태를 봅니다.
 * (개발지식을 위한 설명) 불변 스냅숏(immutable snapshot) 패턴: 상태 객체를 밖에 공유하지 않고, 바뀔 때마다 읽기 전용 사본을
 *   shared_ptr<const T> 로 내보냅니다. 받는 쪽은 언제 읽어도 일관된 상태를 보고, 여러 구독자가 복사 없이 같은 사본을 공유합니다.
 *   version 번호로 같은 상태를 두 번 처리하지 않게 하고, capture_epoch 로 이전 캡처의 결과를 구분합니다(세대 번호).
 * (언어/문법 설명) std::shared_ptr<const T>: 참조 계수 스마트 포인터 + const 로 "공유하되 아무도 못 고치는" 객체를 표현합니다.
 */
// 상태 계층의 버스 연결부입니다: 패킷·캡처·연결·명령 메시지를 받아 CharacterState 를 갱신하고 스냅숏·사건을 내보냅니다.
// 판단·UI 가 상태 객체를 직접 읽지 않고 불변 스냅숏(StateChanged)과 사건만 받게 하려고, 상태 객체를 이 클래스 안에 가둡니다.
// 원본 Python: DecisionRuntime.start_capture·apply_record(상태 부분), ui.Application.poll(capture_end·connection_end).
#pragma once

#include <cstdint>
#include <memory>  // (언어/문법 설명) std::shared_ptr, std::make_shared

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "state/character_state.hpp"

namespace pi::state {

// StateModel 은 버스에 붙는 상태 계층 본체입니다.
// 입력 하나를 처리할 때마다 사건(CharacterOrMapChanged → BattleEnded/BattleRejected/RejectionNoticeSeen)과
// 새 스냅숏(StateChanged)을 이 순서로 보내, 구독자가 사건을 받은 시점에 직전·직후 상태를 구분할 수 있게 합니다.
// 엔진 스레드 하나에서만 불리므로 락이 없다.
class StateModel {
public:
    // StateModel 은 bus 에 자기가 받을 메시지를 등록합니다.
    // 계층이 무엇에 의존하는지가 생성자 한 곳에 드러나게 하려고 구독을 모두 여기서 합니다.
    explicit StateModel(bus::Bus& bus);
    StateModel(const StateModel&) = delete;
    StateModel& operator=(const StateModel&) = delete;

    // snapshot 은 마지막으로 낸 스냅숏입니다(처음에는 캡처 전 상태).
    // 테스트·조립 지점이 버스를 거치지 않고 현재 상태를 확인하게 하려고 둡니다.
    std::shared_ptr<const msg::StateSnapshot> snapshot() const { return last_; }

private:
    // on_capture_started 는 상태를 통째로 새로 만들고 캡처 중으로 둡니다(Python start_capture).
    // 이전 캡처의 세션·엔티티·전투 번호가 새 연결 판단에 섞이지 않게 하려고 capture_epoch 를 올립니다.
    void on_capture_started(const msg::CaptureStarted& message);

    /*
     * (앱으로서 설명) 캡처 종료(OFFLINE) 반영을 늦추는 내부 메시지입니다. 캡처를 멈추면 버스 큐에 아직 처리되지 않은 패킷이 남아 있는데,
     *   종료를 바로 반영하면 그 패킷들이 "오프라인 뒤" 에 반영되는 순서 역전이 생깁니다.
     * (개발지식을 위한 설명) FIFO 큐에서 "자기 자신에게 메시지를 다시 보내(hop)" 처리 순서를 뒤로 미루는 기법입니다. 한 번 보낼 때마다
     *   큐의 뒤에 붙으므로, 그 사이 앞에 있던 메시지와 그것이 만든 후속 메시지가 먼저 처리됩니다.
     * (언어/문법 설명) private 중첩 struct 도 버스의 메시지 타입이 될 수 있습니다(버스는 타입별로 handler 를 찾는다). 다른 계층은 이 타입을 볼 수 없습니다.
     */
    // CaptureEndPending 은 캡처 종료 반영을 버스 뒤로 미루는 이 계층 안의 메시지입니다(다른 계층은 모른다).
    // Python 은 해석 스레드가 남은 레코드를 모두 보낸 뒤 capture_end 를 보냈다. 여기서는 캡처 adapter 가 CaptureEnded 를
    // 바로 보내므로, 큐에 그보다 먼저 들어온 CapturedPacket 의 PacketEvent(해석 계층이 한 번 거쳐 보낸다)가 CaptureEnded 뒤에 온다.
    // 종료 반영을 두 번 미뤄(해석 계층이 CaptureEnded 에서 흘려보내는 남은 조각까지) 그 사건들이 먼저 반영되게 한다.
    struct CaptureEndPending {
        std::uint64_t capture = 0;
        int hops = 0;
    };

    // on_capture_ended 는 현재 캡처가 끝났으면 종료 반영을 예약합니다(Python poll 의 capture_end).
    // 이전 캡처의 늦은 종료 알림이 새 캡처를 끄지 않게 캡처 세대를 비교합니다.
    void on_capture_ended(const msg::CaptureEnded& message);

    // on_capture_end_pending 은 미룬 종료를 한 번 더 미루거나, 다 미뤘으면 capturing 을 끄고 스냅숏을 보냅니다.
    // 그사이 새 캡처가 시작됐으면 그 캡처를 끄지 않게 세대를 다시 비교합니다.
    void on_capture_end_pending(const CaptureEndPending& pending);

    // on_connection_closed 는 추적 중인 게임 연결이 닫혔으면 connection_closed 를 켭니다(Python poll 의 connection_end).
    // 다른 TCP 연결의 FIN/RST 로 자동 입력이 멈추지 않게 peer 를 비교합니다.
    void on_connection_closed(const msg::ConnectionClosed& message);

    // on_packet 은 패킷 사건 하나를 반영하고 사건·스냅숏을 보냅니다(Python apply_record 의 상태 부분).
    // 캡처 중이 아니거나 이전 캡처의 사건이면 Python poll 처럼 버립니다.
    void on_packet(const msg::PacketEvent& event);

    // on_tick 은 지금 steady 시각을 기억합니다.
    // 상태 계층은 시계를 읽지 않으므로 마감 시각(ended_until 등)을 이 값으로 계산합니다.
    void on_tick(const msg::Tick& tick);

    // on_manual_flag 는 사람이 직접 바꾸는 플래그(사망·귓속말 확인)를 바꿉니다.
    // 패킷으로 확정할 수 없는 상태라 UI 명령으로 받지만, 상태의 주인은 이 계층이라 여기서 바꿉니다.
    void on_manual_flag(const msg::SetManualFlag& message);

    // on_acknowledge_rejection 은 전투 거부 상태를 풉니다(Python start_hunting 의 state.rejected = False).
    // 거부 해제 결정은 판단 계층이 하고 상태 반영만 여기서 합니다.
    void on_acknowledge_rejection(const msg::AcknowledgeRejection& message);

    // publish_snapshot 은 현재 상태로 새 불변 스냅숏을 만들어 StateChanged 로 보냅니다.
    // 스냅숏마다 version 을 올려 구독자가 같은 상태를 두 번 처리하지 않게 합니다.
    void publish_snapshot(const msg::StateCause& cause);

    bus::Bus& bus_;
    CharacterState state_;  // (개발지식을 위한 설명) 엔진 스레드만 만지므로 락이 없다. 밖으로는 스냅숏 사본만 나간다
    std::uint64_t capture_ = 0;        // 현재 캡처 세대(CaptureStarted.capture)
    std::uint64_t capture_epoch_ = 0;  // CaptureStarted 마다 오른다
    std::uint64_t version_ = 0;
    double now_mono_ = 0;              // 마지막 Tick 의 steady 초
    std::shared_ptr<const msg::StateSnapshot> last_;
};

// make_snapshot 은 CharacterState 로 스냅숏 하나를 만듭니다(version·capture_epoch·cause 는 호출자가 채운다).
// 버스 없이도 상태 → 스냅숏 변환을 시험할 수 있게 자유 함수로 둡니다.
msg::StateSnapshot make_snapshot(const CharacterState& state);

}  // namespace pi::state
