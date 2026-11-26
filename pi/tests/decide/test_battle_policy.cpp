// 전투 정책 시나리오 테스트(legacy/tests/test_battle_camera.py BattlePolicyTests 를 옮긴 것).
// 엔진을 버스에 붙여 전투 상태·판독 프레임·거절 사건을 메시지로 넣고 SubmitSequence·CancelSequence·FramePolicy 를 본다.
#include <catch2/catch_test_macros.hpp>

#include "engine_fixture.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

// PolicyFixture 는 Python BattlePolicyTests.setUp 과 같은 상태입니다:
// BLE 키보드만 연결, 캡처 중, steady 100초에 전투 진입(세션 1, 전투 번호 1).
struct PolicyFixture : EngineFixture {
    PolicyFixture() {
        hid(true, true, false);
        state.battle = true;
        state.battle_number = 1;
        state.battle_entered_mono = 100;
        state.battle_started_at = 1000;
        state.in_battle_cycle = true;
        publish_state();
    }

    // battle_submits 는 전투 판단이 낸 제출만 모읍니다(테스트가 직접 낸 수동 시퀀스는 뺀다).
    std::vector<json> battle_submits() const {
        std::vector<json> out;
        for (const auto& submit : submits.messages)
            if (submit.owner == msg::InputOwner::Battle) out.push_back(submit.steps);
        return out;
    }

    // frame 은 지금 요청 조건으로 판독한 프레임 하나를 보냅니다(Python frames.snapshot 의 latest).
    void frame(msg::FrameReading reading) {
        const auto& policy = engine.frame_policy();
        reading.policy_id = policy.policy_id;
        reading.key = policy.key;
        bus.publish(reading);
        bus.dispatch();
    }
};

}  // namespace

TEST_CASE("sixteen second limit starts at battle entry and preempts even a pending attack") {
    PolicyFixture f;
    f.tick(100.1);
    BattleCamera* plan = f.engine.battle_camera();
    REQUIRE(plan);
    CHECK(plan->battle_deadline == 116);
    plan->last_progress = 112;
    plan->attack_pending = true;
    // Python: runtime.manual_future = plan.future = Future(). 같은 제출 하나가 수동 칸과 계획을 함께 차지하게 한다.
    REQUIRE(f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})}).ok);
    const auto pending = f.submits.last().id;
    plan->input_submitted(pending);
    f.tick(115.99);
    CHECK(f.cancels.empty());
    f.tick(116);
    CHECK(f.cancels.size() == 1);
    CHECK(f.battle_submits().empty());
    f.finish(failed_result(), pending);
    f.tick(116.04);
    CHECK(f.battle_submits() == std::vector<json>{retreat_open()});
    CHECK_FALSE(plan->attack_pending);
}

TEST_CASE("bad group count sends escape before starting the battle sequence") {
    for (const std::vector<int>& groups : {std::vector<int>{}, std::vector<int>{3}, std::vector<int>{3, 6, 9}}) {
        PolicyFixture f;
        f.tick(100.05);
        msg::FrameReading reading;
        reading.pattern = msg::PatternReading{"확정된 예외 패턴", 12, groups, {}, true};
        reading.detail = "확정된 예외 패턴";
        reading.camera = msg::CameraReading{P(117, 31), {}};
        reading.requested_at = 100.04;
        reading.timing.frame_id = 1;
        reading.timing.sequence = 1;
        reading.timing.sender_ns = 1;
        reading.timing.received_at = 100.05;
        reading.timing.ready_at = 100.07;
        f.frame(reading);
        f.tick(100.1);
        CHECK(f.battle_submits() == std::vector<json>{retreat_open()});
        REQUIRE(f.engine.battle_camera());
        REQUIRE(f.engine.battle_camera()->timeout_reason);
        CHECK(f.engine.battle_camera()->timeout_reason->find("3부대 조건") != std::string::npos);
    }
}

TEST_CASE("an earlier retreat failure is retried when the absolute limit arrives") {
    PolicyFixture f;
    f.tick(101);
    BattleCamera* plan = f.engine.battle_camera();
    REQUIRE(plan);
    plan->finished = true;
    plan->retreat_stage = RetreatStage::Failed;
    f.tick(114.9);
    CHECK(f.battle_submits().empty());
    f.tick(116);
    CHECK(f.battle_submits() == std::vector<json>{retreat_open()});
    CHECK(plan->retreat_at_limit);
}

TEST_CASE("rejection notice requests a single twenty second recording") {
    PolicyFixture f;
    REQUIRE(f.command(msg::SetVideoMode{0, "무시", 0}).ok);
    f.bus.publish(msg::RejectionNoticeSeen{4, 0, 1000});
    f.tick(101);
    const msg::FramePolicy request = f.engine.frame_policy();
    CHECK(request.rate == 20);
    CHECK(request.record_until_mono == 121);
    REQUIRE(request.recording);
    CHECK(*request.recording == static_cast<std::int64_t>(100 * 1e9));
    CHECK(f.logged("전투 불가 패킷 · 20 FPS로 20초 저장"));
    f.bus.publish(msg::RejectionNoticeSeen{4, 0, 1000});
    f.tick(120.9);
    CHECK(f.engine.frame_policy().policy_id == request.policy_id);
    CHECK(f.engine.frame_policy().recording == request.recording);
    CHECK(f.engine.frame_policy().record_until_mono == 121);
    f.tick(121);
    CHECK_FALSE(f.engine.frame_policy().recording);
    CHECK(f.logged("전투 불가 영상 저장 요청 종료"));
}

TEST_CASE("rejection 14 stops all automation until the user rearms the hunter") {
    PolicyFixture f;
    f.engine.hunter().enabled = true;
    f.bus.publish(msg::RejectionNoticeSeen{4, 0, 1001});
    f.publish_state();
    CHECK(f.engine.hunter().enabled);
    f.bus.publish(msg::BattleRejected{14, 1001});
    f.state.rejected = true;
    f.publish_state();
    CHECK(f.engine.rejection_paused());
    CHECK(f.cancels.size() == 1);
    CHECK_FALSE(f.engine.hunter().enabled);
    CHECK(f.reason_requests.size() == 1);
    CHECK(f.logged("전투 거절 14 · 입력 중단 · 게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요."));
    const auto refused = f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})});
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.");
    f.engine.mapping().x_coeff = std::array<double, 3>{1, 0, 0};
    f.engine.mapping().y_coeff = std::array<double, 3>{0, 1, 0};
    f.hid(true, true, true);
    CHECK(f.command(msg::StartHunting{0, 0}).ok);
    CHECK_FALSE(f.engine.rejection_paused());
    CHECK(f.engine.hunter().enabled);
    CHECK(f.acknowledged.size() == 1);
}

TEST_CASE("every rejection 14 requests one reason photo even while already paused") {
    PolicyFixture f;
    for (int round = 0; round < 2; ++round) {
        f.bus.publish(msg::BattleRejected{14, 1001});
        f.publish_state();
        CHECK(f.reason_requests.size() == static_cast<std::size_t>(round + 1));
        CHECK_FALSE(f.engine.rejection_recording());
    }
    CHECK(f.engine.rejection_paused());
    // 다른 거절 코드는 사진도 정지도 요청하지 않는다.
    PolicyFixture other;
    other.bus.publish(msg::BattleRejected{3, 1001});
    other.publish_state();
    CHECK(other.reason_requests.empty());
    CHECK_FALSE(other.engine.rejection_paused());
}
