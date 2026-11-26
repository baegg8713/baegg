// 테스트 전용: DecisionEngine 하나를 버스에 붙이고 상태·시각·HID 결과를 메시지로 넣어 출력 메시지를 확인하는 도구입니다.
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
struct EngineFixture {
    bus::Bus bus;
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

    void hid(bool running, bool keyboard, bool mouse) {
        msg::HidStatus status;
        status.running = running;
        status.keyboard = keyboard;
        status.absolute_mouse = mouse;
        bus.publish(status);
        bus.dispatch();
    }

    // finish 는 마지막(또는 지정한) 제출의 결과를 보냅니다(Python future.set_result).
    void finish(const msg::SequenceResult& result, std::optional<std::int64_t> id = std::nullopt) {
        const auto& submit = id ? find(*id) : submits.last();
        bus.publish(msg::SequenceFinished{submit.id, submit.owner, result});
        bus.dispatch();
    }

    const msg::SubmitSequence& find(std::int64_t id) const {
        for (const auto& submit : submits.messages)
            if (submit.id == id) return submit;
        throw std::runtime_error("no submit " + std::to_string(id));
    }

    // command 는 UI 명령을 보내고 그 응답을 돌려줍니다.
    template <class M>
    msg::CommandReply command(M message) {
        message.request_id = ++request;
        bus.publish(message);
        bus.dispatch();
        for (auto it = replies.messages.rbegin(); it != replies.messages.rend(); ++it)
            if (it->request_id == message.request_id) return *it;
        throw std::runtime_error("no reply");
    }

    bool logged(const std::string& part) const {
        for (const auto& line : logs.messages)
            if (line.text.find(part) != std::string::npos) return true;
        return false;
    }
};

}  // namespace pi::decide::test
