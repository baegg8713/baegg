// 테스트 전용: DecisionEngine 하나를 버스에 붙이고 상태·시각·HID 결과를 메시지로 넣어 출력 메시지를 확인하는 도구입니다.
/*
 * [파일 개요] tests/decide/engine_fixture.hpp
 * (앱으로서 설명) 판단 계층(DecisionEngine)은 앱의 "두뇌"다. 상태 스냅숏·Tick·HID 결과·UI 명령을 받아
 *   SubmitSequence(입력), FramePolicy(영상 요청), UiView(화면) 등을 낸다. 이 fixture 는 그 엔진 하나만 버스에 붙여
 *   운영과 같은 메시지 경로로 시험한다. 다른 계층(state, hid, screen)은 붙이지 않고, 그 계층이 낼 메시지를 테스트가 직접 publish 한다.
 * (개발지식을 위한 설명) 테스트 fixture 패턴: 매 테스트마다 새 EngineFixture 를 만들어 공유 상태 없이 같은 준비를 되풀이한다.
 *   - 입력: publish → bus.dispatch() 로 handler 를 동기 실행한다(엔진 스레드 없이, 테스트 스레드에서).
 *   - 출력: bus::Recorder<M> 가 M 메시지를 모아 두어 "무엇이 나갔는지"만 본다(블랙박스 확인, mock 라이브러리 없이).
 *   - 시간: 실제로 기다리지 않고 Tick{now, mono} 의 값으로 시간을 흘린다(결정적·빠른 테스트).
 *   - 난수: FixedRandom 을 주입해 "무작위" 결정을 정해진 값으로 고정한다(의존성 주입).
 * (언어/문법 설명) struct 의 멤버 기본 초기화(= 값, {인자})는 선언 순서대로 실행된다. 그래서 bus 가 먼저 만들어지고
 *   engine·Recorder 들이 그 bus 를 참조로 받을 수 있다. 순서를 바꾸면 아직 만들어지지 않은 bus 를 쓰게 된다.
 */
#pragma once

#include <memory>
#include <string>

#include "bus/bus.hpp"
#include "decide/decision_engine.hpp"
#include "helpers.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

namespace pi::decide::test {

// EngineFixture 는 엔진과 출력 기록기를 들고 있습니다. state 를 고친 뒤 publish_state 로 보낸다.
// (언어/문법 설명) struct 는 멤버가 기본 public 인 class 다. 테스트 도구처럼 모든 것을 열어 두는 곳에 쓴다.
struct EngineFixture {
    bus::Bus bus;
    // (언어/문법 설명) shared_ptr: 엔진과 테스트가 같은 FixedRandom 객체를 함께 가리키게 한다(테스트가 나중에 값을 넣을 수 있게).
    std::shared_ptr<FixedRandom> random = std::make_shared<FixedRandom>();
    DecisionEngine engine{bus, random};
    bus::Recorder<msg::SubmitSequence> submits{bus};
    bus::Recorder<msg::CancelSequence> cancels{bus};
    bus::Recorder<msg::LogLine> logs{bus};
    bus::Recorder<msg::CommandReply> replies{bus};
    bus::Recorder<msg::FramePolicy> policies{bus};
    bus::Recorder<msg::RequestReasonFrame> reason_requests{bus};
    bus::Recorder<msg::SaveConfig> saves{bus};
    bus::Recorder<msg::AcknowledgeRejection> acknowledged{bus};
    bus::Recorder<msg::TraceEvent> traces{bus};
    bus::Recorder<msg::UiView> views{bus};
    msg::StateSnapshot state = ready_state();
    std::uint64_t version = 0;
    std::uint64_t request = 0;
    std::uint64_t tick_sequence = 0;

    // (앱으로서 설명) 생성자에서 포만감 시퀀스 설정을 넣고 첫 상태를 보내, 앱이 막 기동해 설정을 읽은 직후와 같은 출발점을 만든다.
    EngineFixture() {
        bus.publish(msg::ConfigLoaded{msg::ConfigName::SatietySequence, true, satiety_file(), ""});
        bus.dispatch();
        publish_state();
    }

    // publish_state 는 지금 state 로 단계를 다시 계산해 StateChanged 를 보냅니다.
    void publish_state(msg::StateCause cause = {}) {
        compute_phase(state);
        state.version = ++version;
        state.cause = cause;
        bus.publish(msg::StateChanged{std::make_shared<msg::StateSnapshot>(state)});
        bus.dispatch();
    }

    // tick 은 Python poll 한 번(advance → advance_video)에 해당하는 Tick 을 보냅니다.
    void tick(double mono, double now = 100) {
        bus.publish(msg::Tick{now, mono, static_cast<std::int64_t>(now * 1e9), ++tick_sequence});
        bus.dispatch();
    }

    // (앱으로서 설명) hid 는 HID adapter 가 0.5초마다 내는 HidStatus 를 흉내 낸다(BLE 연결·키보드/마우스 구독 여부).
    void hid(bool running, bool keyboard, bool mouse) {
        msg::HidStatus status;
        status.running = running;
        status.keyboard = keyboard;
        status.absolute_mouse = mouse;
        bus.publish(status);
        bus.dispatch();
    }

    // finish 는 마지막(또는 지정한) 제출의 결과를 보냅니다(Python future.set_result).
    // (언어/문법 설명) std::optional<T> 는 "값이 있거나 없음"을 표현한다. std::nullopt 가 "없음"이다.
    void finish(const msg::SequenceResult& result, std::optional<std::int64_t> id = std::nullopt) {
        const auto& submit = id ? find(*id) : submits.last();
        bus.publish(msg::SequenceFinished{submit.id, submit.owner, result});
        bus.dispatch();
    }

    // (개발지식을 위한 설명) 찾지 못하면 예외를 던져 테스트가 즉시 실패하게 한다(조용히 기본값을 돌려주면 원인이 가려진다).
    const msg::SubmitSequence& find(std::int64_t id) const {
        for (const auto& submit : submits.messages)
            if (submit.id == id) return submit;
        throw std::runtime_error("no submit " + std::to_string(id));
    }

    // command 는 UI 명령을 보내고 그 응답을 돌려줍니다.
    // (언어/문법 설명) 함수 템플릿: 어떤 UI 명령 타입 M 이든 request_id 필드만 있으면 받는다(컴파일 시점에 타입마다 함수가 만들어진다).
    template <class M>
    msg::CommandReply command(M message) {
        message.request_id = ++request;
        bus.publish(message);
        bus.dispatch();
        // (언어/문법 설명) rbegin/rend 는 역방향 반복자다. 가장 최근 응답부터 찾는다.
        for (auto it = replies.messages.rbegin(); it != replies.messages.rend(); ++it)
            if (it->request_id == message.request_id) return *it;
        throw std::runtime_error("no reply");
    }

    // (앱으로서 설명) logged 는 LogLine(사용자 로그 창·application.log 로 가는 문구)에 특정 문구가 나갔는지 본다.
    bool logged(const std::string& part) const {
        for (const auto& line : logs.messages)
            if (line.text.find(part) != std::string::npos) return true;
        return false;
    }
};

}  // namespace pi::decide::test
