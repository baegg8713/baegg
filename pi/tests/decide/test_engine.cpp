// DecisionEngine 의 명령·설정·영상 요청·화면 모델·진단 기록 테스트(legacy decision.py·ui.py 의 판단 부분).
/*
 * [파일 개요] tests/decide/test_engine.cpp
 * (앱으로서 설명) DecisionEngine 전체를 UI 명령·설정·영상 요청 관점에서 시험한다.
 *   사냥 시작 전제 조건, 수동 시퀀스 거부 규칙(한 번에 입력 하나), 보정 저장, 미리보기, 표시 단계 문구,
 *   객체 목록의 "왜 클릭 후보가 아닌가" 열, 전투 진단 기록, 10Hz UiView 를 다룬다.
 * (개발지식을 위한 설명) UI 가 할 일을 f.command(msg::Xxx{...}) 로 대신 보내고 CommandReply 의 ok·error 를 본다.
 *   즉 UI 화면 없이 "버튼을 누른 결과"를 시험한다. 저장은 SaveConfig 메시지가 나갔는지만 보고 실제 파일은 쓰지 않는다
 *   (파일 쓰기는 storage adapter 테스트의 몫이다). 계층마다 자기 책임만 시험하는 구조를 눈여겨본다.
 */
#include <catch2/catch_test_macros.hpp>

#include "decide/status_view.hpp"
#include "engine_fixture.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

json goto_json(int x, int y) { return json{{"goto", {{"x", x}, {"y", y}}}}; }

// (앱으로서 설명) calibrate 는 좌표 보정이 끝난 것처럼 변환 계수를 직접 넣는다(사냥 시작의 전제 조건).
void calibrate(EngineFixture& f) {
    f.engine.mapping().x_coeff = std::array<double, 3>{10, 0, 0};
    f.engine.mapping().y_coeff = std::array<double, 3>{0, 5, 0};
}

}  // namespace

TEST_CASE("shuffle owns HID until its matching result sequence finishes") {
    EngineFixture f;
    bus::Recorder<msg::ShuffleControl> controls{f.bus};
    f.hid(true, true, true);
    const json keys = json::array({json{{"keyboard", "i"}}});
    std::string file;
    f.engine.set_reconnect_reader([&](const std::string& path) { file = path; return keys; }, "pi");
    f.bus.publish(msg::FeedStatus{true, "connected", 1});
    REQUIRE(f.command(msg::RunSequence{0, keys}).ok);
    f.bus.publish(msg::ToggleShuffle{});
    f.tick(1);
    CHECK(controls.messages.empty());
    REQUIRE_FALSE(f.cancels.messages.empty());
    f.finish(result(msg::SequenceStatus::Cancelled));
    f.tick(2);
    REQUIRE(controls.last().start);
    const auto round = controls.last().round;
    CHECK_FALSE(f.command(msg::RunSequence{0, keys}).ok);
    f.bus.publish(msg::ShuffleFinished{round + 1, 1, ""});
    f.tick(3);
    CHECK(f.submits.messages.size() == 1);
    f.bus.publish(msg::ShuffleFinished{round, 4, ""});
    f.tick(4);
    REQUIRE(file.ends_with("result4.json"));
    REQUIRE(f.submits.messages.size() == 2);
    CHECK_FALSE(f.command(msg::RunSequence{0, keys}).ok);
    f.finish(ok_result());
    f.tick(5);
    CHECK(f.command(msg::RunSequence{0, keys}).ok);
}

// (앱으로서 설명) 사냥 시작은 Python 판과 같은 순서로 전제 조건(캡처·BLE·보정 등)을 확인하고 같은 문구로 거부한다.
TEST_CASE("start hunting checks its preconditions in the Python order with the same messages") {
    EngineFixture f;
    f.state.capturing = false;
    f.publish_state();
    CHECK(f.command(msg::StartHunting{}).error == "캡처를 먼저 시작하세요.");
    f.state.capturing = true;
    f.publish_state();
    CHECK(f.command(msg::StartHunting{}).error == "노트북에서 BLE 절대 마우스 연결을 완료하세요.");
    f.hid(true, true, true);
    CHECK(f.command(msg::StartHunting{}).error == "좌표 보정을 먼저 완료하세요.");
    calibrate(f);
    CHECK(f.command(msg::StartHunting{0, -1}).error == "포만감은 0 이상입니다.");
    REQUIRE(f.command(msg::CornerBegin{}).ok);
    CHECK(f.command(msg::StartHunting{}).error == "좌상단 보정을 완료하거나 취소하세요.");
    REQUIRE(f.command(msg::CornerCancel{}).ok);
    const auto ok = f.command(msg::StartHunting{0, 300});
    CHECK(ok.ok);
    CHECK(ok.message.empty());  // 켜짐 문구는 UI 가 남긴다
    CHECK(f.engine.hunter().enabled);
    CHECK(f.engine.hunter().min_satiety == 300);
}

// (앱으로서 설명) 다른 입력(사냥·다른 수동 시퀀스·전투)이 HID 를 쓰는 동안 수동 시퀀스는 거부된다(입력은 한 번에 하나).
TEST_CASE("manual sequences are refused while other inputs own the HID") {
    EngineFixture f;
    const json keys = json::array({json{{"keyboard", "e"}}});
    CHECK(f.command(msg::RunSequence{0, keys}).error == "블루투스 연결을 먼저 시작하세요.");
    f.hid(true, false, false);
    CHECK(f.command(msg::RunSequence{0, json::array({goto_json(1, 1)})}).error == "BLE 마우스 연결 대기 중입니다.");
    CHECK(f.command(msg::RunSequence{0, keys}).error == "BLE 키보드 연결 대기 중입니다.");
    f.hid(true, true, true);
    CHECK(f.command(msg::RunSequence{0, json::array()}).error ==
          "sequence must be a nonempty list of one-key dictionaries");
    f.engine.hunter().enabled = true;
    CHECK(f.command(msg::RunSequence{0, keys}).error == "자동 우클릭을 먼저 끄세요.");
    f.engine.hunter().enabled = false;
    REQUIRE(f.command(msg::RunSequence{0, keys}).ok);
    CHECK(f.submits.last().owner == msg::InputOwner::Manual);
    CHECK(f.submits.last().jitter);
    CHECK(f.logged("시퀀스 실행 시작"));
    CHECK(f.command(msg::RunSequence{0, keys}).error == "다른 시퀀스 실행 중입니다.");
    CHECK(f.command(msg::CornerBegin{}).error == "시퀀스를 먼저 중단하세요.");
    auto done = ok_result();
    done.steps_total = done.steps_completed = 1;
    f.finish(done);
    f.logs.clear();
    f.tick(1);
    // 끝난 수동 시퀀스 결과는 다음 주기에 Python to_dict 와 같은 JSON 한 줄로 남는다.
    REQUIRE_FALSE(f.logs.empty());
    CHECK(f.logs.messages.front().text.rfind("{\"status\": \"completed\", \"steps_total\": 1, \"steps_completed\": 1", 0) == 0);
    CHECK(f.command(msg::RunSequence{0, keys}).ok);
}

// (앱으로서 설명) 전투 중 수동 시퀀스는 지터(무작위 대기 늘림) 없이 보낸다.
TEST_CASE("manual sequences during a battle run without jitter") {
    EngineFixture f;
    f.hid(true, true, true);
    f.state.battle = true;
    f.state.battle_number = 1;
    f.publish_state();
    REQUIRE(f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})}).ok);
    CHECK_FALSE(f.submits.last().jitter);
}

// (앱으로서 설명) 옛 전체 화면 보정 파일은 버리고 Y 클릭 보정 값만 이어받는다.
TEST_CASE("old full screen calibration is dropped on load but the click offset is kept") {
    EngineFixture f;
    json old = ScreenMapping().to_json();
    old["viewport"] = json::array({0, 0, 1920, 1080});
    old["y_offset"] = -60.0;
    old["samples"] = json::array({json::array({0, 0, 960, 540}), json::array({1, 0, 1005, 564}),
                                  json::array({0, 1, 915, 564})});
    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::Mapping, true, old, ""});
    f.bus.dispatch();
    CHECK_FALSE(f.engine.mapping().x_coeff);
    CHECK(f.engine.mapping().y_offset == -60.0);
    CHECK(f.logged("기존 보정을 해제했습니다. 레터박스 영역 (240,0)~(1680,1080) 기준으로 다시 보정하세요."));

    old["viewport"] = json::array({240, 0, 1680, 1080});
    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::Mapping, true, old, ""});
    f.bus.dispatch();
    REQUIRE(f.engine.mapping().x_coeff);
    CHECK(f.engine.mapping().project(0, 0, 1, 0) == msg::PointI{1005, 564});

    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::Mapping, true, json{{"zoom", 2}}, ""});
    f.bus.dispatch();
    CHECK(f.logged("좌표 설정 읽기 실패: ScreenMapping.__init__() got an unexpected keyword argument 'zoom'"));
}

// (앱으로서 설명) 깨진 전투 입력 설정 파일이 와도 앱은 기본값으로 계속 동작하고 로그만 남긴다.
TEST_CASE("broken battle input settings fall back to the defaults with a log line") {
    EngineFixture f;
    bus::Recorder<msg::BattleInputsView> views(f.bus);
    json broken = default_battle_inputs();
    broken["targets"][0]["lead_px"] = -1;
    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::BattleInputs, true, broken, ""});
    f.bus.dispatch();
    CHECK(f.logged("전투 입력 설정 읽기 실패 · 기본값 사용 · 1번째 대상 조준 거리은 0~2200 사이 정수여야 합니다."));
    CHECK(f.engine.battle_inputs().data == default_battle_inputs());
    REQUIRE(views.size() == 1);
    json changed = default_battle_inputs();
    changed["retreat_gap_ms"] = 100;
    REQUIRE(f.command(msg::SaveBattleInputs{0, changed}).ok);
    CHECK(f.saves.last().name == msg::ConfigName::BattleInputs);
    CHECK(f.engine.battle_inputs().data["retreat_gap_ms"] == 100);
    CHECK(f.command(msg::SaveBattleInputs{0, broken}).error == "1번째 대상 조준 거리은 0~2200 사이 정수여야 합니다.");
    CHECK(f.engine.battle_inputs().data["retreat_gap_ms"] == 100);
}

// (앱으로서 설명) 보정 관련 변경은 판단 계층이 직접 파일을 쓰지 않고 SaveConfig 메시지로 저장 adapter 에 맡긴다.
TEST_CASE("click offset, reset and corner records are saved through the storage adapter") {
    EngineFixture f;
    calibrate(f);
    REQUIRE(f.command(msg::SetClickOffset{0, -60}).ok);
    REQUIRE(f.saves.last().name == msg::ConfigName::Mapping);
    CHECK(f.saves.last().data["y_offset"] == -60.0);
    CHECK(f.command(msg::SetClickOffset{0, std::numeric_limits<double>::infinity()}).error ==
          "Y 보정은 유한한 숫자여야 합니다.");
    REQUIRE(f.command(msg::ResetMapping{}).ok);
    CHECK(f.saves.last().data.is_null());
    CHECK_FALSE(f.engine.mapping().x_coeff);
    CHECK(f.engine.mapping().y_offset == -80);
    CHECK(f.command(msg::CornerApply{}).error == "서로 다른 출발 위치에서 이동 기록을 3개 이상 수집하세요.");
    CHECK(f.command(msg::CornerDeleteRecord{0, 0}).error == "pop index out of range");
}

// (앱으로서 설명) UI 명령으로 보정 기록 한 회를 진행하고 Python 판과 같은 안내 문구를 낸다.
TEST_CASE("corner recording through commands saves a record and reports it like Python") {
    EngineFixture f;
    f.tick(1, 200);
    REQUIRE(f.command(msg::CornerBegin{}).ok);
    CHECK(f.engine.corner().active());
    auto* own = find_entity(f.state, 1);
    own->x = -5;
    own->y = 5;
    own->seen = 201;
    f.publish_state(msg::StateCause{msg::StateCause::Source::Packet, msg::Direction::S2C, 8000,
                                    "entity_position_updates", 201, ""});
    const auto finished = f.command(msg::CornerFinish{});
    REQUIRE(finished.ok);
    CHECK(finished.message == "이동 종료 · 내 ID 1 · [10, 10] → [-5, 5] 저장 (1개)");
    CHECK(f.saves.last().name == msg::ConfigName::CornerRecords);
    CHECK(f.saves.last().data.size() == 1);
    REQUIRE(f.command(msg::CornerDeleteRecord{0, -1}).ok);
    CHECK(f.saves.last().data.empty());
}

// (앱으로서 설명) 캐릭터나 맵이 바뀌면 진행 중인 보정 기록만 취소한다.
TEST_CASE("character or map change cancels only the running corner record") {
    EngineFixture f;
    REQUIRE(f.command(msg::CornerBegin{}).ok);
    f.bus.publish(msg::CharacterOrMapChanged{"map_transition_candidate"});
    f.bus.dispatch();
    CHECK_FALSE(f.engine.corner().active());
    CHECK(f.logged("캐릭터/맵 변경으로 현재 기록만 취소 · 기존 기록 유지"));
}

// (앱으로서 설명) 캡처 중지는 보정 기록과 사냥을 멈추고 답(CommandReply)은 캡처 adapter 가 하므로 여기서는 하지 않는다.
TEST_CASE("stop capture cancels the corner record and the hunter without replying") {
    EngineFixture f;
    f.engine.hunter().enabled = true;
    REQUIRE(f.command(msg::CornerBegin{}).ok);
    const auto replies = f.replies.size();
    f.bus.publish(msg::StopCapture{77});
    f.bus.dispatch();
    CHECK_FALSE(f.engine.corner().active());
    CHECK_FALSE(f.engine.hunter().enabled);
    CHECK(f.replies.size() == replies);
}

// (앱으로서 설명) 미리보기는 대상 위치로 커서만 옮기고 클릭하지 않는다(보정이 맞는지 눈으로 확인하는 기능).
TEST_CASE("preview moves the cursor to the projected entity without clicking") {
    EngineFixture f;
    f.hid(true, true, true);
    calibrate(f);
    f.state.entities.push_back(entity(3, 11, 10, 99.5, 0x44));
    f.publish_state();
    f.tick(1, 100);
    REQUIRE(f.command(msg::PreviewTarget{0, 3}).ok);
    CHECK(f.submits.last().steps == json::array({goto_json(970, 540)}));
    CHECK(f.logged("객체 0003 이동 → (970,540) · 좌표 수신 0.5초 전"));
    CHECK(f.command(msg::PreviewTarget{0, 9}).error == "선택 객체가 제거되었거나 현재 좌표가 없습니다.");
}

// (앱으로서 설명) '자동' 영상 모드에서 요청 FPS 는 표시 단계를 따르고, 전투 중에는 판독 종류를 함께 요청한다(VideoPolicy).
TEST_CASE("automatic video rate follows the display stage and battles request readings") {
    EngineFixture f;
    f.state.capturing = false;
    f.publish_state();
    f.tick(1);
    CHECK(f.engine.frame_policy().rate == 20);  // 게임 접속 시도 중
    CHECK(f.engine.frame_policy().key.stage == "게임 접속 시도 중");
    f.state.capturing = true;
    f.publish_state();
    f.tick(2);
    CHECK(f.engine.frame_policy().rate == 0);  // 전투 가능
    f.state.ended_until_mono = 5;
    f.publish_state();
    f.tick(3);
    CHECK(f.engine.frame_policy().rate == 1);  // 전투종료
    f.state.checking_whisper = true;
    f.state.ended_until_mono = 0;
    f.publish_state();
    f.tick(4);
    CHECK(f.engine.frame_policy().rate == 20);  // 전투 가능 상태 대기중
    REQUIRE(f.command(msg::SetVideoMode{0, "무시", 0}).ok);
    f.tick(5);
    CHECK(f.engine.frame_policy().rate == 0);
    CHECK(f.command(msg::SetVideoMode{0, "60 FPS", 0}).error == "'60 FPS'");
    f.state.battle = true;
    f.state.battle_number = 1;
    f.publish_state();
    f.tick(6);
    CHECK(f.engine.frame_policy().rate == kBattleFps);
    CHECK(f.engine.frame_policy().mode == msg::ReadingMode::Pattern);
    CHECK(f.engine.frame_policy().key.battle_number == 1);
}

// (앱으로서 설명) '사진 한 장' 모드는 버튼을 다시 눌러 번호가 바뀔 때만 새 요청을 낸다.
TEST_CASE("single shot mode keeps its request key until the shot number changes") {
    EngineFixture f;
    REQUIRE(f.command(msg::SetVideoMode{0, "사진 한 장", 1}).ok);
    f.tick(1);
    const auto first = f.engine.frame_policy();
    CHECK(first.rate == 1);
    f.state.ended_until_mono = 5;  // 단계가 바뀌어도
    f.publish_state();
    f.tick(2);
    CHECK(f.engine.frame_policy().policy_id == first.policy_id);
    REQUIRE(f.command(msg::SetVideoMode{0, "사진 한 장", 2}).ok);
    f.tick(3);
    CHECK(f.engine.frame_policy().policy_id != first.policy_id);
    CHECK(f.engine.frame_policy().key.shot == 2);
}

// (앱으로서 설명) 화면 상단의 상태 문구가 Python 판 문구와 같은지 확인한다(문구를 바꾸면 이 테스트도 고친다).
TEST_CASE("display stages use the Python texts") {
    auto s = ready_state();
    CHECK(display(s, std::nullopt, 0).text() == "전투 가능");
    s.capturing = false;
    compute_phase(s);
    auto shown = display(s, std::nullopt, 0);
    CHECK(shown.text() == "게임 접속 시도 중");
    CHECK(shown.reason == "캡처 중지 / 연결 종료");
    CHECK(display(s, std::nullopt, 0, "거상 창 없음").reason == "거상 창 없음");
    s = ready_state();
    s.battle = true;
    compute_phase(s);
    shown = display(s, std::nullopt, 0);
    CHECK(shown.text() == "전투 패턴 읽기");
    CHECK(shown.reason == "미니맵 수신 대기");
    CHECK(display(s, std::string("12시 · 3·9"), 0).text() == "전투");
    s = ready_state();
    s.satiety = 0;
    compute_phase(s);
    shown = display(s, std::nullopt, 0);
    CHECK(shown.text() == "전투 불가");
    CHECK(shown.reason == "포만감 0");
    s = ready_state();
    s.waiting_since = 1;
    compute_phase(s);
    CHECK(display(s, std::nullopt, 0).reason == "전투 필드 진입 대기");
    s = ready_state();
    s.ended_until_mono = 10;
    CHECK(display(s, std::nullopt, 9.9).text() == "전투종료");
    s.rejection_notice_first = 4;
    s.rejection_notice_second = 0;
    s.rejection_notice_until_mono = 10;
    CHECK(rejection_notice_tag(s, 9) == "[전투 거부(4,0)]");
    CHECK(rejection_notice_tag(s, 10).empty());
}

// (앱으로서 설명) 객체 목록의 판정 열이 각 객체가 왜 클릭 후보인지/아닌지(유저, 교전 중, 무이동 등)를 설명한다.
TEST_CASE("entity rows explain why each object is or is not a click candidate") {
    EngineFixture f;
    f.engine.mapping().x_coeff = std::array<double, 3>{10, 0, 500};
    f.engine.mapping().y_coeff = std::array<double, 3>{0, 5, 400};
    f.engine.mapping().y_offset = 10;
    f.state.entities.push_back(entity(2, 11, 10, 99.8, 0x44, std::nullopt, 99.9));
    f.state.entities.push_back(entity(4, 10, 0, 100, 0x42));
    f.state.entities.push_back(entity(5, 200, 10, 100, std::nullopt, std::nullopt, 100));
    f.state.entities.push_back(entity(6, std::nullopt, std::nullopt, 100, 0x44));
    const auto rows = entity_rows(f.state, f.engine.mapping(), f.engine.hunter(), 100);
    REQUIRE(rows.size() == 4);
    CHECK(rows[0].category == "내 캐릭터");
    CHECK(rows[0].judgement == "내 캐릭터");
    CHECK(rows[0].screen == "(960, 540)");
    CHECK(rows[1].category == "44");
    CHECK(rows[1].delta == "1, 0");
    CHECK(rows[1].screen == "(970, 540)");
    CHECK(rows[1].age == "0.2초");
    CHECK(rows[1].judgement == "클릭 후보");
    CHECK(rows[2].category == "42");
    CHECK(rows[2].judgement == "유저");
    CHECK(rows[3].category == "몬스터 · 유형 미분류");
    CHECK(rows[3].screen == "(2860, 540) 밖");
    CHECK(rows[3].judgement == "몬스터 유형 미확인");
    f.engine.hunter().last_clicked_type = MonsterType{0x48, 3};
    const auto typed = entity_rows(f.state, f.engine.mapping(), f.engine.hunter(), 100);
    CHECK(typed[1].judgement == "이전 우클릭 유형 (72, 3)과 다름");
    ScreenMapping none;
    const auto raw = entity_rows(f.state, none, f.engine.hunter(), 100);
    CHECK(raw[1].screen == "화면 밖 / 미보정");
}

// (앱으로서 설명) 전투 프레임이 오면 진단 기록(trace.jsonl)을 열고 전투를 벗어나면 닫는다(TraceOpen/TraceClose 메시지).
TEST_CASE("battle frames open a diagnostic trace and leaving the battle closes it") {
    EngineFixture f;
    bus::Recorder<msg::TraceOpen> opened(f.bus);
    bus::Recorder<msg::TraceClose> closed(f.bus);
    f.state.battle = true;
    f.state.battle_number = 3;
    f.publish_state();
    f.tick(10);
    REQUIRE(opened.size() == 1);
    CHECK(opened.last().battle_number == 3);
    REQUIRE_FALSE(f.traces.empty());
    CHECK(f.traces.messages.front().event == "start");
    CHECK(f.traces.messages.front().fields["fps"] == kBattleFps);
    CHECK(f.traces.messages.front().fields["camera_control"] == "nearest_enemy_lead_aim");
    msg::FrameReading reading;
    reading.policy_id = f.engine.frame_policy().policy_id;
    reading.key = f.engine.frame_policy().key;
    reading.detail = "미니맵 판독 중";
    reading.requested_at = 10.05;
    reading.timing.frame_id = 7;
    reading.timing.received_at = 10.08;
    reading.timing.ready_at = 10.1;
    f.bus.publish(reading);
    f.bus.dispatch();
    f.tick(10.12);
    bool frame = false;
    for (const auto& event : f.traces.messages)
        if (event.event == "frame") {
            frame = true;
            CHECK(event.fields["stage"] == "전투 패턴 읽기");
            CHECK(event.fields["network_ms"] == 30.0);
            CHECK(event.fields["analyze_ms"] == 20.0);
            CHECK(event.fields["frame_id"] == 7);
        }
    CHECK(frame);
    f.state.battle = false;
    f.publish_state();
    f.tick(11);
    REQUIRE(closed.size() == 1);
    CHECK(f.traces.last().event == "end");
    CHECK(f.traces.last().fields["stage"] == "전투 가능");
}

// (앱으로서 설명) 사용자가 전투 중 입력을 멈추면 그 전투에는 자동 입력을 다시 붙이지 않는다.
TEST_CASE("stopping inputs during a battle keeps automatic battle input off for that battle") {
    EngineFixture f;
    f.hid(true, true, true);
    f.state.battle = true;
    f.state.battle_number = 1;
    f.state.battle_entered_mono = 0;
    f.publish_state();
    f.tick(1);
    REQUIRE(f.command(msg::StopInputs{}).ok);
    f.tick(20);  // 제한 시간이 지나도 사용자가 멈춘 전투에는 퇴각 입력을 내지 않는다
    for (const auto& submit : f.submits.messages) CHECK(submit.owner != msg::InputOwner::Battle);
    f.state.battle_number = 2;
    f.state.battle_entered_mono = 20;
    f.publish_state();
    f.tick(40);
    bool battle_input = false;
    for (const auto& submit : f.submits.messages) battle_input |= submit.owner == msg::InputOwner::Battle;
    CHECK(battle_input);
}

// (앱으로서 설명) UI 에 보내는 UiView 는 10Hz 로 나가고 상태 머리글·입력 실행 여부를 담는다.
TEST_CASE("ui view carries the status header and input state at ten hertz") {
    EngineFixture f;
    f.publish_state();
    f.tick(1);
    REQUIRE_FALSE(f.views.empty());
    const auto& view = f.views.last();
    CHECK(view.stage == "전투 가능");
    CHECK(view.header == "[전투 가능] | 캐릭터 1 | 위치 (10, 10) | 포만감 2500 | 맵 ");
    CHECK(view.corner_message == "저장된 이동 기록 0개");
    const auto count = f.views.size();
    f.tick(1.05);
    CHECK(f.views.size() == count);
    f.tick(1.1);
    CHECK(f.views.size() == count + 1);
}

// (앱으로서 설명) 입력 설정 저장은 검사를 통과하면 파일로 저장하고 바로 적용하며, 포만감 시퀀스도 함께 저장한다.
TEST_CASE("saving input settings validates, stores and applies them") {
    EngineFixture f;
    bus::Recorder<msg::InputSettingsView> views{f.bus};
    const json data = json::parse(R"({"priorities": {"satiety": 6}, "sequences": {"combat_mode": [{"keyboard": "t"}]}})");
    const json satiety = json::parse(R"([{"keyboard": "i"}, {"wait": 300}, {"keyboard": "i"}])");

    const auto reply = f.command(msg::SaveInputSettings{0, data, satiety});

    REQUIRE(reply.ok);
    CHECK(f.engine.input_settings().priority(common::InputKind::Satiety) == 6);
    CHECK(f.engine.input_settings().steps(common::InputKind::CombatMode) == json::parse(R"([{"keyboard": "t"}])"));
    REQUIRE(f.saves.size() == 2);
    CHECK(f.saves.messages[0].name == msg::ConfigName::SatietySequence);
    CHECK(f.saves.messages[0].data == satiety);
    CHECK(f.saves.messages[1].name == msg::ConfigName::InputSettings);
    CHECK(f.saves.messages[1].data["priorities"]["satiety"] == 6);
    REQUIRE_FALSE(views.empty());
    CHECK(views.last().settings["priorities"]["satiety"] == 6);
}

// (앱으로서 설명) 틀린 입력 설정은 거절하고 지금 설정·파일을 바꾸지 않는다.
TEST_CASE("invalid input settings are refused without changing anything") {
    EngineFixture f;

    const auto reply = f.command(msg::SaveInputSettings{0, json::parse(R"({"priorities": {"satiety": 12}})"), json()});

    CHECK_FALSE(reply.ok);
    CHECK(f.engine.input_settings().priority(common::InputKind::Satiety) == 1);
    CHECK(f.saves.empty());
}

// (앱으로서 설명) 읽은 입력 설정 파일이 틀리면 기본값으로 돌아가고 이유를 로그에 남긴다.
TEST_CASE("broken input settings file falls back to the defaults with a log line") {
    EngineFixture f;
    f.engine.input_settings().priorities[common::InputKind::Satiety] = 5;

    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::InputSettings, true, json::parse(R"({"priorities": 3})"), ""});
    f.bus.dispatch();

    CHECK(f.engine.input_settings().priority(common::InputKind::Satiety) == 1);
    CHECK(f.logged("입력 설정 읽기 실패 · 기본값 사용 · priorities 는 객체여야 합니다."));
}
