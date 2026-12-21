/*
 * [파일 개요] src/decide/decision_engine.cpp
 * (앱으로서 설명) DecisionEngine 구현. 파일은 구분선 주석(-----)으로 나뉜다:
 *   InputPort(Hunter 의 제출 통로) → 생성·구독(모든 메시지 handler 등록) → 도움 함수 → 상태·사건(StateChanged, 미룬 사건)
 *   → 영상(FrameReading) → HID(SequenceFinished) → 설정(ConfigLoaded) → 명령(UI 버튼 처리) → 주기(on_tick/advance/advance_video/update_battle_camera)
 *   → 화면 모델(UiView 발행).
 *   처음 읽을 때는 생성자(구독 목록) → on_tick → advance → advance_video → update_battle_camera 순으로 따라가면 앱 흐름이 보인다.
 * (개발지식을 위한 설명) 이벤트 구동(event-driven) + 주기(tick) 구동의 혼합. 메시지가 오면 상태만 갱신해 두고,
 *   실제 판단·입력 제출은 10ms Tick 에서 한 번에 한다. 그래서 판단이 한 곳(advance 계열)에 모이고 "한 틱에 입력 하나" 규칙을 지키기 쉽다.
 */
// 판단 계층 버스 연결부 구현입니다(decision_engine.hpp 설명 참고).
#include "decide/decision_engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>  // (언어/문법 설명) <cstdio>: std::snprintf(C 스타일 서식 문자열) 를 쓴다.

#include "common/battle_color.hpp"
#include "common/py_json.hpp"
#include "common/sequence.hpp"
#include "decide/errors.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;
using nlohmann::ordered_json;  // (언어/문법 설명) ordered_json: 키를 넣은 순서대로 유지하는 nlohmann json 변형(기본 json 은 키를 이름순 정렬).

namespace {

// owner_of 는 입력 종류의 결과 주인(SequenceFinished.owner)입니다.
// 주인은 HID 결과를 누구에게 배달할지와 전투 입력 여부(지터 끄기·자동 사냥 중 허용)를 정하므로 종류마다 한 곳에서 정한다.
msg::InputOwner owner_of(common::InputKind kind) {
    switch (kind) {
        case common::InputKind::HunterClick:
        case common::InputKind::CombatMode:
        case common::InputKind::CombatSetup:
        case common::InputKind::Satiety:
        case common::InputKind::IdleRecovery:
        case common::InputKind::PortraitBaseline:
        case common::InputKind::LeaderRevive:
        case common::InputKind::MemberRevive: return msg::InputOwner::Hunter;
        case common::InputKind::Manual:
        case common::InputKind::Reconnect: return msg::InputOwner::Manual;
        case common::InputKind::RejectionMove:
        case common::InputKind::RejectionNotice: return msg::InputOwner::Trigger;
        case common::InputKind::Battle:
        case common::InputKind::Retreat: return msg::InputOwner::Battle;
    }
    return msg::InputOwner::Manual;
}

// result_dict 는 SequenceResult 를 Python SequenceResult.to_dict() 와 같은 키 순서의 JSON 으로 바꿉니다.
// 수동 시퀀스 결과 로그와 전투 진단의 input_result 를 Python 판과 같은 모양으로 남기려고 둡니다.
// (개발지식을 위한 설명) Python 판과 로그를 글자 단위로 비교할 수 있게 키 순서를 고정한 JSON 직렬화. 결과 로그·진단 기록의 호환성 유지 목적.
ordered_json result_dict(const msg::SequenceResult& r) {
    ordered_json out;
    out["status"] = msg::status_text(r.status);
    out["steps_total"] = r.steps_total;
    out["steps_completed"] = r.steps_completed;
    out["elapsed_ms"] = r.elapsed_ms;
    out["seed"] = r.seed;
    out["error"] = r.error.empty() ? ordered_json() : ordered_json(r.error);  // (언어/문법 설명) 빈 문자열이면 JSON null, 아니면 문자열. 삼항 연산자의 두 가지가 같은 타입(ordered_json)이어야 한다.
    out["failed_step"] = r.failed_step ? ordered_json(*r.failed_step) : ordered_json();
    out["waits"] = r.waits;
    out["step_timings"] = r.step_timings;
    ordered_json reports = ordered_json::array();
    for (const auto& report : r.reports) {
        ordered_json item;
        item["accepted"] = report.accepted;
        item["channel"] = report.channel;
        item["cpu"] = report.cpu;
        item["end_ms"] = report.end_ms;
        item["pressed"] = report.pressed;
        item["start_ms"] = report.start_ms;
        item["step"] = report.step ? ordered_json(*report.step) : ordered_json();
        reports.push_back(item);
    }
    out["reports"] = reports;
    out["release_errors"] = r.release_errors;
    out["io_cpu"] = r.io_cpu ? ordered_json(*r.io_cpu) : ordered_json();
    out["queue_ms"] = r.queue_ms ? ordered_json(*r.queue_ms) : ordered_json();
    out["completed_monotonic"] = r.completed_mono ? ordered_json(*r.completed_mono) : ordered_json();
    out["ok"] = r.ok();
    return out;
}

// list_text 는 JSON 배열을 Python 리스트 str() 처럼 씁니다("[100, 100]").
// 보정 기록 완료 로그의 출발·종료 좌표를 Python 판과 같은 글자로 만든다.
std::string list_text(const json& values) {
    std::string out = "[";
    bool first = true;
    for (const auto& value : values) {
        if (!first) out += ", ";
        first = false;
        out += py_number(value);
    }
    return out + "]";
}

// kDefaultSnapshot 은 아직 상태를 받지 못했을 때 쓰는 빈 상태입니다(Python 새 CharacterState).
// 첫 StateChanged 전에도 판단·화면이 null 검사 없이 돌게, 캡처 전 상태를 하나 만들어 둔다.
std::shared_ptr<const msg::StateSnapshot> default_snapshot() {
    auto snapshot = std::make_shared<msg::StateSnapshot>();  // (언어/문법 설명) std::make_shared<T>(): 객체와 참조 카운트를 한 번에 할당하는 shared_ptr 생성 함수. shared_ptr<T> 는 shared_ptr<const T> 로 변환된다.
    snapshot->login_step = "접속 확인 중";
    return snapshot;
}

}  // namespace

// ---------------------------------------------------------------- InputPort

/*
 * (앱으로서 설명) Hunter 가 우클릭·포만감 시퀀스를 제출할 때 여기로 온다. 시퀀스를 먼저 검증하고(실패면 아무것도 안 보냄),
 *   새 id 를 받아 SubmitSequence 를 버스에 발행한다. HID adapter 가 받아 블루투스로 실행한다.
 * (언어/문법 설명) DecisionEngine::EnginePort::submit — 중첩 클래스 멤버 함수의 정의는 바깥::안쪽::함수 로 쓴다.
 *   중첩 클래스는 바깥 클래스의 private 멤버(engine_.arbiter_, engine_.bus_)에 접근할 수 있다.
 */
std::int64_t DecisionEngine::EnginePort::submit(common::InputKind kind, const json& steps, bool jitter) {
    try {
        common::validate_sequence(steps, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
    // 사냥은 가장 낮은 우선순위라 다른 입력이 있으면 받지 않는다. 엔진은 수동 칸이 비었을 때만 사냥을 진행하므로 보통 바로 제출된다.
    const auto id = engine_.request_input(kind, steps, jitter);
    if (!id) throw DecisionError("다른 시퀀스 실행 중입니다.");
    if (kind == common::InputKind::IdleRecovery)
        engine_.bus_.publish(msg::PanelLog{"20초간 활동 없음 · 정체 복구"});
    if (kind == common::InputKind::LeaderRevive)
        engine_.bus_.publish(msg::PanelLog{"본캐 사망 · 회복 시작"});
    if (kind == common::InputKind::MemberRevive)
        engine_.bus_.publish(msg::PanelLog{"일반 캐릭터 사망 · 포만감 회복"});
    return *id;
}

void DecisionEngine::EnginePort::cancel() {
    // 사냥이 낸 입력만 취소한다. 같은 순간 HID 를 쓰는 전투·수동 입력은 건드리지 않는다.
    if (const auto id = engine_.hunter_.future_id()) engine_.cancel_input(*id);
}

// ---------------------------------------------------------------- 생성·구독

/*
 * (앱으로서 설명) 생성자: 부품을 만들고, 판단 계층이 받는 모든 메시지를 버스에 등록한다. 이 목록이 곧 "판단 계층이 반응하는 사건 목록"이다.
 *   - 시스템 사건(Tick, StateChanged, FrameReading, SequenceFinished, HidStatus, ConfigLoaded, Shutdown, StopCapture)
 *   - 미룰 사건(BattleEnded, BattleRejected, RejectionNoticeSeen → deferred_ 에 쌓기만 함)
 *   - UI 명령(StartHunting, StopInputs, Corner*, SetClickOffset, ResetMapping, PreviewTarget, RunSequence, SetVideoMode, SaveBattleInputs → reply 로 감쌈)
 * (개발지식을 위한 설명) Random 이 null 이면 기본 구현(MersenneRandom)을 만든다. 테스트는 고정 난수를 넣어 결과를 재현한다.
 *   TraceSink 는 진단 기록기(BattleTraceRecorder)에 콜백 세 개(열기·기록·닫기)를 넘겨, 기록기가 버스를 모르게 한다(콜백 주입).
 * (언어/문법 설명) 멤버 초기화 목록은 헤더의 멤버 선언 순서대로 실행된다(목록에 쓴 순서가 아니라).
 *   std::move(random): shared_ptr 를 복사 대신 이동해 참조 카운트 증감을 피한다.
 *   [this](...) { ... }: this 포인터를 캡처한 람다. 엔진 객체가 버스보다 오래 살아야 하는 이유가 이것이다.
 */
DecisionEngine::DecisionEngine(bus::Bus& bus, std::shared_ptr<Random> random)
    : bus_(bus),
      random_(random ? std::move(random) : std::make_shared<MersenneRandom>()),
      port_(*this),
      snapshot_(default_snapshot()),
      hunter_(port_, *random_, input_settings_),
      trace_(TraceSink{
          [this](std::uint64_t id, int number) { bus_.publish(msg::TraceOpen{id, number}); },
          [this](std::uint64_t id, const std::string& event, json fields) {
              bus_.publish(msg::TraceEvent{id, event, std::move(fields), nullptr});
          },
          [this](std::uint64_t id) { bus_.publish(msg::TraceClose{id}); }}) {
    bus_.subscribe<msg::Tick>([this](const msg::Tick& m) { on_tick(m); });  // (언어/문법 설명) subscribe<msg::Tick>(람다): 템플릿 인자로 메시지 타입을 고르고, 그 타입이 publish 될 때 람다가 엔진 스레드에서 불린다.
    bus_.subscribe<msg::StateChanged>([this](const msg::StateChanged& m) { on_state_changed(m); });
    bus_.subscribe<msg::CharacterOrMapChanged>([this](const msg::CharacterOrMapChanged& m) { on_character_or_map_changed(m); });
    bus_.subscribe<msg::BattleEnded>([this](const msg::BattleEnded& m) { deferred_.push_back(m); });  // (개발지식을 위한 설명) 바로 처리하지 않고 deferred_ 에 쌓는다. variant 로 암시적 변환되어 들어간다.
    bus_.subscribe<msg::BattleRejected>([this](const msg::BattleRejected& m) {
        if (m.code == 14 && rejection_shuffle_branch_) return;
        if (m.code == 14) bus_.publish(msg::SaveRecentPackets{});
        deferred_.push_back(m);
    });
    bus_.subscribe<msg::RejectionNoticeSeen>([this](const msg::RejectionNoticeSeen& m) { deferred_.push_back(m); });
    bus_.subscribe<msg::ToggleShuffle>([this](const msg::ToggleShuffle&) { toggle_shuffle(); });
    bus_.subscribe<msg::ShuffleFinished>([this](const msg::ShuffleFinished& m) { finish_shuffle_tracking(m); });
    bus_.subscribe<msg::FrameReading>([this](const msg::FrameReading& m) { on_frame_reading(m); });
    bus_.subscribe<msg::FeedStatus>([this](const msg::FeedStatus& m) { on_feed_status(m); });
    bus_.subscribe<msg::SequenceFinished>([this](const msg::SequenceFinished& m) { on_sequence_finished(m); });
    bus_.subscribe<msg::ReasonFrameProcessed>(
        [this](const msg::ReasonFrameProcessed& m) { on_reason_frame_processed(m); });
    bus_.subscribe<msg::HidStatus>([this](const msg::HidStatus& m) { on_hid_status(m); });
    bus_.subscribe<msg::ConfigLoaded>([this](const msg::ConfigLoaded& m) { on_config_loaded(m); });
    bus_.subscribe<msg::TraceOpened>([this](const msg::TraceOpened& m) { log("전투 진단 저장 위치 · " + m.path); });
    bus_.subscribe<msg::TraceStats>([this](const msg::TraceStats& m) {
        // 전투 진단 기록기의 값만 'end' 기록에 쓴다(영상 기록기 video_rx 의 개수는 따로다).
        trace_.dropped = m.dropped;
    });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { on_shutdown(); });
    bus_.subscribe<msg::StopCapture>([this](const msg::StopCapture&) { on_stop_capture(); });

    /*
     * (앱으로서 설명) 이하 UI 명령 handler 는 모두 같은 모양이다: reply(요청 id, 람다). 람다가 성공하면 ok=true(+문구),
     *   DecisionError 를 던지면 그 문구가 UI 오류로 표시된다.
     * (언어/문법 설명) [&] 는 바깥 변수(m 등)를 참조로 캡처. 람다가 reply 안에서 즉시 실행되고 끝나므로 참조가 안전하다.
     *   return std::string(); 은 "성공, 별도 문구 없음".
     */
    bus_.subscribe<msg::MobileViewing>([this](const msg::MobileViewing&) { mobile_view_until_ = now_mono() + 3; });
    bus_.subscribe<msg::MobileCommand>([this](const msg::MobileCommand& m) {
        reply(m.request_id, [&]() -> std::string {
            if (closing_) throw DecisionError("앱 종료 중입니다.");
            if (shuffle_phase_ != ShufflePhase::Idle) throw DecisionError("셔플 처리 중입니다.");
            using Action = msg::MobileCommand::Action;
            if (m.action == Action::Begin) {
                if (!mobile_manual_) {
                    stop_inputs_from_ui();
                    cancel_corner();
                    hunt_manually_stopped_ = mobile_manual_ = true;
                    if (rejection_workflow_active_) {
                        if (reason_photo_ == ReasonPhoto::Requested) reason_photo_ = ReasonPhoto::DiscardResult;
                        finish_rejection_workflow("휴대폰 수동 입력 전환");
                    }
                    log("휴대폰 버튼 입력 시작 · 자동 입력 중지");
                }
            } else if (m.action == Action::HuntOn) {
                if (!hunter_.enabled) start_hunting(hunter_.min_satiety);
                mobile_manual_ = false;
            } else if (m.action == Action::HuntOff) {
                hunt_manually_stopped_ = true;
                login_hunt_pending_ = resume_hunting_after_rejection_ = false;
                hunter_.stop();
            } else if (m.action == Action::Reconnect) {
                if (reconnect_phase_ != ReconnectPhase::Idle) throw DecisionError("재접속 진행 중입니다.");
                if (rejection_workflow_active_ || arbiter_.manual_running())
                    throw DecisionError("현재 입력 처리가 끝난 뒤 실행하세요.");
                start_reconnect();
                mobile_manual_ = hunt_manually_stopped_ = login_hunt_pending_ = false;
            } else if (m.action == Action::End) {
                if (mobile_manual_) {
                    stop_inputs_from_ui();
                    mobile_manual_ = false;
                    hunt_manually_stopped_ = false;
                    login_hunt_pending_ = !snapshot_->capturing || snapshot_->connection_closed;
                    if (!login_hunt_pending_) hunter_.activate(now_mono());
                    log("휴대폰 버튼 입력 종료 · 자동 우클릭 활성화");
                }
            } else {
                run_sequence(m.steps, common::InputKind::Manual, true, !m.quiet);
            }
            return {};
        });
    });
    bus_.subscribe<msg::StartHunting>([this](const msg::StartHunting& m) {
        reply(m.request_id, [&] {
            start_hunting(m.min_satiety);
            mobile_manual_ = false;
            return std::string();
        });
    });
    bus_.subscribe<msg::StopInputs>([this](const msg::StopInputs& m) {
        reply(m.request_id, [&] {
            stop_inputs_from_ui();
            hunt_manually_stopped_ = true;
            return std::string();
        });
    });
    bus_.subscribe<msg::TestRejection14>([this](const msg::TestRejection14& m) {
        reply(m.request_id, [&] {
            if (shuffle_phase_ != ShufflePhase::Idle || closing_ || rejection_workflow_active_) throw DecisionError("거절 처리를 시작할 수 없습니다.");
            log("14번 거절 테스트 · 로컬 이벤트");
            handle_rejected(msg::BattleRejected{14, now_wall(), now_mono()});
            return std::string();
        });
    });
    bus_.subscribe<msg::FrameReceived>([this](const msg::FrameReceived& frame) {
        if (!frame.reconnect || *frame.reconnect != reconnect_id_ || reconnect_phase_ != ReconnectPhase::Photo) return;
        if (!frame.jpeg) { stop_reconnect("로그인 화면 수신 실패"); return; }
        reconnect_phase_ = ReconnectPhase::Script;
        bus_.publish(msg::ProcessReconnectFrame{reconnect_id_, frame.jpeg, reconnect_command()});
    });
    bus_.subscribe<msg::ReconnectScriptFinished>([this](const msg::ReconnectScriptFinished& m) {
        if (m.id != reconnect_id_ || reconnect_phase_ != ReconnectPhase::Script) return;
        if (!m.ok) {
            stop_reconnect("사진 저장 또는 스크립트 실패");
            return;
        }
        reconnect_phase_ = ReconnectPhase::LoginReady;
        login_at_ = now_mono() + reconnect_settings_.login_delay_seconds;
    });
    bus_.subscribe<msg::CornerBegin>([this](const msg::CornerBegin& m) {
        reply(m.request_id, [&] {
            start_corner();
            corner_message_ = corner_.message;
            return std::string();
        });
    });
    bus_.subscribe<msg::CornerFinish>([this](const msg::CornerFinish& m) {
        reply(m.request_id, [&] {
            finish_corner();
            corner_message_ = corner_.message;
            const auto& item = corner_.records.back().raw;
            const auto& player = snapshot_->player;
            return "이동 종료 · 내 ID " + py_str_int(player ? std::optional<long long>(*player) : std::nullopt) + " · " +  // (언어/문법 설명) std::optional<long long>(*player): optional<int64_t> 를 optional<long long> 으로 바꿔 넘긴다. 삼항의 두 결과 타입을 맞추기 위함.
                   list_text(item.at("start")) + " → " + list_text(item.at("end")) + " 저장 (" +
                   std::to_string(corner_.records.size()) + "개)";
        });
    });
    bus_.subscribe<msg::CornerCancel>([this](const msg::CornerCancel& m) {
        reply(m.request_id, [&] {
            cancel_corner();
            return std::string();
        });
    });
    bus_.subscribe<msg::CornerApply>([this](const msg::CornerApply& m) {
        reply(m.request_id, [&] {
            apply_corner();
            corner_message_ = "이동 기록 " + std::to_string(corner_.records.size()) + "개로 보정 적용 · 이동 미리보기로 확인하세요.";
            return std::string();
        });
    });
    bus_.subscribe<msg::CornerDeleteRecord>([this](const msg::CornerDeleteRecord& m) {
        reply(m.request_id, [&] {
            long long index = m.index;
            const long long size = static_cast<long long>(corner_.records.size());
            if (index < 0) index += size;  // (개발지식을 위한 설명) Python list.pop(-1) 처럼 음수 인덱스를 뒤에서부터 세는 동작을 흉내 낸다.
            if (index < 0 || index >= size) throw DecisionError("pop index out of range");
            corner_.records.erase(corner_.records.begin() + index);  // (언어/문법 설명) vector::erase(반복자): 그 위치 요소를 지우고 뒤 요소를 당긴다. begin() + index 로 위치를 만든다.
            save_corner_records();
            corner_message_ = "저장된 이동 기록 " + std::to_string(corner_.records.size()) + "개";
            return std::string();
        });
    });
    bus_.subscribe<msg::CornerClearRecords>([this](const msg::CornerClearRecords& m) {
        reply(m.request_id, [&] {
            cancel_corner();
            corner_.records.clear();
            save_corner_records();
            corner_message_ = "이동 기록 전체 삭제됨";
            return std::string();
        });
    });
    bus_.subscribe<msg::SetClickOffset>([this](const msg::SetClickOffset& m) {
        reply(m.request_id, [&] {
            if (!std::isfinite(m.offset)) throw DecisionError("Y 보정은 유한한 숫자여야 합니다.");  // (언어/문법 설명) std::isfinite: NaN·무한대가 아닌지 검사(<cmath>).
            set_click_offset(m.offset);
            return std::string();
        });
    });
    bus_.subscribe<msg::ResetMapping>([this](const msg::ResetMapping& m) {
        reply(m.request_id, [&] {
            reset_mapping();
            corner_message_ = corner_.message;
            return std::string();
        });
    });
    bus_.subscribe<msg::PreviewTarget>([this](const msg::PreviewTarget& m) {
        reply(m.request_id, [&] {
            preview_target(m.entity_id);
            return std::string();
        });
    });
    bus_.subscribe<msg::RunSequence>([this](const msg::RunSequence& m) {
        reply(m.request_id, [&] {
            run_sequence(m.steps, common::InputKind::Manual, true);
            return std::string();
        });
    });
    bus_.subscribe<msg::SetVideoMode>([this](const msg::SetVideoMode& m) {
        reply(m.request_id, [&] {
            if (!video_mode_known(m.mode)) throw DecisionError("'" + m.mode + "'");
            video_mode_ = m.mode;
            shot_ = m.shot;
            return std::string();
        });
    });
    bus_.subscribe<msg::SaveBattleInputs>([this](const msg::SaveBattleInputs& m) {
        reply(m.request_id, [&] {
            // (앱으로서 설명) 전투 입력 저장: 실행 형태로 검증 → 저장 adapter 에 SaveConfig(request_id 0 = 답 없음) → 메모리 설정 교체 → UI 에 새 설정 전송.
            validate_battle_inputs(m.data);
            bus_.publish(msg::SaveConfig{msg::ConfigName::BattleInputs, m.data, 0});
            battle_inputs_.data = upgrade_battle_inputs(m.data);
            bus_.publish(msg::BattleInputsView{battle_inputs_.data});
            return std::string();
        });
    });
    bus_.subscribe<msg::SaveCameraProfile>([this](const msg::SaveCameraProfile& m) {
        reply(m.request_id, [&] {
            // 이동 시간 표 한 칸 저장: 방향·순번·화살표·시간을 검사한 뒤 표에 넣고 파일·화면을 맞춘다.
            auto direction_ok = [](int value) { return value == 3 || value == 6 || value == 9 || value == 12; };
            if (!direction_ok(m.me) || !direction_ok(m.target) || m.me == m.target)
                throw DecisionError("아군·대상 방향은 서로 다른 3·6·9·12시여야 합니다.");
            if (m.order < 0 || m.order > 2) throw DecisionError("공격 순번은 첫 번째~세 번째여야 합니다.");
            if (m.h_ms < 0 || m.h_ms > kMaxPanMs || m.v_ms < 0 || m.v_ms > kMaxPanMs)
                throw DecisionError("이동 시간은 0~" + std::to_string(kMaxPanMs) + "ms 사이여야 합니다.");
            if ((m.h_ms > 0 && m.h_arrow != "left" && m.h_arrow != "right") || (m.v_ms > 0 && m.v_arrow != "up" && m.v_arrow != "down"))
                throw DecisionError("가로는 left·right, 세로는 up·down 화살표를 고르세요.");
            CameraProfile value;
            value.h_arrow = m.h_arrow;
            value.h_ms = m.h_ms;
            value.v_arrow = m.v_arrow;
            value.v_ms = m.v_ms;
            camera_profiles_.put(ProfileKey{m.me, m.target, m.order}, value);
            publish_camera_profiles(true);
            return std::string();
        });
    });
    bus_.subscribe<msg::ResetCameraProfiles>([this](const msg::ResetCameraProfiles& m) {
        reply(m.request_id, [&] {
            if (m.all) camera_profiles_.clear();
            else camera_profiles_.erase(ProfileKey{m.me, m.target, m.order});
            publish_camera_profiles(true);
            log(m.all ? "이동 시간 표 전체 초기화" : "이동 시간 표 한 칸 초기화");
            return std::string();
        });
    });
    bus_.subscribe<msg::SaveReconnectSettings>([this](const msg::SaveReconnectSettings& m) {
        reply(m.request_id, [&] {
            // 재접속 설정 저장: 검사 → 저장 → 바로 적용(다음 재접속 시각을 새 주기로) → 화면에 새 값.
            auto settings = common::ReconnectSettings::from_json(m.data);
            bus_.publish(msg::SaveConfig{msg::ConfigName::Reconnect, settings.to_json(), 0});
            apply_reconnect_settings(std::move(settings));
            return std::string();
        });
    });
    bus_.subscribe<msg::SaveInputSettings>([this](const msg::SaveInputSettings& m) {
        reply(m.request_id, [&] {
            // 입력 설정 저장: 전부 검사 → 저장 → 바로 적용 → 화면에 새 값. 하나라도 틀리면 아무것도 바꾸지 않는다.
            auto next = common::InputSettings::from_json(m.data);
            if (!m.satiety.is_null()) {
                try {
                    common::validate_sequence(m.satiety, common::kDesktopWidth, common::kDesktopHeight);
                } catch (const std::invalid_argument& error) {
                    throw DecisionError(std::string("포만감 회복: ") + error.what());
                }
                // 포만감.json 은 저장 adapter 가 바뀐 것을 감지해 다시 보내므로 사냥에는 그때 반영된다.
                bus_.publish(msg::SaveConfig{msg::ConfigName::SatietySequence, m.satiety, 0});
            }
            input_settings_ = std::move(next);
            bus_.publish(msg::SaveConfig{msg::ConfigName::InputSettings, input_settings_.to_json(), 0});
            publish_input_settings_view();
            return std::string();
        });
    });
}

void DecisionEngine::publish_input_settings_view() {
    msg::InputSettingsView view;
    view.settings = input_settings_.to_json();
    view.satiety = hunter_.satiety_file ? *hunter_.satiety_file : json();
    view.reconnect_paths = reconnect_paths();
    bus_.publish(std::move(view));
}

/*
 * (언어/문법 설명) 템플릿 멤버 함수의 정의. F&& 는 전달 참조(forwarding reference)라 어떤 람다든 받는다.
 *   템플릿이지만 이 .cpp 안에서만 쓰이므로 헤더가 아니라 여기 정의해도 된다(같은 번역 단위에서 인스턴스화됨).
 * (개발지식을 위한 설명) 예외를 메시지(CommandReply)로 바꿔 계층 경계를 넘기지 않는 "오류 경계(error boundary)".
 */
template <class F>
void DecisionEngine::reply(std::uint64_t request_id, F&& action) {
    msg::CommandReply out;
    out.request_id = request_id;
    try {
        // 성공 문구는 UI 가 로그로 남긴다(UI 가 스스로 아는 문구는 UI 가, 판단 결과에 달린 문구만 message 로 준다).
        out.message = action();
        out.ok = true;
    } catch (const std::exception& error) {  // (언어/문법 설명) const std::exception&: 모든 표준 예외의 부모로 잡는다. DecisionError 도 여기서 잡힌다. 참조로 잡아야 잘림(slicing)이 없다.
        out.ok = false;
        out.error = error.what();
    }
    bus_.publish(out);
}

// (앱으로서 설명) 판단 계층의 로그 한 줄. 저장 adapter 가 logs/application.log 에, UI 가 로그 창에 쓴다. "decide" 는 출처 표시.
void DecisionEngine::log(const std::string& text) { bus_.publish(msg::LogLine{text, "decide"}); }

// ---------------------------------------------------------------- 도움 함수

// (앱으로서 설명) 지금 스냅숏으로 전투 키(캡처 세대, 세션, 전투 번호)를 만든다. 전투가 바뀌었는지 비교하는 기준이다.
BattleKey DecisionEngine::battle_key() const {
    return BattleKey{snapshot_->capture_epoch, snapshot_->session, snapshot_->battle_number};
}

// (앱으로서 설명) 배치 문구(예: "6시 vs 3·9시")는 판단 계층이 영상 판독으로 정해 들고 있다. 다른 전투가 되면 지운다.
const std::optional<std::string>& DecisionEngine::current_pattern() {
    // 배치는 판단 계층 소유다. 전투가 끝났거나 다른 전투(진입·세션 변화)면 지운다(Python 상태가 pattern=None 으로 돌리던 시점).
    if (pattern_ && (!snapshot_->battle || !(pattern_key_ == battle_key()))) pattern_.reset();
    return pattern_;
}

std::string DecisionEngine::pattern_text() const { return pattern_ ? *pattern_ : std::string("None"); }

/*
 * (앱으로서 설명) 화면 판독 결과(FrameReading)의 미니맵 부분을 BattleCamera 가 쓰는 Observation 으로 바꾼다.
 *   stamp 는 그 프레임을 "요청한" 시각이다(입력 뒤에 요청된 프레임인지 판단하는 기준).
 */
std::optional<Observation> DecisionEngine::observation_of(const msg::FrameReading& frame) const {
    if (!frame.camera) return std::nullopt;
    Observation observation;
    observation.stamp = frame.requested_at;
    observation.center = frame.camera->center;
    for (const auto& [direction, points] : frame.camera->groups) observation.groups.push_back({direction, points});
    observation.border_center = frame.camera->border_center;
    observation.motion = frame.motion;
    return observation;
}

// ---------------------------------------------------------------- 상태·사건

/*
 * (앱으로서 설명) 상태 계층이 패킷 하나·캡처 시작/종료·연결 종료마다 보내는 새 스냅숏을 받는다.
 *   cause(무엇 때문에 바뀌었나)를 보고: 새 캡처면 거절 기록 초기화, 캡처 종료·게임 연결 종료면 보정·입력 중단,
 *   캐릭터 선택·맵 이동 패킷이면 배치 지움. 그 뒤 미룬 사건을 처리하고, 패킷이면 좌표 보정(CornerCalibration)에 관측을 넘긴다.
 * (개발지식을 위한 설명) 불변 스냅숏: 상태 계층이 만든 StateSnapshot 은 바뀌지 않으므로 shared_ptr 로 그대로 보관해도 안전하다.
 */
void DecisionEngine::on_state_changed(const msg::StateChanged& message) {
    if (!message.snapshot) return;
    const auto previous = snapshot_;  // (언어/문법 설명) const auto previous = snapshot_; shared_ptr 복사(참조 카운트 +1)로 이전 스냅숏을 비교용으로 잡아 둔다.
    snapshot_ = message.snapshot;
    if (snapshot_->dead && !previous->dead) bus_.publish(msg::PanelLog{"본캐 사망 · 수동 표시"});
    if (snapshot_->battle || snapshot_->waiting_since || previous->session != snapshot_->session ||
        previous->player != snapshot_->player || previous->capture_epoch != snapshot_->capture_epoch) {
        field_without_battle_since_.reset();
        battle_delay_reported_ = false;
    }
    if (hunter_.enabled && ((previous->checking_whisper && !snapshot_->checking_whisper) ||
                            (previous->dead && !snapshot_->dead) || previous->player != snapshot_->player))
        hunter_.request_portraits(now_mono());
    const auto& cause = snapshot_->cause;
    if (login_started_ && (!snapshot_->capturing || snapshot_->connection_closed ||
        previous->session != snapshot_->session || snapshot_->login_step == "캐릭터 선택 화면" ||
        snapshot_->login_step == "2차 로그인 화면")) finish_login_session();
    if (!closing_ && !login_started_ && cause.source == msg::StateCause::Source::Packet &&
        cause.unix_s > 0 && snapshot_->capturing &&
        !snapshot_->connection_closed && snapshot_->login_step == "현재 접속 중" &&
        snapshot_->session && snapshot_->player && snapshot_->field_confirmed) {
        login_started_ = cause.unix_s;
        reconnect_due_ = now_mono() + reconnect_settings_.interval_seconds;
        login_hunt_pending_ = true;
        hunter_.reset_portrait_setup();
        hunter_.last_clicked_type.reset();
        log("게임 접속 · 전투 집계 시작");
    }
    if (cause.source == msg::StateCause::Source::Capture) {
        if (snapshot_->capturing && snapshot_->capture_epoch != previous->capture_epoch) {
            // 새 캡처: 이전 캡처의 전투 불가 기록을 잇지 않는다(Python start_capture).
            rejection_recording_.reset();
        } else if (!snapshot_->capturing && previous->capturing) {
            cancel_corner();
            stop_inputs_from_ui();
            log("캡처 종료");
        }
    } else if (cause.source == msg::StateCause::Source::Connection && snapshot_->connection_closed) {
        if (!previous->connection_closed) bus_.publish(msg::SaveRecentPackets{});
        if (reconnect_phase_ == ReconnectPhase::Idle) stop_inputs_from_ui();
        cancel_corner();
        log("게임 TCP 연결 종료");
    } else if (cause.source == msg::StateCause::Source::Packet && cause.direction == msg::Direction::S2C &&
               (cause.kind == "character_selection_candidate" || cause.kind == "map_transition_candidate")) {
        // 캐릭터 선택·맵 이동은 상태가 배치를 지우던 시점이다.
        pattern_.reset();
    }
    flush_deferred();
    if (cause.source == msg::StateCause::Source::Packet) {
        CornerObservation observation{cause.direction, cause.kind, cause.unix_s, cause.dst};
        corner_.observe(observation, *snapshot_, now_wall());
    }
}

void DecisionEngine::on_character_or_map_changed(const msg::CharacterOrMapChanged&) {
    // 캐릭터·맵이 바뀌면 출발 좌표가 무의미하므로 진행 중인 보정 기록만 취소한다.
    if (corner_.active()) {
        corner_.cancel();
        log("캐릭터/맵 변경으로 현재 기록만 취소 · 기존 기록 유지");
    }
}

/*
 * (앱으로서 설명) 미뤄 둔 사건을 "거절 14 → 0x30DE 거절 공지 → 전투 종료" 순서로 처리한다(Python 판 순서).
 * (언어/문법 설명) auto events = std::move(deferred_); 로 목록을 통째로 넘겨받는다. 처리 중 새 사건이 deferred_ 에 쌓여도 섞이지 않게 한다.
 *   이동 후의 객체 상태는 "유효하지만 미정"이라 clear() 로 확실히 비운다.
 *   std::get_if<T>(&variant): 지금 담긴 타입이 T 면 그 포인터, 아니면 nullptr. if 의 초기화문에서 선언과 검사를 함께 한다.
 */
void DecisionEngine::flush_deferred() {
    if (shuffle_phase_ != ShufflePhase::Idle || deferred_.empty()) return;
    auto events = std::move(deferred_);
    deferred_.clear();
    // Python apply_record 순서: 거절 14 → 0x30DE 기록 → 종료 판정.
    for (const auto& event : events)
        if (auto* m = std::get_if<msg::BattleRejected>(&event)) handle_rejected(*m);
    for (const auto& event : events)
        if (auto* m = std::get_if<msg::RejectionNoticeSeen>(&event)) handle_rejection_notice(*m);
    for (const auto& event : events)
        if (auto* m = std::get_if<msg::BattleEnded>(&event)) handle_battle_ended(*m);
}

/*
 * (앱으로서 설명) 서버가 전투 거절 코드 14 를 보냈을 때
 *   자동 입력 중단 → 1초 뒤 커서를 (1400, 200)으로 치움 → 증거 화면 → 사진 후처리 → 공지 입력을
 *   순서대로 끝내고 이전 자동 우클릭 상태를 복원한다.
 * (개발지식을 위한 설명) 저장·외부 프로세스는 별도 스레드에서 동기로 마친 뒤 ReasonFrameProcessed 로 다음 단계를 알린다.
 */
void DecisionEngine::handle_rejected(const msg::BattleRejected& message) {
    // 한 거절 작업이 끝날 때까지 중복 14 이벤트는 합친다. 사진은 안내창이 표시된 1초 뒤 요청한다.
    bus_.publish(msg::RejectionAlarm{"전투 거절 " + std::to_string(message.code)});
    if (message.code == 14 && mobile_manual_) bus_.publish(msg::PanelLog{"14번 공지 · 수동 모드"});
    if (mobile_manual_) { log("전투 거절 " + std::to_string(message.code) + " · 휴대폰 수동 입력 중"); return; }
    if (message.code != 14) return;
    stop_reconnect("거절 14");
    if (rejection_workflow_active_) return;
    rejection_workflow_active_ = true;
    bus_.publish(msg::PanelLog{"14번 공지 수신"});
    reason_frame_deadlines_.push_back(message.captured_mono + 1.0);
    rejection_paused_ = true;
    resume_hunting_after_rejection_ = hunter_.enabled;
    rejection_min_satiety_ = hunter_.min_satiety;
    stop_inputs();
    log("전투 거절 14 · 입력 중단 · 1초 뒤 커서를 (1400, 200)으로 이동하고 사진과 공지 처리를 시작합니다.");
}

void DecisionEngine::on_reason_frame_processed(const msg::ReasonFrameProcessed& result) {
    const auto photo = reason_photo_;
    reason_photo_ = ReasonPhoto::Idle;
    if (photo == ReasonPhoto::DiscardResult) return;
    if (!rejection_workflow_active_ || !rejection_paused_) return;
    if (!result.ok) {
        finish_rejection_workflow("전투 거절 14 처리 실패 · " + result.error);
        return;
    }
    if (result.start_shuffle) {
        rejection_recording_ = result.recording_id;
        rejection_record_until_ = now_mono() + kRejectionRecordSeconds;
        VideoInput recording;
        recording.recording = rejection_recording_;
        recording.record_until = rejection_record_until_;
        if (auto policy = video_.update(recording)) bus_.publish(*policy);
        log("14번 공지 · 20 FPS로 18초 저장 · logs/video_rx/rejection_" +
            std::to_string(result.recording_id));
        rejection_shuffle_branch_ = true;
        if (shuffle_phase_ == ShufflePhase::Idle) start_shuffle();
        return;
    }
    if (!result.error.empty()) log("전투 거절 14 사진 후처리 경고 · " + result.error);
    log("전투 거절 14 사진·후처리·공지글 준비 완료 · 게임 공지 준비");
    // 저장 adapter 가 사진 저장, 사진 후처리, 카페 공지글 스크립트를 순서대로 마친 뒤 이 메시지를 보낸다.
    rejection_postprocess_ready_ = true;
}

void DecisionEngine::advance_rejection_workflow() {
    if (!rejection_workflow_active_) return;
    // stop_inputs()가 취소한 입력과 다른 수동 입력의 완료를 거둔 뒤 내부 시퀀스를 단독 실행한다.
    if (hunter_.has_future() || arbiter_.manual_running()) return;

    if (rejection_capture_move_due_ && !rejection_capture_move_id_ && reason_photo_ == ReasonPhoto::Idle) {
        try {
            // 이동 완료 뒤 100ms까지 같은 시퀀스에서 기다려, 원격 화면에 커서 위치가 반영된 다음 사진을 요청한다.
            const json steps = input_settings_.steps(common::InputKind::RejectionMove);
            RunConditions conditions;
            conditions.closing = closing_;
            conditions.rejection_paused = false;  // 이 내부 커서 이동만 거절 정지 상태에서 허용한다.
            conditions.corner_active = corner_.active();
            conditions.hunter_enabled = false;
            conditions.ble = ble_;
            conditions.world_battle = snapshot_->battle;
            const bool jitter = arbiter_.check_run(conditions, steps, false);
            const auto id = request_input(common::InputKind::RejectionMove, steps, jitter);
            if (!id) throw DecisionError("다른 시퀀스 실행 중입니다.");
            rejection_capture_move_id_ = *id;
            rejection_capture_move_due_ = false;
            log("전투 거절 14 사진 촬영 전 커서 이동 시작");
        } catch (const std::exception& error) {
            finish_rejection_workflow(std::string("사진 촬영 전 커서 이동 준비 실패 · ") + error.what());
        }
        return;
    }

    if (rejection_notification_id_) return;
    if (!rejection_postprocess_ready_) return;
    rejection_postprocess_ready_ = false;

    try {
        const json steps = notification_sequence();
        RunConditions conditions;
        conditions.closing = closing_;
        conditions.rejection_paused = false;  // 이 내부 공지만 거절 정지 상태에서 허용한다.
        conditions.corner_active = corner_.active();
        conditions.hunter_enabled = false;
        conditions.ble = ble_;
        conditions.world_battle = snapshot_->battle;
        const bool jitter = arbiter_.check_run(conditions, steps, false);
        const auto id = request_input(common::InputKind::RejectionNotice, steps, jitter);
        if (!id) throw DecisionError("다른 시퀀스 실행 중입니다.");
        rejection_notification_id_ = *id;
        log("14번 공지 시퀀스 실행 시작");
    } catch (const std::exception& error) {
        finish_rejection_workflow(std::string("공지 시퀀스 준비 실패 · ") + error.what());
    }
}

void DecisionEngine::finish_rejection_workflow(const std::string& result) {
    const bool resume = resume_hunting_after_rejection_;
    rejection_shuffle_branch_ = false;
    rejection_workflow_active_ = false;
    rejection_capture_move_due_ = false;
    rejection_postprocess_ready_ = false;
    rejection_capture_move_id_.reset();
    rejection_notification_id_.reset();
    reason_frame_deadlines_.clear();
    rejection_paused_ = false;
    resume_hunting_after_rejection_ = false;
    bus_.publish(msg::AcknowledgeRejection{});
    if (resume && !closing_) {
        hunter_.min_satiety = rejection_min_satiety_;
        // 공지 처리 후 같은 캐릭터의 생존 기준을 유지한다.
        hunter_.enabled = true;
        hunter_.request_portraits(now_mono());
        log(result + " · 자동 우클릭 재활성화");
    } else {
        log(result);
    }
}

// 0x30DE는 알림과 로그만 남긴다.
void DecisionEngine::handle_rejection_notice(const msg::RejectionNoticeSeen& message) {
    bus_.publish(msg::RejectionAlarm{"0x30DE 전투 거부(" + std::to_string(message.first) + "," + std::to_string(message.second) + ")"});
    log("0x30DE [전투 거부(" + std::to_string(message.first) + "," + std::to_string(message.second) + ")]");

}

// (앱으로서 설명) 전투 종료 판정 로그를 남기고, 지금 진단 기록 중인 전투면 trace.jsonl 에 battle_end_packet 을 기록한다.
void DecisionEngine::handle_battle_ended(const msg::BattleEnded& message) {
    if (hunter_.enabled) {
        hunter_.request_portraits(now_mono());
        hunter_.field_coordinates_after = message.packet_time;
    }
    char opcode[16] = "";  // (언어/문법 설명) char 배열을 snprintf 로 채우는 C 스타일 서식. sizeof opcode 는 배열 크기(16)로, 넘침을 막는다. %04X 는 4자리 대문자 16진수.
    if (message.opcode) std::snprintf(opcode, sizeof opcode, "0x%04X", *message.opcode);
    const std::string evidence = message.opcode ? std::string(opcode) : message.source;
    const std::string detail =
        message.field_entity ? "일반 필드 몬스터 " + hex4(*message.field_entity) : std::string("종료 패킷");
    log("전투 종료 판정 · " + detail + " · " + evidence);
    const BattleKey key{snapshot_->capture_epoch, snapshot_->session, message.battle_number};
    if (pending_battle_ == key && battle_handled_ != key) {
        pending_battle_.reset();
        bus_.publish(msg::BattleCounted{pending_battle_normal_, message.packet_time});
        if (login_started_) {
            if (pending_battle_normal_) ++normal_battles_;
            else ++abnormal_battles_;
            log(std::string(pending_battle_normal_ ? "정상 전투 +1" : "비정상 전투 +1") +
                " · 접속 누적 정상 " + std::to_string(normal_battles_) +
                "회, 비정상 " + std::to_string(abnormal_battles_) + "회");
        }
    }
    if (trace_.active() && trace_.key && *trace_.key == key) {
        json fields{{"packet_time", message.packet_time},
                    {"source", message.source},
                    {"opcode", message.opcode ? json(std::string(opcode)) : json()}};
        if (message.field_entity) fields["field_entity"] = *message.field_entity;
        trace_.record("battle_end_packet", fields);
    }
}

// ---------------------------------------------------------------- 영상

/*
 * (앱으로서 설명) 화면 판독 결과를 받는다. 지금 영상 요청 조건(policy_id)과 다르거나 오래된 연결의 것이면 버린다(세대 번호로 늦은 결과 버리기).
 *   전투 판독 모드면 최근 8개까지 pending_frames_ 에 모아 두었다가 다음 Tick 의 advance_video 에서 순서대로 반영한다.
 */
void DecisionEngine::on_frame_reading(const msg::FrameReading& reading) {
    // 지금 요청 조건이 아닌 프레임, 끝난 연결의 프레임, 판독을 건너뛴 프레임은 쓰지 않는다
    // (Python 은 요청·연결이 바뀐 프레임을 latest 로 두지 않았다).
    if (reading.policy_id != video_.current().policy_id || !reading.analyzed) return;
    if (reading.connection < feed_connection_) return;
    if (reading.portraits && video_.current().mode == msg::ReadingMode::Portraits &&
        hunter_.awaiting_portraits(reading.requested_at)) hunter_.portraits = reading.portraits;
    latest_ = reading;
    // Python FrameInterpretation 은 판독 결과마다 상태 문구를 그 프레임의 detail 로 바꿨다(진단의 connection·feed_status 값).
    feed_status_ = reading.detail;
    if (video_.current().mode != msg::ReadingMode::None) {
        pending_frames_.push_back(reading);
        // 판단 주기 사이 전투 판독을 최근 8개까지 모아 둔다(10 FPS 에서 약 0.8초분, Python deque(maxlen=8)).
        while (pending_frames_.size() > 8) pending_frames_.pop_front();  // (언어/문법 설명) deque 를 크기 상한 링 버퍼처럼 쓴다: 8개를 넘으면 가장 오래된 것(앞)을 버린다.
    }
}

// (앱으로서 설명) 노트북 화면 송신기 연결 상태 변화. 연결이 끊기면 지난 판독 결과를 버려 오래된 화면으로 판단하지 않게 한다.
void DecisionEngine::on_feed_status(const msg::FeedStatus& status) {
    if (status.connection < feed_connection_) return;
    feed_connected_ = status.connected;
    if (!feed_connected_) {
        if (shuffle_phase_ == ShufflePhase::Stopping) end_shuffle("셔플 중지");
        else if (shuffle_phase_ == ShufflePhase::Tracking || shuffle_phase_ == ShufflePhase::Draining)
            fail_shuffle("노트북 화면 연결 끊김");
    }
    feed_status_ = status.text;
    feed_connection_ = std::max(feed_connection_, status.connection);
    // 연결이 끊기면 오래된 화면으로 판단을 계속하지 않게 이전 결과를 버린다.
    if (!status.connected) {
        latest_.reset();
        pending_frames_.clear();
    }
}

// ---------------------------------------------------------------- HID

/*
 * (앱으로서 설명) HID 가 시퀀스 실행을 끝냈다는 알림. 같은 id 를 가진 주인에게 결과를 배달한다:
 *   InputArbiter(수동/전투 manual 칸), Hunter(사냥 제출), BattleCamera(지금 전투 입력). id 가 안 맞는 쪽은 무시한다.
 *   전투 입력이면 진단 기록(trace.jsonl)에 input_result 를 남긴다.
 * (개발지식을 위한 설명) 요청-응답 짝짓기(correlation id). 결과는 여기서 바로 처리하지 않고 저장만 하고, 다음 Tick 에 각 부품이 거둔다.
 * (언어/문법 설명) if (auto it = ...; cond) 는 C++17 의 if 초기화문: it 의 범위가 if 블록 안으로 제한된다.
 */
void DecisionEngine::on_sequence_finished(const msg::SequenceFinished& finished) {
    if (arbiter_.active && arbiter_.active->id == finished.id) {
        // HID 가 비었다. 앞 입력의 취소를 기다리던 선점 입력이 있으면 바로 이어서 낸다(오래 기다렸으면 버린다).
        arbiter_.active.reset();
        idle_cancel_id_.reset();
        if (arbiter_.pending) {
            if (now_mono() - arbiter_.pending->queued_at > kPendingInputMaxSeconds) {
                drop_pending("선점 입력 대기 시간 초과");
            } else {
                const PendingInput next = *arbiter_.pending;
                arbiter_.pending.reset();
                submit_input(next);
            }
        }
    }
    arbiter_.deliver(finished.id, finished.result);
    if (shuffle_phase_ == ShufflePhase::Result && finished.id == shuffle_input_id_) {
        shuffle_input_id_ = 0;
        if (finished.result.ok() || shuffle_cancelled_) {
            end_shuffle(finished.result.ok() ? "셔플 결과 시퀀스 완료" : "셔플 결과 시퀀스 중지");
        } else {
            fail_shuffle("결과 시퀀스 실패 · " + std::string(msg::status_text(finished.result.status)));
        }
    }
    hunter_.deliver(finished.id, finished.result);
    if (finished.id == reconnect_id_ &&
        (reconnect_phase_ == ReconnectPhase::Logout || reconnect_phase_ == ReconnectPhase::Login)) {
        if (!finished.result.ok()) stop_reconnect("시퀀스 실패");
        else if (reconnect_phase_ == ReconnectPhase::Logout) {
            // 로그인 화면이 다 그려질 때까지 설정한 만큼 기다린 뒤 사진을 찍는다(advance_reconnect).
            reconnect_phase_ = ReconnectPhase::PhotoWait;
            photo_at_ = now_mono() + reconnect_settings_.photo_delay_seconds;
        } else {
            reconnect_phase_ = ReconnectPhase::Idle;
            reconnect_due_ = now_mono() + reconnect_settings_.interval_seconds;
            login_hunt_pending_ = true;
            log("재접속 시퀀스 2 완료 · 필드 확인 대기");
        }
    }
    if (rejection_capture_move_id_ && finished.id == *rejection_capture_move_id_) {
        rejection_capture_move_id_.reset();
        if (finished.result.ok()) {
            log("전투 거절 14 사진 촬영 전 커서 위치 확인 완료 · 사진 요청");
            reason_photo_ = ReasonPhoto::Requested;
            bus_.publish(msg::RequestReasonFrame{});
        } else {
            const std::string error = finished.result.error.empty()
                                          ? std::string(msg::status_text(finished.result.status))
                                          : finished.result.error;
            finish_rejection_workflow("사진 촬영 전 커서 이동 실패 · " + error);
        }
    }
    if (rejection_notification_id_ && finished.id == *rejection_notification_id_) {
        const std::string label = "전투 거절 14 공지";
        const std::string result = finished.result.ok()
                                       ? label + " 완료"
                                       : label + " 실패 · " +
                                             (finished.result.error.empty() ? std::string(msg::status_text(finished.result.status))
                                                                            : finished.result.error);
        finish_rejection_workflow(result);
    }
    std::optional<BattleSubmission> submission;
    if (auto it = battle_submissions_.find(finished.id); it != battle_submissions_.end()) {
        submission = it->second;
        battle_submissions_.erase(it);
    }
    const bool plan_input = battle_camera_ && battle_camera_->input_id() == finished.id;
    if (!submission && !plan_input) return;
    double completed_at = now_mono();
    // 실행기가 알려 준 완료 시각이 지금보다 앞이고 60초 이내일 때만 믿는다(시계 기준이 다르면 버린다).
    const auto& submitted = finished.result.completed_mono;
    if (submitted && *submitted != 0 && 0 <= completed_at - *submitted && completed_at - *submitted < 60)
        completed_at = *submitted;
    // 이미 다음 입력으로 바뀌었으면 늦게 끝난 이전 입력의 시각으로 덮어쓰지 않는다(Python plan.future is future).
    if (plan_input) {
        battle_camera_->deliver(finished.id, finished.result);
        battle_camera_->input_finished_at = completed_at;
    }
    if (submission && submission->trace_id)
        trace_.record_to(*submission->trace_id, "input_result",
                         json{{"input_id", submission->input_id},
                              {"completed_at", completed_at},
                              {"result", json::parse(result_dict(finished.result).dump())}});  // (언어/문법 설명) ordered_json → 문자열 → json 으로 다시 파싱해 타입을 바꾼다(두 json 타입은 직접 대입되지 않는다).
}

// (앱으로서 설명) HID adapter 가 0.5초마다 보내는 블루투스 상태(서비스 실행·키보드/마우스 구독·HID 전용 CPU)를 저장해 둔다.
void DecisionEngine::on_hid_status(const msg::HidStatus& status) {
    ble_.running = status.running;
    ble_.keyboard = status.keyboard;
    ble_.absolute_mouse = status.absolute_mouse;
    ble_io_cpu_ = status.io_cpu;
}

// ---------------------------------------------------------------- 설정

/*
 * (앱으로서 설명) 저장 adapter 가 읽어 준 설정 파일을 반영한다. 읽기 실패·형식 오류여도 앱은 기본값으로 계속 돈다(로그만 남김).
 *   Mapping(좌표 보정 결과), CornerRecords(보정용 이동 기록), BattleInputs(전투 입력), SatietySequence(포만감.json 시퀀스).
 *   SequenceButtons 는 UI 만 쓰므로 무시한다.
 * (언어/문법 설명) case 안에서 지역 변수를 선언하려면 { } 블록으로 감싸야 한다(점프가 초기화를 건너뛰지 않게).
 */
void DecisionEngine::on_config_loaded(const msg::ConfigLoaded& config) {
    switch (config.name) {
        case msg::ConfigName::Mapping: {
            if (!config.error.empty()) {
                log("좌표 설정 읽기 실패: " + config.error);
            } else if (config.exists && !config.data.is_null()) {
                try {
                    mapping_ = ScreenMapping::from_json(config.data);
                } catch (const std::exception& error) {
                    log(std::string("좌표 설정 읽기 실패: ") + error.what());
                }
            }
            // 레터박스 게임 영역이 아닌 옛 전체 화면 보정은 좌표가 어긋나므로 버리고 우클릭 Y 보정값만 이어받는다.
            if (mapping_.viewport != kGameViewport) {
                ScreenMapping fresh;
                fresh.y_offset = mapping_.y_offset;
                mapping_ = fresh;
                log("기존 보정을 해제했습니다. 레터박스 영역 (240,0)~(1680,1080) 기준으로 다시 보정하세요.");
            }
            break;
        }
        case msg::ConfigName::CornerRecords: {
            if (!config.error.empty()) {
                log("이동 기록 읽기 실패: " + config.error);
            } else if (config.exists) {
                try {
                    corner_.load(config.data);
                } catch (const std::exception& error) {
                    log(std::string("이동 기록 읽기 실패: ") + error.what());
                }
            }
            corner_message_ = "저장된 이동 기록 " + std::to_string(corner_.records.size()) + "개";
            break;
        }
        case msg::ConfigName::BattleInputs: {
            if (!config.error.empty()) {
                log("전투 입력 설정 읽기 실패 · 기본값 사용 · " + config.error);
            } else if (config.exists) {
                try {
                    validate_battle_inputs(config.data);
                    battle_inputs_.data = upgrade_battle_inputs(config.data);
                } catch (const std::exception& error) {
                    log(std::string("전투 입력 설정 읽기 실패 · 기본값 사용 · ") + error.what());
                }
            }
            bus_.publish(msg::BattleInputsView{battle_inputs_.data});
            break;
        }
        case msg::ConfigName::SatietySequence: {
            if (config.exists && config.error.empty()) {
                hunter_.satiety_file = config.data;
            } else {
                hunter_.satiety_file.reset();
                hunter_.satiety_error =
                    config.error.empty() ? "[Errno 2] No such file or directory: '포만감.json'" : config.error;
            }
            publish_input_settings_view();
            break;
        }
        case msg::ConfigName::Reconnect: {
            // 파일이 없으면 꺼진 기본값(예전처럼 재접속하지 않음), 틀리면 꺼 두고 이유를 남긴다.
            common::ReconnectSettings settings;
            if (!config.error.empty()) {
                log("재접속 설정 읽기 실패 · 재접속 꺼짐 · " + config.error);
            } else if (config.exists) {
                try {
                    settings = common::ReconnectSettings::from_json(config.data);
                } catch (const std::exception& error) {
                    log(std::string("재접속 설정 읽기 실패 · 재접속 꺼짐 · ") + error.what());
                }
            }
            apply_reconnect_settings(std::move(settings));
            break;
        }
        case msg::ConfigName::InputSettings: {
            // 파일이 없으면 기본값(예전 코드와 같은 동작), 틀리면 기본값으로 돌아가고 이유를 남긴다.
            input_settings_ = common::InputSettings::defaults();
            if (!config.error.empty()) {
                log("입력 설정 읽기 실패 · 기본값 사용 · " + config.error);
            } else if (config.exists) {
                try {
                    input_settings_ = common::InputSettings::from_json(config.data);
                } catch (const std::exception& error) {
                    log(std::string("입력 설정 읽기 실패 · 기본값 사용 · ") + error.what());
                }
            }
            publish_input_settings_view();
            break;
        }
        case msg::ConfigName::CameraProfiles: {
            // 파일이 없거나 깨졌으면 빈 표로 시작한다(첫 전투부터 다시 배운다). 칸 단위 오류는 from_json 이 건너뛴다.
            camera_profiles_ = CameraProfiles{};
            if (!config.error.empty()) log("이동 시간 표 읽기 실패 · 빈 표로 시작 · " + config.error);
            else if (config.exists) camera_profiles_ = CameraProfiles::from_json(config.data);
            publish_camera_profiles(false);
            break;
        }
        case msg::ConfigName::SequenceButtons:
        case msg::ConfigName::MobileSlots: break;
    }
}

// (앱으로서 설명) 저장은 직접 파일을 쓰지 않고 SaveConfig 메시지로 저장 adapter 에 맡긴다(판단 계층은 파일 I/O 금지 규칙). 마지막 0 은 답 필요 없음.
void DecisionEngine::save_mapping() {
    bus_.publish(msg::SaveConfig{msg::ConfigName::Mapping, json::parse(mapping_.to_json().dump()), 0});
}

void DecisionEngine::save_corner_records() {
    bus_.publish(msg::SaveConfig{msg::ConfigName::CornerRecords, corner_.records_json(), 0});
}

// ---------------------------------------------------------------- 명령

/*
 * (앱으로서 설명) UI 의 "자동 우클릭 켜기". 캡처 중·보정 안 하는 중·BLE 마우스 연결·좌표 보정 완료·수동 시퀀스 없음을 확인한 뒤
 *   Hunter 를 켠다. 거절 14 로 멈춘 상태였다면 여기서 풀고 상태 계층에 AcknowledgeRejection 을 보낸다.
 */
void DecisionEngine::start_hunting(int min_satiety) {
    if (shuffle_phase_ != ShufflePhase::Idle) throw DecisionError("셔플 처리 중입니다.");
    if (reconnect_phase_ != ReconnectPhase::Idle) throw DecisionError("재접속 진행 중입니다.");
    if (rejection_workflow_active_) throw DecisionError("전투 거절 14 사진·공지 처리가 끝날 때까지 기다리세요.");
    if (closing_ || !snapshot_->capturing) throw DecisionError("캡처를 먼저 시작하세요.");
    if (corner_.active()) throw DecisionError("좌상단 보정을 완료하거나 취소하세요.");
    if (!ble_.absolute_mouse) throw DecisionError("노트북에서 BLE 절대 마우스 연결을 완료하세요.");
    if (!mapping_.x_coeff) throw DecisionError("좌표 보정을 먼저 완료하세요.");
    if (arbiter_.manual_running()) throw DecisionError("시퀀스 실행 중입니다.");
    if (min_satiety < 0) throw DecisionError("포만감은 0 이상입니다.");
    // 예전 설정과의 호환을 위해 남은 거절 정지 상태는 사용자가 직접 켤 때도 해제할 수 있다.
    if (rejection_paused_) {
        rejection_paused_ = false;
        bus_.publish(msg::AcknowledgeRejection{});
    }
    hunter_.min_satiety = min_satiety;
    hunt_manually_stopped_ = false;
    login_hunt_pending_ = false;
    hunter_.activate(now_mono());
    hunting_reason_ = hunter_.reason;
}

/*
 * (앱으로서 설명) 모든 자동 입력을 멈춘다(Hunter 끔 + 실행 중 시퀀스 취소는 hunter_.stop 이 처리).
 *   전투 중이었다면 그 전투를 battle_handled_ 로 표시해 같은 전투에 자동 전투 입력이 다시 붙지 않게 한다.
 */
void DecisionEngine::stop_inputs() {
    // 전투 중에 멈추면 그 전투를 처리 완료로 표시해 사용자가 멈춘 전투에 자동 입력이 다시 붙지 않게 한다.
    if (snapshot_->battle) {
        battle_handled_ = battle_key();
        trace_.record("stop_inputs", json{{"battle_number", snapshot_->battle_number}});
    }
    hunter_.stop();
    // 입력 중단은 누가 낸 입력이든 멈춘다(사냥 취소는 사냥 입력만 끊으므로 나머지를 따로 취소한다).
    cancel_all_inputs();
}

void DecisionEngine::stop_inputs_from_ui() {
    resume_hunting_after_rejection_ = false;
    stop_shuffle();
    stop_reconnect("입력 중단");

    stop_inputs();
    hunting_reason_ = "입력 중단";
}

void DecisionEngine::cancel_corner() {
    corner_.cancel();
    corner_message_ = corner_.message;
}

// (앱으로서 설명) 사용자가 캡처를 멈추면 낡은 좌표로 클릭하지 않도록 보정·입력을 멈춘다.
void DecisionEngine::on_stop_capture() {
    // 캡처가 멈추면 이후 자동 입력은 낡은 좌표를 쓰게 되므로 보정 기록과 입력부터 멈춘다(응답은 캡처 adapter 가 한다).
    cancel_corner();
    stop_inputs_from_ui();
}

// (앱으로서 설명) 앱 종료(창 닫기·시그널): closing_ 을 세워 이후 모든 명령을 거부하고, 입력을 멈추고 진단 기록을 닫는다.
void DecisionEngine::on_shutdown() {
    finish_login_session();
    closing_ = true;
    cancel_corner();
    stop_inputs_from_ui();
    trace_.end("앱 종료");
}

void DecisionEngine::finish_login_session() {
    if (!login_started_) return;
    bus_.publish(msg::HuntingSessionEnded{*login_started_, now_wall(), normal_battles_, abnormal_battles_});
    login_started_.reset();
    normal_battles_ = abnormal_battles_ = 0;
    pending_battle_.reset();
    login_hunt_pending_ = false;
}

/*
 * (앱으로서 설명) 좌표 보정(좌상단 보정) 흐름: start_corner(기록 시작, 지금 캐릭터 게임 좌표 저장) → 사용자가 화면 (240,0) 을 직접 우클릭해 이동
 *   → finish_corner(도착 좌표 저장) 를 여러 번 → apply_corner(기록들로 ScreenMapping 계산·저장). 자세한 수학은 corner_calibration.cpp.
 */
void DecisionEngine::start_corner() {
    if (shuffle_phase_ != ShufflePhase::Idle) throw DecisionError("셔플 처리 중입니다.");
    if (!snapshot_->capturing) throw DecisionError("실시간 캡처를 먼저 시작하세요.");
    if (arbiter_.manual_running()) throw DecisionError("시퀀스를 먼저 중단하세요.");
    const auto* own = snapshot_->own();
    if (!own || !own->x) throw DecisionError("캐릭터 좌표를 먼저 수신하세요.");
    stop_inputs();
    corner_.begin(*snapshot_, now_wall());
}

void DecisionEngine::finish_corner() {
    if (!snapshot_->capturing) throw DecisionError("캡처가 중지되어 있습니다.");
    corner_.finish(*snapshot_, now_wall());
    save_corner_records();
}

void DecisionEngine::apply_corner() {
    if (shuffle_phase_ != ShufflePhase::Idle) throw DecisionError("셔플 처리 중입니다.");
    stop_inputs();
    corner_.apply(mapping_);
    save_mapping();
}

void DecisionEngine::set_click_offset(double offset) {
    if (shuffle_phase_ != ShufflePhase::Idle) throw DecisionError("셔플 처리 중입니다.");
    stop_inputs();
    mapping_.y_offset = offset;
    save_mapping();
}

void DecisionEngine::reset_mapping() {
    if (shuffle_phase_ != ShufflePhase::Idle) throw DecisionError("셔플 처리 중입니다.");
    corner_.cancel();
    stop_inputs();
    mapping_ = ScreenMapping{};
    bus_.publish(msg::SaveConfig{msg::ConfigName::Mapping, json(), 0});
}

// (앱으로서 설명) 객체 목록에서 고른 몬스터 위치로 마우스만 옮겨 보는 "이동 미리보기". 보정이 맞는지 눈으로 확인하는 용도다.
void DecisionEngine::preview_target(std::uint16_t ident) {
    const auto* own = snapshot_->own();
    const auto* entity = snapshot_->find(ident);
    if (!own || !own->x || !own->y)
        throw DecisionError(
            "내 객체 ID " +
            py_str_int(snapshot_->player ? std::optional<long long>(*snapshot_->player) : std::nullopt) +
            "의 좌표가 없습니다.");
    if (!entity || !entity->x || !entity->y) throw DecisionError("선택 객체가 제거되었거나 현재 좌표가 없습니다.");
    const auto xy = mapping_.project(*own->x, *own->y, *entity->x, *entity->y);
    const double seen = entity->seen;
    run_sequence(json::array({json{{"goto", {{"x", xy.x}, {"y", xy.y}}}}}), common::InputKind::Manual);
    log("객체 " + hex4(ident) + " 이동 → (" + std::to_string(xy.x) + "," + std::to_string(xy.y) + ") · 좌표 수신 " +
        py_fixed(std::max(0.0, now_wall() - seen), 1) + "초 전");
}

/*
 * (앱으로서 설명) 수동 시퀀스(battle=false)나 전투 입력(battle=true)을 HID 에 제출하는 유일한 경로.
 *   InputArbiter::check_run 으로 지금 실행해도 되는지·시퀀스가 유효한지 확인 → 새 id → SubmitSequence 발행 → manual 칸 차지.
 * (개발지식을 위한 설명) 단일 진입점(single entry point): 입력 제출 조건 검사를 한 곳에 모아 우회 경로가 생기지 않게 한다.
 */
std::int64_t DecisionEngine::run_sequence(const json& steps, common::InputKind kind, bool allow_during_hunt, bool log_start) {
    if (reconnect_phase_ != ReconnectPhase::Idle)
        throw DecisionError("재접속 진행 중입니다.");
    const bool battle = owner_of(kind) == msg::InputOwner::Battle;
    RunConditions conditions;
    conditions.closing = closing_;
    conditions.rejection_paused = rejection_paused_;
    conditions.corner_active = corner_.active();
    conditions.hunter_enabled = hunter_.enabled && !allow_during_hunt;
    conditions.ble = ble_;
    conditions.world_battle = snapshot_->battle;
    const bool jitter = arbiter_.check_run(conditions, steps, battle);
    const auto id = request_input(kind, steps, jitter);
    if (!id) throw DecisionError(msg::kInputBusyError);
    if (log_start) log("시퀀스 실행 시작");
    return *id;
}

std::optional<std::int64_t> DecisionEngine::request_input(common::InputKind kind, const json& steps, bool jitter) {
    if (shuffle_phase_ != ShufflePhase::Idle) return std::nullopt;
    if (arbiter_.active && (arbiter_.active->kind == common::InputKind::IdleRecovery ||
                            arbiter_.active->kind == common::InputKind::LeaderRevive ||
                            arbiter_.active->id == idle_cancel_id_)) return std::nullopt;
    const int priority = input_settings_.priority(kind);
    const Admission admission = arbiter_.admit(priority);
    if (admission == Admission::Rejected) return std::nullopt;
    const msg::InputOwner owner = owner_of(kind);
    const PendingInput input{arbiter_.next_id(), owner, kind, priority, steps, jitter, now_mono()};
    if (owner != msg::InputOwner::Hunter) arbiter_.manual = ManualSlot{input.id, owner, std::nullopt};
    if (admission == Admission::Now) {
        submit_input(input);
        return input.id;
    }
    // 낮은 우선순위 입력이 HID 를 쓰고 있다. 그것만 취소하고, 취소 결과가 오면 on_sequence_finished 가 이어서 낸다.
    if (arbiter_.pending) drop_pending("더 높은 우선순위 입력으로 교체");
    arbiter_.pending = input;
    bus_.publish(msg::CancelSequence{arbiter_.active->id});
    log(std::string("입력 선점 · ") + common::input_kind_info(kind).label + "(" + std::to_string(priority) + ")이 " +
        common::input_kind_info(arbiter_.active->kind).label + "(" + std::to_string(arbiter_.active->priority) +
        ") 취소 후 실행");
    return input.id;
}

void DecisionEngine::submit_input(const PendingInput& input) {
    arbiter_.active = ActiveInput{input.id, input.owner, input.kind, input.priority};
    bus_.publish(msg::SubmitSequence{input.id, input.owner, input.steps, input.jitter,
                                     input.kind == common::InputKind::RejectionMove});
}

void DecisionEngine::drop_pending(const std::string& reason) {
    if (!arbiter_.pending) return;
    const PendingInput dropped = *arbiter_.pending;
    arbiter_.pending.reset();
    // 실행되지 않은 입력도 결과가 한 번은 와야 주인이 기다림을 푼다. 버스로 보내 실제 결과와 같은 경로로 처리한다.
    msg::SequenceFinished finished;
    finished.id = dropped.id;
    finished.owner = dropped.owner;
    finished.result.status = msg::SequenceStatus::Cancelled;
    finished.result.steps_total = dropped.steps.is_array() ? static_cast<int>(dropped.steps.size()) : 0;
    finished.result.error = reason;
    bus_.publish(std::move(finished));
}

void DecisionEngine::cancel_input(std::int64_t id) {
    if (arbiter_.active && arbiter_.active->id == id) bus_.publish(msg::CancelSequence{id});
    else if (arbiter_.pending && arbiter_.pending->id == id) drop_pending("실행 전 취소");
}

void DecisionEngine::toggle_shuffle() {
    if (closing_) return;
    if (shuffle_phase_ != ShufflePhase::Idle && shuffle_phase_ != ShufflePhase::Failed) {
        if (shuffle_phase_ == ShufflePhase::Result) log("셔플 결과 시퀀스 실행 중");
        else stop_shuffle();
        return;
    }
    if (!feed_connected_) { log("셔플 · 노트북 화면을 먼저 연결하세요"); return; }
    start_shuffle();
}

void DecisionEngine::start_shuffle() {
    if (!feed_connected_) { fail_shuffle("노트북 화면 연결 끊김"); return; }
    ++shuffle_round_;
    shuffle_cancelled_ = false;
    shuffle_phase_ = ShufflePhase::Draining;
    cancel_all_inputs();
    log("셔플 · 다른 입력 일시 정지");
    start_shuffle_when_ready();
}

void DecisionEngine::start_shuffle_when_ready() {
    if (shuffle_phase_ != ShufflePhase::Draining || arbiter_.active) return;
    shuffle_phase_ = ShufflePhase::Tracking;
    bus_.publish(msg::ShuffleControl{shuffle_round_, true});
}

void DecisionEngine::stop_shuffle() {
    switch (shuffle_phase_) {
    case ShufflePhase::Tracking:
        shuffle_phase_ = ShufflePhase::Stopping;
        bus_.publish(msg::ShuffleControl{shuffle_round_, false});
        break;
    case ShufflePhase::Result:
        shuffle_cancelled_ = true;
        cancel_input(shuffle_input_id_);
        break;
    case ShufflePhase::Draining:
    case ShufflePhase::Failed:
        end_shuffle("셔플 중지");
        break;
    default:
        break;
    }
}

void DecisionEngine::end_shuffle(const std::string& message) {
    shuffle_phase_ = ShufflePhase::Idle;
    if (rejection_shuffle_branch_) finish_rejection_workflow(message);
    else log(message);
}

void DecisionEngine::fail_shuffle(const std::string& error) {
    shuffle_phase_ = ShufflePhase::Failed;
    log("셔플 실패 · " + error + " · 입력 정지 유지 · 셔플 버튼으로 재시도");
}

void DecisionEngine::finish_shuffle_tracking(const msg::ShuffleFinished& result) {
    if (result.round != shuffle_round_) return;
    if (shuffle_phase_ == ShufflePhase::Stopping) {
        end_shuffle("셔플 중지");
        return;
    }
    if (shuffle_phase_ != ShufflePhase::Tracking) return;
    if (result.answer < 1 || result.answer > 5) { fail_shuffle(result.error); return; }
    const std::string file = "result" + std::to_string(result.answer) + ".json";
    try {
        if (!read_sequence_) throw DecisionError("시퀀스 파일 읽기 미설정");
        const auto steps = read_sequence_(common::resolve_reconnect_path(reconnect_base_, file));
        RunConditions conditions;
        conditions.ble = ble_;
        conditions.world_battle = snapshot_->battle;
        const bool jitter = arbiter_.check_run(conditions, steps, false);
        shuffle_input_id_ = arbiter_.next_id();
        shuffle_phase_ = ShufflePhase::Result;
        submit_input({shuffle_input_id_, msg::InputOwner::Manual, common::InputKind::Manual,
                      input_settings_.priority(common::InputKind::Manual), steps, jitter, now_mono()});
        log("셔플 결과 " + std::to_string(result.answer) + "번 · " + file + " 실행");
    } catch (const std::exception& error) {
        fail_shuffle(file + " · " + error.what());
    }
}

void DecisionEngine::cancel_all_inputs() {
    drop_pending("실행 전 취소");
    if (arbiter_.active) bus_.publish(msg::CancelSequence{arbiter_.active->id});
}

// ---------------------------------------------------------------- 주기

/*
 * (앱으로서 설명) 10ms 마다 오는 Tick. 판단 주기 전체의 시작점이다:
 *   미룬 사건 처리 → advance(보정·사냥) → advance_video(영상 정책·전투) → 상태 문구가 바뀌면 로그 → 0.1초마다 UiView 발행.
 * (개발지식을 위한 설명) 시간은 Tick 에 실린 값(tick_.now_mono/now_wall)만 쓴다. 판단 계층이 시계를 직접 읽지 않으므로
 *   테스트가 Tick 을 원하는 시각으로 만들어 넣어 시간을 "빨리 감기" 할 수 있다(시계 주입).
 */
void DecisionEngine::on_tick(const msg::Tick& tick) {
    tick_ = tick;
    if (shuffle_phase_ != ShufflePhase::Idle) {
        start_shuffle_when_ready();
        if (!last_view_mono_ || now_mono() - *last_view_mono_ >= 0.1) {
            last_view_mono_ = now_mono();
            publish_view();
        }
        return;
    }
    flush_deferred();
    while (!reason_frame_deadlines_.empty() && reason_frame_deadlines_.front() <= tick.now_mono) {
        reason_frame_deadlines_.pop_front();
        rejection_capture_move_due_ = true;
    }
    advance();
    advance_video();
    // 상태 문구가 바뀌면 한 줄 남긴다(Python ui.refresh).
    const std::string stage = shown_.text();
    if (!last_stage_ || *last_stage_ != stage) {
        log("캐릭터 상태 → " + stage + " " + shown_.reason);
        last_stage_ = stage;
    }
    // 화면 모델은 10Hz 로만 보낸다(UI 가 그리는 속도면 충분하다).
    if (!last_view_mono_ || now_mono() - *last_view_mono_ >= 0.1) {
        last_view_mono_ = now_mono();
        publish_view();
    }
}

/*
 * (앱으로서 설명) 보정 기록 진행, 끝난 전투(키 변화·캡처 중지·연결 종료·전투 아님)의 남은 입력 취소와 계획 폐기,
 *   끝난 수동 시퀀스 결과를 로그로 남기고 칸 비우기, 그리고 manual 칸이 비어 있을 때만 Hunter::tick(필드 자동 사냥)을 진행한다.
 *   Hunter 에서 예외가 나면 사냥을 끄고 로그만 남긴다(엔진 루프는 계속).
 */
void DecisionEngine::set_reconnect_reader(SequenceReader reader, std::string base_dir) {
    read_sequence_ = std::move(reader);
    reconnect_base_ = std::move(base_dir);
    publish_input_settings_view();
}

std::vector<std::string> DecisionEngine::reconnect_paths() const {
    return {common::resolve_reconnect_path(reconnect_base_, reconnect_settings_.sequence_1),
            common::resolve_reconnect_path(reconnect_base_, reconnect_settings_.sequence_2)};
}

std::vector<std::string> DecisionEngine::reconnect_command() const {
    // 실행 파일과 경로 인자 가운데 ./ ·../ 로 시작하는 것만 pi 디렉터리 기준으로 푼다(옵션 문자열은 그대로 둔다).
    std::vector<std::string> command;
    for (const auto& part : reconnect_settings_.command)
        command.push_back(part.rfind("./", 0) == 0 || part.rfind("../", 0) == 0
                              ? common::resolve_reconnect_path(reconnect_base_, part)
                              : part);
    return command;
}

void DecisionEngine::apply_reconnect_settings(common::ReconnectSettings settings) {
    reconnect_settings_ = std::move(settings);
    if (reconnect_phase_ == ReconnectPhase::Idle) reconnect_due_ = now_mono() + reconnect_settings_.interval_seconds;
    bus_.publish(msg::ReconnectSettingsView{reconnect_settings_.to_json()});
    publish_input_settings_view();
}

std::string DecisionEngine::reconnect_status() const {
    if (!reconnect_settings_.enabled && reconnect_phase_ == ReconnectPhase::Idle) return "재접속 꺼짐";
    switch (reconnect_phase_) {
        case ReconnectPhase::Idle: {
            if (!login_started_) return "재접속 · 게임 접속 대기";
            const double left = std::max(0.0, reconnect_due_ - now_mono());
            return "다음 재접속까지 " + std::to_string(static_cast<int>(std::ceil(left / 60))) + "분";
        }
        case ReconnectPhase::Logout: return "재접속 중 · 시퀀스 1";
        case ReconnectPhase::PhotoWait: return "재접속 중 · 사진 전 대기";
        case ReconnectPhase::Photo: return "재접속 중 · 로그인 화면 사진";
        case ReconnectPhase::Script: return "재접속 중 · 스크립트";
        case ReconnectPhase::LoginReady: return "재접속 중 · 시퀀스 2 전 대기";
        case ReconnectPhase::Login: return "재접속 중 · 시퀀스 2";
    }
    return "";
}

void DecisionEngine::stop_reconnect(const std::string& reason) {
    if (reconnect_phase_ == ReconnectPhase::Idle) return;
    reconnect_phase_ = ReconnectPhase::Idle;
    login_hunt_pending_ = false;
    reconnect_due_ = now_mono() + reconnect_settings_.interval_seconds;
    log("재접속 중단 · " + reason);
}

void DecisionEngine::start_reconnect() {
    if (!read_sequence_) throw DecisionError("재접속 시퀀스를 읽을 수 없습니다.");
    const auto steps = read_sequence_(reconnect_paths()[0]);
    reconnect_id_ = run_sequence(steps, common::InputKind::Reconnect, true);
    hunter_.stop();
    reconnect_phase_ = ReconnectPhase::Logout;
    log("재접속 시퀀스 1 시작");
}

void DecisionEngine::advance_reconnect() {
    if (closing_) return;
    // 진행 중인 재접속은 설정을 끄더라도 끝까지 간다(로그아웃만 하고 멈추지 않게). 새로 시작만 막는다.
    if (!reconnect_settings_.enabled && reconnect_phase_ == ReconnectPhase::Idle) return;
    if (reconnect_phase_ == ReconnectPhase::PhotoWait && now_mono() >= photo_at_) {
        reconnect_phase_ = ReconnectPhase::Photo;
        photo_deadline_ = now_mono() + 15;
        bus_.publish(msg::RequestReconnectFrame{reconnect_id_});
        return;
    }
    if (reconnect_phase_ == ReconnectPhase::Photo && now_mono() >= photo_deadline_)
        stop_reconnect("화면 수신 시간 초과");
    if (arbiter_.manual_running() || hunter_.has_future() || rejection_workflow_active_ || corner_.active()) return;
    try {
        // 시퀀스 파일은 쓸 때마다 다시 읽어, 재접속 탭·입력 설정 탭에서 고친 내용이 다음 재접속부터 쓰인다.
        auto read = [this](std::size_t index) {
            if (!read_sequence_) throw DecisionError("재접속 시퀀스를 읽을 수 없습니다.");
            return read_sequence_(reconnect_paths()[index]);
        };
        if (reconnect_phase_ == ReconnectPhase::LoginReady) {
            if (now_mono() < login_at_) return;
            reconnect_phase_ = ReconnectPhase::Idle;
            reconnect_id_ = run_sequence(read(1), common::InputKind::Reconnect);
            reconnect_phase_ = ReconnectPhase::Login;
            log("재접속 시퀀스 2 시작");
        } else if (reconnect_phase_ == ReconnectPhase::Idle && login_started_ && hunter_.enabled &&
                   snapshot_->field_confirmed && !snapshot_->battle && !snapshot_->waiting_since &&
                   !snapshot_->dead && !snapshot_->checking_whisper && now_mono() >= reconnect_due_) {
            start_reconnect();
        } else return;
    } catch (const std::exception& error) {
        reconnect_due_ = now_mono() + reconnect_settings_.interval_seconds;
        login_hunt_pending_ = false;
        log(std::string("재접속 중단 · 시퀀스 준비 실패 · ") + error.what());
    }
}

void DecisionEngine::advance() {
    if (!snapshot_->capturing || snapshot_->connection_closed || snapshot_->battle || mobile_manual_ ||
        snapshot_->waiting_since || !hunter_.enabled || !snapshot_->field_confirmed || !snapshot_->player ||
        snapshot_->dead || snapshot_->checking_whisper || now_mono() < snapshot_->ended_until_mono) {
        field_without_battle_since_.reset();
        battle_delay_reported_ = false;
    } else {
        if (!field_without_battle_since_) field_without_battle_since_ = now_mono();
        if (!battle_delay_reported_ && now_mono() - *field_without_battle_since_ >= 50.0) {
            battle_delay_reported_ = true;
            const std::string detail = "자동 사냥 중 일반 필드 50초간 전투 없음";
            log(detail);
            bus_.publish(msg::PanelLog{detail});
            bus_.publish(msg::RejectionAlarm{detail});
        }
    }
    const bool recovery_due = !hunter_.checking_portraits && !closing_ && !mobile_manual_ && !rejection_paused_ &&
        reconnect_phase_ == ReconnectPhase::Idle && ble_.absolute_mouse && ble_.keyboard &&
        hunter_.idle_recovery_due(*snapshot_, now_mono());
    const bool recovering = arbiter_.active && (arbiter_.active->kind == common::InputKind::IdleRecovery ||
                                                arbiter_.active->kind == common::InputKind::LeaderRevive);
    if (recovery_due && arbiter_.active && !recovering) {
        if (idle_cancel_id_ != arbiter_.active->id) {
            idle_cancel_id_ = arbiter_.active->id;
            cancel_all_inputs();
        }
        return;  // HID 취소·키 해제 완료 뒤 복구 입력을 제출한다.
    }
    if (!recovery_due && !recovering) advance_reconnect();
    if (login_hunt_pending_ && !hunt_manually_stopped_ && !closing_ && !rejection_workflow_active_ &&
        reconnect_phase_ == ReconnectPhase::Idle && snapshot_->field_confirmed && !snapshot_->battle &&
        snapshot_->capturing && !snapshot_->connection_closed && !corner_.active() &&
        !arbiter_.manual_running()) {
        hunter_.activate(now_mono());
        login_hunt_pending_ = false;
        log("필드 접속 · 자동 우클릭 활성화");
    }
    const bool corner_was_active = corner_.active();
    if (corner_.active()) corner_.tick(*snapshot_, now_wall());
    if (corner_was_active) corner_message_ = corner_.message;
    if (battle_camera_) {
        const BattleKey active = battle_key();
        // 전투가 끝났거나 캡처가 멈춘 뒤 남은 전투 입력이 계속 실행되지 않게 계획을 버리고 입력을 취소한다.
        if (!(battle_camera_->key == active) || !snapshot_->capturing || snapshot_->connection_closed ||
            !snapshot_->battle) {
            if (battle_camera_->input_running()) cancel_input(*battle_camera_->input_id());
            keep_camera_rates();
            battle_camera_.reset();
        }
    }
    if (arbiter_.manual && arbiter_.manual->result) {
        log(common::py_dumps(result_dict(*arbiter_.manual->result)));
        arbiter_.manual.reset();
    }
    std::optional<std::string> message;
    try {
        // 수동(또는 전투) 시퀀스 결과를 거둔 뒤에만 자동 우클릭을 진행한다(동시 실행 금지).
        // 수동 칸이 비고 HID 를 쓰는 것이 사냥 자신뿐일 때만 진행한다(선점당한 수동 입력이 아직 끝나지 않았을 수 있다).
        if (!arbiter_.manual && (!arbiter_.active || arbiter_.active->owner == msg::InputOwner::Hunter)) {
            HidReadiness status = ble_;
            message = hunter_.tick(*snapshot_, mapping_, status, now_wall(), now_mono());
        }
        if (message) log(*message);
    } catch (const std::exception& error) {
        stop_inputs();
        log(std::string("자동 입력 오류: ") + error.what());
    }
    advance_rejection_workflow();
    if (rejection_paused_)
        hunting_reason_ = "전투 거절 14 · 사진·공지 처리 중";
    else if (hunter_.enabled || message)
        hunting_reason_ = hunter_.reason;
}

/*
 * (앱으로서 설명) 영상과 전투 진행. 단계:
 *   1) 지금 화면 단계(display)·전투 키로 VideoInput 을 만들고 VideoPolicy 가 조건이 바뀌었다고 하면 새 FramePolicy 발행
 *      (노트북에 몇 FPS 로, 어떤 판독으로 프레임을 요청할지).
 *   2) 전투 중인데 BattleCamera 가 없거나 다른 전투면 새로 만든다.
 *   3) 지난 Tick 이후 모인 판독 프레임을 순서대로: 진단 기록 → 배치(pattern)가 처음 확정되면 set_pattern(상대가 2부대가 아니면 퇴각 사유)
 *      → 아니면 observe 로 부대 추적.
 *   4) 화면 표시 단계 갱신 → 전투 중이면 update_battle_camera.
 */
void DecisionEngine::advance_video() {
    const auto& state = *snapshot_;
    const auto& pattern = current_pattern();
    const Display first = display(state, pattern, now_mono());
    const BattleKey key = battle_key();
    const bool battle_active = state.capturing && !state.connection_closed && state.battle;
    const double now = now_mono();
    if (rejection_recording_ && now >= rejection_record_until_) {
        rejection_recording_.reset();
        log("전투 불가 영상 저장 요청 종료");
    }
    VideoInput input;
    input.mobile_viewing = mobile_view_until_ > now;
    input.stage = first.stage;
    input.mode = video_mode_;
    input.shot = shot_;
    input.battle_key = key;
    input.battle_active = battle_active;
    input.portraits = hunter_.awaiting_portraits(now) && state.field_confirmed &&
        state.player && state.capturing && !state.connection_closed && !state.waiting_since &&
        !state.dead && !state.checking_whisper && now >= state.ended_until_mono;
    input.has_pattern = pattern.has_value() && !pattern->empty();
    input.retreat = battle_camera_ && battle_camera_->key == key && battle_camera_->finished &&
                    !(battle_handled_ && *battle_handled_ == key);
    input.recording = rejection_recording_;
    input.record_until = rejection_record_until_;
    input.hp_center_offset = battle_view(battle_inputs_.data).hp_center_offset;
    // 색상 식별 모드는 전투 계획이 만들어질 때 정한 모드를 따른다(계획 전이면 지금 설정). 판독 조건은 매번 설정에서 다시 읽는다.
    const bool color_battle = battle_camera_ && battle_camera_->key == key ? battle_camera_->color_mode
                                                                           : common::is_color_mode(battle_inputs_.data);
    if (color_battle) input.color = color_detect_params(common::color_settings(battle_inputs_.data));
    if (auto policy = video_.update(input)) {  // (언어/문법 설명) if (auto policy = f()) — optional 을 받아 값이 있을 때만 블록 실행. 조건이 안 바뀌었으면 nullopt 가 와서 아무것도 안 보낸다.
        // 조건이 바뀌면 이전 조건의 판독 결과는 버린다(Python FrameInterpretation.configure).
        latest_.reset();
        pending_frames_.clear();
        // 연결 문제 문구(연결 대기·수신 시작 실패)가 아니면 상태 문구를 '노트북 연결됨' 으로 되돌린다(Python 과 같다).
        if (feed_status_ != "노트북 연결 대기" && feed_status_.rfind("영상 수신 시작 실패", 0) != 0)  // (언어/문법 설명) s.rfind(prefix, 0) == 0 은 "s 가 prefix 로 시작하는가" 관용구(C++20 starts_with 이전 방식).
            feed_status_ = "노트북 연결됨";
        bus_.publish(*policy);
    }
    rate_ = video_.current().rate;
    std::vector<msg::FrameReading> frames(pending_frames_.begin(), pending_frames_.end());
    pending_frames_.clear();
    battle_feed_status_ = feed_status_;
    const std::string detail = latest_ ? latest_->detail : std::string();
    if (battle_active && (!battle_camera_ || !(battle_camera_->key == key))) {
        keep_camera_rates();
        battle_camera_ = std::make_unique<BattleCamera>(key, now, battle_inputs_, state.battle_entered_mono, &camera_profiles_);  // (언어/문법 설명) std::make_unique<T>(...): unique_ptr 생성. 이전 BattleCamera 는 대입 때 자동으로 지워진다.
        battle_camera_->rates = camera_rates_;
        pattern_unread_since_.reset();
        pattern_unread_frame_ = 0;
    }
    // 지난 주기 이후 판독된 전투 프레임을 순서대로 모두 반영한다(없으면 최신 하나).
    std::vector<const msg::FrameReading*> batch;
    for (const auto& frame : frames) batch.push_back(&frame);
    if (batch.empty()) batch.push_back(latest_ ? &*latest_ : nullptr);  // (언어/문법 설명) &*latest_: optional 안 값의 주소. optional 자체가 아니라 그 안의 FrameReading 을 가리킨다.
    for (const auto* frame : batch) {
        const bool has_pattern = pattern_.has_value() && !pattern_->empty();
        const std::string trace_stage =
            battle_active ? (has_pattern ? "전투" : "전투 패턴 읽기") : std::string(first.text());
        const bool battle_stage = trace_stage == "전투" || trace_stage == "전투 패턴 읽기";
        if (trace_.frame(key, trace_stage, battle_stage, frame, battle_feed_status_, battle_inputs_.data, now)) {
            // 경로 로그는 저장 adapter 가 TraceOpened 로 알려 줄 때 남긴다.
        }
        if (!battle_active || !frame || !frame_key_matches(frame->key, key)) continue;  // (앱으로서 설명) frame_key_matches: 프레임이 지금 전투(캡처 세대·세션·전투 번호)에서 요청된 것인지 확인. 이전 전투의 늦은 프레임을 버린다.
        BattleCamera& plan = *battle_camera_;
        if (plan.finished || plan.timeout_reason) continue;
        const auto observation = observation_of(*frame);
        if (!plan.groups && video_.current().mode == msg::ReadingMode::Pattern &&
            frame->timing.frame_id > pattern_unread_frame_) {
            pattern_unread_frame_ = frame->timing.frame_id;
            check_pattern_unread(plan, *frame);
            if (plan.timeout_reason) continue;
        }
        // 패턴은 해석 계층이 연속 두 프레임에서 같을 때만 넘긴다. 처음 확정된 패턴으로 대상 부대를 고정한다.
        if (frame->pattern && !plan.groups) {
            const auto& reading = *frame->pattern;
            // 내 부대 + 상대 두세 부대 전투만 진행한다. 아니면 퇴각 사유로 둔다.
            if (reading.exception || reading.others.size() < 2 || reading.others.size() > 3) {
                pattern_ = reading.text;
                pattern_key_ = key;
                plan.timeout_reason = "상대 2~3부대 조건 불충족 · " + reading.text;
                continue;
            }
            if (!reading.allies.empty() && observation) {
                pattern_ = reading.text;
                pattern_key_ = key;
                plan.set_pattern(reading.me.value_or(0), reading.others, reading.allies, observation);
                plan.last_progress = std::max(plan.last_progress, frame->requested_at);
                json groups = json::array();
                for (int other : reading.others) groups.push_back(other);
                json order = json::array();
                for (int slot : *plan.groups) order.push_back(slot);
                trace_.record("candidates_locked",
                              json{{"frame_id", frame->timing.frame_id},
                                   {"me", reading.me ? json(*reading.me) : json()},
                                   {"own_center", plan.own_center ? point_json(*plan.own_center) : json()},
                                   {"groups", groups},
                                   {"target_order", order},
                                   {"candidate_groups", candidate_groups_json(plan)}});
                continue;
            }
        }
        plan.observe(observation);
    }
    shown_ = display(state, current_pattern(), now, detail);
    battle_detail_ = shown_.reason.empty() ? shown_.text() : shown_.text() + " · " + shown_.reason;
    if (battle_active) update_battle_camera(key);
}

void DecisionEngine::apply_profile_samples(BattleCamera& plan) {
    if (plan.profile_samples.empty()) return;
    const double alpha = common::color_settings(battle_inputs_.data).learning_rate;
    for (const auto& sample : plan.profile_samples) {
        camera_profiles_.learn(sample, alpha);
        const CameraProfile* entry = camera_profiles_.find(sample.key);
        log("이동 시간 학습 · 아군 " + std::to_string(sample.key.me) + "시 → " + std::to_string(sample.key.target) + "시 " +
            std::to_string(sample.key.order + 1) + "번째 · 가로 " + (entry->h_arrow.empty() ? "-" : entry->h_arrow) + " " +
            std::to_string(entry->h_ms) + "ms · 세로 " + (entry->v_arrow.empty() ? "-" : entry->v_arrow) + " " +
            std::to_string(entry->v_ms) + "ms");
        trace_.record("camera_profile_learned",
                      json{{"me", sample.key.me},
                           {"target", sample.key.target},
                           {"order", sample.key.order},
                           {"sample_h_ms", sample.h_signed_ms ? json(*sample.h_signed_ms) : json()},
                           {"sample_v_ms", sample.v_signed_ms ? json(*sample.v_signed_ms) : json()},
                           {"used_profile", sample.used_profile},
                           {"extra_moves", sample.extra_moves}});
    }
    plan.profile_samples.clear();
    publish_camera_profiles(true);
}

void DecisionEngine::publish_camera_profiles(bool save) {
    const json data = camera_profiles_.to_json();
    if (save) bus_.publish(msg::SaveConfig{msg::ConfigName::CameraProfiles, data, 0});
    bus_.publish(msg::CameraProfilesView{data});
}

void DecisionEngine::record_aim_overlay(const BattleCamera& plan, const msg::FrameReading* latest) {
    overlay_recorded_ = plan.overlay_serial;
    if (!trace_.active() || !latest || !latest->jpeg || !plan.last_overlay.is_object()) return;
    json fields = plan.last_overlay;
    fields["frame_id"] = latest->timing.frame_id;
    fields["input_id"] = trace_.trace_input + 1;
    // overlay 키가 있으면 저장 adapter 가 JPEG 에 기준점·조준선을 그려 aim_overlay_<번호>.jpg 로 남긴다.
    bus_.publish(msg::TraceEvent{*trace_.trace_id(), "aim_overlay", json{{"overlay", fields}}, latest->jpeg});
}

void DecisionEngine::keep_camera_rates() {
    if (battle_camera_ && !battle_camera_->rates.empty()) camera_rates_ = battle_camera_->rates;
}

/*
 * (앱으로서 설명) 패턴 판독 중인 전투 프레임 한 장을 보고 "미니맵을 못 읽는 상태" 가 이어지는지 센다.
 *   못 읽음 = 거상 화면은 판독했는데(camera 있음) 흰 사각형으로 내 방향조차 못 정한 프레임(배치·방향 없음).
 *   방향을 읽었으면(정상·예외 배치 모두) 미니맵은 읽힌 것이라 초기화한다. 예외 배치의 퇴각은 기존 경로가 맡는다.
 *   kPatternUnreadSeconds 동안 이어지면 퇴각한다.
 */
void DecisionEngine::check_pattern_unread(BattleCamera& plan, const msg::FrameReading& frame) {
    const bool unread = frame.camera && !frame.pattern && !frame.direction;
    if (!unread) {
        pattern_unread_since_.reset();
        return;
    }
    if (!pattern_unread_since_) pattern_unread_since_ = frame.requested_at;
    if (frame.requested_at - *pattern_unread_since_ < kPatternUnreadSeconds) return;
    pattern_unread_since_.reset();
    plan.timeout_reason = "미니맵 판독 실패";
    trace_.record("pattern_unread", json{{"frame_id", frame.timing.frame_id}, {"detail", frame.detail}});
}

/*
 * (앱으로서 설명) 전투 입력 한 주기. 위에서부터 걸리면 반환한다:
 *   - 전투가 없거나 다른 전투·사용자가 멈춘 전투·종료 중·거절 14 → 아무것도 안 함
 *   - 퇴각 실패로 끝난 전투는 16초 재시도 시각까지 대기
 *   - 감시(retreat_trigger)가 처음 걸리면 로그·진단 기록 후 실행 중인 모든 입력을 CancelSequence 로 취소
 *   - 전투 입력이 실행 중이면 대기(본캐 사망이면 공격 입력 취소)
 *   - 수동/사냥/보정이 HID 를 쓰는 중이면 busy, BLE 키보드 미연결이면 ble_wait
 *   - 그 외: 지금 전투의 최신 판독으로 BattleCamera::next_sequence 를 부르고, 시퀀스가 나오면 run_sequence(battle=true) 로 제출
 *   모든 판단은 진단 기록(trace_.decision: input/wait/busy/ble_wait/watchdog/error)으로 남아 전투를 사후 분석할 수 있다.
 * (개발지식을 위한 설명) 관측 가능성(observability): 자동화가 왜 그렇게 행동했는지를 매 결정마다 구조화된 기록(JSONL)으로 남긴다.
 *   같은 판단이 반복되면 기록·로그를 줄여(2초마다) 로그 폭주를 막는다.
 */
void DecisionEngine::update_battle_camera(const BattleKey& key) {
    BattleCamera* plan = battle_camera_.get();
    if (!plan || mobile_manual_ || !(plan->key == key) || (battle_handled_ && *battle_handled_ == key) || closing_ || rejection_paused_ ||
        reconnect_phase_ != ReconnectPhase::Idle)
        return;
    // 퇴각 확인 입력 전에 종료돼도 마지막 자동 전투 결과를 종료 패킷과 연결한다.
    pending_battle_ = key;
    pending_battle_normal_ = plan->completed_targets;
    const msg::FrameReading* latest = latest_ ? &*latest_ : nullptr;
    battle_detail_ = pattern_text() + " · " + plan->detail;
    const double now = now_mono();
    // 퇴각 확인에 실패해 끝난 전투는 재시도 시각이 될 때까지 아무것도 하지 않는다.
    if (plan->retreat_stage == RetreatStage::Failed && plan->finished && !plan->retry_retreat_at_limit(now)) return;
    const auto trigger = plan->retreat_trigger(now);
    if (trigger && !plan->retreat_request_logged) {
        plan->timeout_reason = trigger;
        plan->retreat_request_logged = true;
        trace_.decision(*plan, "watchdog", latest, std::nullopt, battle_feed_status_, now, tick_.now_wall_ns);
        log(*trigger);
        // 실행 중인 어떤 입력이든 취소해야 다음 주기에 퇴각 시퀀스를 제출할 수 있다.
        cancel_all_inputs();
    }
    if (plan->input_running()) {
        // 본캐가 죽으면(UI 수동 전환) 공격 입력을 끊는다. 퇴각 단계의 입력은 끊지 않는다.
        if (snapshot_->dead && !plan->finished && !plan->timeout_reason) cancel_input(*plan->input_id());
        return;
    }
    // 사냥처럼 낮은 입력이 실행 중이면 기다리지 않는다. 전투 입력을 요청하면 그것을 취소하고 이어서 실행한다.
    const common::InputKind plan_kind = plan->finished ? common::InputKind::Retreat : common::InputKind::Battle;
    if (arbiter_.admit(input_settings_.priority(plan_kind)) == Admission::Rejected || corner_.active()) {
        trace_.decision(*plan, "busy", latest, std::nullopt, battle_feed_status_, now, tick_.now_wall_ns);
        return;
    }
    const bool keys_ready = ble_.running && ble_.keyboard;
    const bool mouse_ready = ble_.running && ble_.absolute_mouse;
    if (!keys_ready && !plan->finished) {
        battle_detail_ = pattern_text() + " · 블루투스 키보드 연결 대기";
        trace_.decision(*plan, "ble_wait", latest, std::nullopt, battle_feed_status_, now, tick_.now_wall_ns);
        return;
    }
    // 사망 상태에서는 퇴각(끝났거나 와치독이 걸린 경우) 외의 전투 입력을 내지 않는다.
    if (snapshot_->dead && !(plan->finished || plan->timeout_reason)) return;
    // 현재 전투의 프레임일 때만 관측으로 쓴다.
    std::optional<Observation> observation;
    std::optional<RetreatView> retreat_view;
    std::optional<msg::BattleScene> scene;
    std::optional<msg::ColorScene> color;
    if (latest && frame_key_matches(latest->key, key)) {
        observation = observation_of(*latest);
        scene = latest->scene;
        color = latest->color;
        if (latest->retreat != msg::RetreatOverlay::Unknown) retreat_view = RetreatView{latest->requested_at, latest->retreat};
    }
    try {
        const std::size_t attack_index = plan->index;
        const std::uint64_t previous_feedback = plan->feedback_serial;
        // 공격 뒤 시점 복귀 중이면 복귀 전 화면 중심을 기억해 복귀 후 프레임과 비교한다.
        std::optional<msg::PointF> attack_center;
        if (plan->attack_pending && plan->attack_returning && plan->last_aim.is_object() &&
            plan->last_aim.contains("center")) {
            const auto& c = plan->last_aim["center"];
            attack_center = msg::PointF{c[0].get<double>(), c[1].get<double>()};
        }
        double completed_at = now;
        if (plan->input_active()) {
            // HID 가 알려 준 실제 완료 시각을 우선 쓴다.
            completed_at = plan->input_finished_at ? *plan->input_finished_at : now;
            trace_.post_at = std::make_pair(completed_at, trace_.trace_input);  // (언어/문법 설명) std::make_pair: 두 값으로 pair 를 만든다(타입 추론).
        }
        const auto sequence =
            plan->next_sequence(observation, now, mouse_ready, keys_ready, retreat_view, scene, color);
        pending_battle_normal_ = plan->completed_targets;
        apply_profile_samples(*plan);
        if (plan->overlay_serial != overlay_recorded_) record_aim_overlay(*plan, latest);
        if (plan->feedback_serial != previous_feedback && latest && trace_.active()) {
            json fields = plan->last_feedback;
            fields["input_id"] = trace_.trace_input;
            fields["frame_id"] = latest->timing.frame_id;
            trace_.record("camera_feedback", fields);
        }
        // 다음 부대로 넘어갔으면 복귀 결과 확인을 예약한다.
        if (attack_center && plan->index > attack_index)
            plan->return_check = BattleCamera::ReturnCheck{trace_.trace_input, completed_at, *attack_center};  // (언어/문법 설명) BattleCamera::ReturnCheck{...}: 중첩 struct 를 바깥 클래스 이름으로 한정해 집합 초기화한다.
        // 복귀 입력이 끝난 뒤 요청한 프레임에서 중심이 얼마나 움직였는지 기록한다.
        if (plan->return_check && observation) {
            const auto check = *plan->return_check;
            if (observation->stamp > check.after && observation->center) {
                const msg::PointF center = *observation->center;
                plan->return_check.reset();
                trace_.record("camera_after_return",
                              json{{"input_id", check.input_id},
                                   {"frame_id", latest->timing.frame_id},
                                   {"before", point_json(check.before)},
                                   {"after", point_json(center)},
                                   {"reference_home", plan->home_center ? point_json(*plan->home_center) : json()},
                                   {"movement_px", py_dist(check.before, center)},
                                   {"home_distance_px",
                                    plan->home_center ? json(py_dist(*plan->home_center, center)) : json()}});
            }
        }
        if (plan->retreat_stage == RetreatStage::Failed) {
            trace_.decision(*plan, "retreat_unconfirmed", latest, std::nullopt, battle_feed_status_, now,
                            tick_.now_wall_ns);
            log(plan->detail);
        }
        if (sequence && !sequence->empty()) {
            const std::int64_t id =
                run_sequence(*sequence, plan->finished ? common::InputKind::Retreat : common::InputKind::Battle);
            plan->input_submitted(id);
            trace_.trace_input += 1;
            trace_.decision(*plan, "input", latest, sequence, battle_feed_status_, now, tick_.now_wall_ns);
            battle_submissions_[id] = BattleSubmission{trace_.trace_id(), trace_.trace_input};  // (언어/문법 설명) map[key] = 값: 키가 없으면 새로 만들고 값을 대입한다.
            log(plan->detail);
            battle_wait_.reset();
        } else if (!plan->finished || plan->retreat_stage != RetreatStage::Failed) {
            trace_.decision(*plan, "wait", latest, std::nullopt, battle_feed_status_, now, tick_.now_wall_ns);
            // 같은 대기 사유가 2초 넘게 이어지면 2초마다 한 번만 로그를 남긴다.
            const auto wait = std::make_pair(key, plan->detail);
            if (!battle_wait_ || !(battle_wait_->first == wait.first) || battle_wait_->second != wait.second) {
                battle_wait_ = wait;
                battle_wait_since_ = now;
            } else if (now - battle_wait_since_ >= 2) {
                log(plan->detail + " · 영상: " + (latest ? latest->detail : std::string("프레임 없음")));
                battle_wait_since_ = now;
            }
        }
    } catch (const std::exception& error) {
        // 제출 실패 등 예외는 전투 입력만 멈추고 루프는 살린다. 퇴각 중이었다면 실패로 표시해 재시도 경로로 보낸다.
        plan->detail = std::string("전투 입력 중단 · ") + error.what();
        plan->attack_pending = false;
        plan->pending_movement.reset();
        if (plan->finished) plan->retreat_stage = RetreatStage::Failed;
        log(plan->detail);
        trace_.decision(*plan, "error", latest, std::nullopt, battle_feed_status_, now, tick_.now_wall_ns);
    }
    battle_detail_ = pattern_text() + " · " + plan->detail;
}

// ---------------------------------------------------------------- 화면 모델

/*
 * (앱으로서 설명) UI 가 그릴 화면 모델(UiView)을 만들어 보낸다(10Hz). 상태 문구·영상 상태·사냥/BLE/보정 상태·객체 목록(entity_rows) 등.
 *   UI 는 이 메시지만 보고 그린다 — 판단 계층의 객체를 직접 읽지 않는다.
 * (개발지식을 위한 설명) View Model 패턴: 표시용 데이터를 판단 쪽에서 완성해 보내고, UI 는 그리기만 한다.
 */
void DecisionEngine::publish_view() {
    const auto& state = *snapshot_;
    msg::UiView view;
    view.stage = shown_.text();
    view.reason = shown_.reason;
    switch (shuffle_phase_) {
    case ShufflePhase::Draining: view.reason = "셔플 · 기존 입력 종료 대기"; break;
    case ShufflePhase::Tracking: view.reason = "셔플 추적 중 · 다른 입력 정지"; break;
    case ShufflePhase::Stopping: view.reason = "셔플 중지 중"; break;
    case ShufflePhase::Result: view.reason = "셔플 결과 시퀀스 실행 중"; break;
    case ShufflePhase::Failed: view.reason = "셔플 실패 · 입력 정지 · 셔플 버튼으로 재시도"; break;
    case ShufflePhase::Idle: break;
    }
    view.battle_detail = battle_detail_;
    view.rejection_tag = rejection_notice_tag(state, now_mono());
    view.feed_status = feed_status_;
    view.frame_rate = rate_;
    view.capturing = state.capturing;
    view.peer = state.peer;
    view.header = status_header(state, shown_, view.rejection_tag);
    view.hunting = hunter_.enabled;
    view.hunting_paused = shuffle_phase_ != ShufflePhase::Idle || mobile_manual_ || rejection_paused_ ||
        (hunter_.field_action && (hunter_.field_action->kind == FieldAction::Kind::Recovery ||
                                  hunter_.field_action->kind == FieldAction::Kind::LeaderRecovery));
    view.mobile_manual = mobile_manual_;
    view.hunting_reason = hunting_reason_;
    view.rejection_paused = rejection_paused_;
    view.reconnect = reconnect_status();
    view.input_running = arbiter_.manual_running() || hunter_.running() || arbiter_.active.has_value() ||
                         (battle_camera_ && battle_camera_->input_running());
    view.ble_running = ble_.running;
    view.ble_keyboard = ble_.keyboard;
    view.ble_mouse = ble_.absolute_mouse;
    view.io_cpu = ble_io_cpu_;
    view.corner_active = corner_.active();
    view.corner_message = corner_message_;
    for (const auto& record : corner_.records) {
        const json& start = record.raw.contains("start") ? record.raw["start"] : json::array();
        const json& end = record.raw.contains("end") ? record.raw["end"] : json::array();
        auto tuple_text = [](const json& values) {  // (언어/문법 설명) 지역 람다를 변수에 담아 같은 함수 안에서 재사용한다(Python 튜플 str() 흉내).
            std::string out = "(";
            bool first = true;
            for (const auto& v : values) {
                if (!first) out += ", ";
                first = false;
                out += py_number(v);
            }
            return out + ")";
        };
        const double dx = record.end[0] - record.start[0], dy = record.end[1] - record.start[1];
        auto number = [](double v) {
            return v == std::floor(v) && std::fabs(v) < 1e15 ? std::to_string(static_cast<long long>(v)) : py_repr(v);  // (언어/문법 설명) 정수로 표현 가능한 실수는 정수 문자열로, 아니면 Python repr 형식으로. 1e15 미만 제한은 long long 변환 안전 범위 확보.
        };
        view.corner_records.push_back(
            {tuple_text(start) + " → " + tuple_text(end) + " · (" + number(dx) + ", " + number(dy) + ")"});
    }
    view.mapping_ready = mapping_.x_coeff.has_value();
    view.mapping_method = mapping_.method;
    view.click_offset = mapping_.y_offset;
    view.min_satiety = hunter_.min_satiety;
    view.dead = state.dead;
    view.checking_whisper = state.checking_whisper;
    view.entities = entity_rows(state, mapping_, hunter_, now_wall());
    bus_.publish(view);
}

}  // namespace pi::decide
