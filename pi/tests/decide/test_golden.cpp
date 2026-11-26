// 판단 계층 차분 테스트: tests/golden/decide.py 가 Python 원본으로 만든 기대값과 C++ 결과를 비교한다.
#include <catch2/catch_test_macros.hpp>

#include <set>
#include <sstream>

#include "decide/battle_camera.hpp"
#include "decide/battle_inputs.hpp"
#include "decide/corner_calibration.hpp"
#include "decide/errors.hpp"
#include "decide/geometry.hpp"
#include "decide/hunter.hpp"
#include "decide/pyfmt.hpp"
#include "decide/screen_mapping.hpp"
#include "decide/trace_recorder.hpp"
#include "helpers.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

const std::string kData = std::string(PI_TEST_DATA) + "/decide/";

json load(const std::string& name) { return json::parse(read_text(kData + name)); }

std::vector<json> load_lines(const std::string& name) {
    std::vector<json> out;
    std::istringstream in(read_text(kData + name));
    std::string line;
    while (std::getline(in, line))
        if (!line.empty()) out.push_back(json::parse(line));
    return out;
}

msg::PointF pt(const json& value) { return {value[0].get<double>(), value[1].get<double>()}; }

std::vector<msg::PointF> pts(const json& values) {
    std::vector<msg::PointF> out;
    for (const auto& value : values) out.push_back(pt(value));
    return out;
}

json ipt(const msg::PointI& point) { return json::array({point.x, point.y}); }

std::optional<msg::BattleScene> scene_of(const json& value) {
    if (value.is_null()) return std::nullopt;
    msg::BattleScene scene;
    scene.center_overlay = value.at("overlay").get<bool>();
    for (const auto& bar : value.at("bars"))
        scene.bars.push_back(msg::HealthBar{bar[0].get<int>(), bar[1].get<int>(), bar[2].get<int>(), bar[3].get<int>(),
                                            msg::PointF{bar[4].get<double>(), bar[5].get<double>()}});
    return scene;
}

std::optional<Observation> observation_of(const json& value) {
    if (value.is_null()) return std::nullopt;
    Observation out;
    out.stamp = value.at("stamp").get<double>();
    if (!value.at("center").is_null()) out.center = pt(value.at("center"));
    for (const auto& pair : value.at("groups"))
        out.groups.push_back({pair[0].is_null() ? 0 : pair[0].get<int>(), pts(pair[1])});
    return out;
}

// CHECK_JSON 은 json_close 로 비교하고 다르면 경로를 보여 줍니다.
#define CHECK_JSON(actual, expected, context)                       \
    do {                                                            \
        std::string why_;                                           \
        const bool same_ = json_close((actual), (expected), &why_); \
        if (!same_) UNSCOPED_INFO(context << " · " << why_);                 \
        CHECK(same_);                                               \
    } while (false)

}  // namespace

TEST_CASE("nearest_index matches Python for random candidates") {
    const json cases = load("geometry.json").at("nearest");
    REQUIRE(cases.size() >= 1000);
    int checked = 0;
    for (const auto& c : cases) {
        std::vector<NearestCandidate> rows;
        for (const auto& row : c.at("candidates"))
            rows.push_back({row[0].get<double>(), row[1].get<double>(), row[2].get<double>()});
        const auto index = nearest_index(pt(c.at("origin")), rows);
        const json actual = index ? json(*index) : json();
        CHECK_JSON(actual, c.at("expected"), c.dump());
        ++checked;
    }
    CHECK(checked == static_cast<int>(cases.size()));
}

TEST_CASE("lead_cursor and attack_cursor match Python for random segments") {
    const json geometry = load("geometry.json");
    for (const auto& c : geometry.at("lead")) {
        const auto& b = c.at("bounds");
        const auto actual = lead_cursor(pt(c.at("own")), pt(c.at("target")), c.at("lead").get<double>(),
                                        pt(c.at("scales")),
                                        PlayfieldBounds{b[0].get<double>(), b[1].get<double>(), b[2].get<double>(),
                                                        b[3].get<double>()});
        CHECK_JSON(ipt(actual), c.at("expected"), c.dump());
    }
    for (const auto& c : geometry.at("attack")) {
        const auto actual = attack_cursor(pt(c.at("own")), pt(c.at("target")), c.at("lead").get<double>());
        CHECK_JSON(ipt(actual), c.at("expected"), c.dump());
    }
}

TEST_CASE("screen projection helpers match Python for random points") {
    const json geometry = load("geometry.json");
    for (const auto& c : geometry.at("project"))
        CHECK_JSON(point_json(project_target(pt(c.at("camera")), pt(c.at("point")))), c.at("expected"), c.dump());
    for (const auto& c : geometry.at("desktop")) CHECK_JSON(ipt(desktop_cursor(pt(c.at("point")))), c.at("expected"), c.dump());
    for (const auto& c : geometry.at("playfield")) CHECK(in_playfield(pt(c.at("point"))) == c.at("expected").get<bool>());
    for (const auto& c : geometry.at("mean")) CHECK_JSON(point_json(mean_point(pts(c.at("points")))), c.at("expected"), c.dump());
}

TEST_CASE("visible_enemy_group matches Python for random scenes") {
    const json cases = load("geometry.json").at("visible");
    int matched = 0;
    for (const auto& c : cases) {
        const auto visual =
            visible_enemy_group(scene_of(c.at("scene")), pt(c.at("camera")), pts(c.at("group")), pts(c.at("excluded")));
        json actual;
        if (visual) {
            ++matched;
            json bars = json::array();
            for (const auto& bar : visual->bars)
                bars.push_back(json::array({bar.x, bar.y, bar.w, bar.h, bar.anchor.x, bar.anchor.y}));
            actual = json{{"center", point_json(visual->center)},
                          {"position", point_json(visual->position)},
                          {"bars", bars},
                          {"error", visual->association_error}};
        }
        CHECK_JSON(actual, c.at("expected"), c.dump());
    }
    CHECK(matched > 50);
}

TEST_CASE("plan_approach matches Python for random projections, rates and blocked arrows") {
    const json all_approach = load("geometry.json").at("approach");
    for (const auto& c : all_approach) {
        RateTable rates;
        for (const auto& pair : c.at("rates")) rates.push_back({pair[0].get<std::string>(), pair[1].get<double>()});
        std::set<std::string> blocked;
        for (const auto& arrow : c.at("blocked")) blocked.insert(arrow.get<std::string>());
        const auto move = plan_approach(pt(c.at("projected")), rates, blocked, c.at("hold").get<long long>(),
                                        c.at("closer").get<bool>());
        json actual;
        if (move) actual = json::array({move->arrow, move->hold_ms, move->rate ? json(*move->rate) : json()});
        CHECK_JSON(actual, c.at("expected"), c.dump());
    }
}

TEST_CASE("ScreenMapping fit, project and click_target match Python") {
    const json all_fit = load("mapping.json").at("fit");
    for (const auto& c : all_fit) {
        ScreenMapping mapping;
        mapping.y_offset = c.at("y_offset").get<double>();
        for (const auto& s : c.at("samples"))
            mapping.samples.push_back({s[0].get<double>(), s[1].get<double>(), s[2].get<double>(), s[3].get<double>()});
        json fit;
        try {
            mapping.fit();
            fit = json{{"x", json::array({(*mapping.x_coeff)[0], (*mapping.x_coeff)[1], (*mapping.x_coeff)[2]})},
                       {"y", json::array({(*mapping.y_coeff)[0], (*mapping.y_coeff)[1], (*mapping.y_coeff)[2]})},
                       {"max_error", *mapping.max_error}};
        } catch (const DecisionError& error) {
            fit = json{{"error", error.what()}};
            CHECK_FALSE(mapping.x_coeff.has_value());
        }
        CHECK_JSON(fit, c.at("fit"), c.at("samples").dump());
        if (!c.contains("queries")) continue;
        if (c.contains("coeff")) {
            const auto& x = c.at("coeff").at("x");
            const auto& y = c.at("coeff").at("y");
            mapping.x_coeff = std::array<double, 3>{x[0].get<double>(), x[1].get<double>(), x[2].get<double>()};
            mapping.y_coeff = std::array<double, 3>{y[0].get<double>(), y[1].get<double>(), y[2].get<double>()};
        }
        for (const auto& q : c.at("queries")) {
            const double px = q.at("p")[0].get<double>(), py = q.at("p")[1].get<double>();
            const double mx = q.at("m")[0].get<double>(), my = q.at("m")[1].get<double>();
            auto run = [&](auto&& call) -> json {
                try {
                    return ipt(call());
                } catch (const DecisionError& error) {
                    return error.what();
                }
            };
            CHECK_JSON(run([&] { return mapping.project(px, py, mx, my); }), q.at("project"), q.dump());
            CHECK_JSON(run([&] { return mapping.project(px, py, mx, my, false); }), q.at("free"), q.dump());
            CHECK_JSON(run([&] { return mapping.click_target(px, py, mx, my); }), q.at("click"), q.dump());
        }
    }
}

TEST_CASE("CornerCalibration apply matches Python for random record sets") {
    int applied = 0;
    const json all_corner = load("mapping.json").at("corner");
    for (const auto& c : all_corner) {
        CornerCalibration corner;
        corner.load(c.at("records"));
        ScreenMapping mapping;
        mapping.y_offset = 0;
        json actual;
        try {
            corner.apply(mapping);
            ++applied;
            json samples = json::array();
            for (const auto& s : mapping.samples) samples.push_back(json::array({s[0], s[1], s[2], s[3]}));
            actual = json{{"samples", samples},
                          {"x", json::array({(*mapping.x_coeff)[0], (*mapping.x_coeff)[1], (*mapping.x_coeff)[2]})},
                          {"y", json::array({(*mapping.y_coeff)[0], (*mapping.y_coeff)[1], (*mapping.y_coeff)[2]})},
                          {"max_error", *mapping.max_error},
                          {"method", mapping.method}};
        } catch (const DecisionError& error) {
            actual = json{{"error", error.what()}};
        }
        CHECK_JSON(actual, c.at("expected"), c.at("records").dump());
    }
    CHECK(applied > 100);
}

TEST_CASE("battle input composition and validation match Python") {
    const json all_inputs = load("mapping.json").at("inputs");
    for (const auto& c : all_inputs) {
        if (c.at("kind") == "compose") {
            const msg::PointI aim{c.at("aim")[0].get<int>(), c.at("aim")[1].get<int>()};
            CHECK(resolve_start(c.at("first"), c.at("direction").get<int>()) == c.at("start"));
            CHECK(at_aim(c.at("second"), aim) == c.at("at_aim"));
            CHECK(join_steps(c.at("first"), c.at("second")) == c.at("join"));
            continue;
        }
        json actual;
        try {
            validate_battle_inputs(c.at("data"));
        } catch (const DecisionError& error) {
            actual = error.what();
        }
        json expected = c.at("expected");
        if (expected.is_string()) {
            // Python 은 "ValueError: 문구" 로 남겼다. C++ 는 예외 종류 없이 문구만 같다.
            const std::string text = expected.get<std::string>();
            expected = text.substr(text.find(": ") + 2);
        }
        CHECK_JSON(actual, expected, c.at("data").dump());
    }
}

namespace {

json optional_points(const std::optional<msg::PointF>& point) { return point ? point_json(*point) : json(); }

json camera_summary(const BattleCamera& plan) {
    json groups;
    if (plan.groups) {
        groups = json::array();
        for (int slot : *plan.groups) groups.push_back(slot);
    }
    json rates = json::object();
    for (const auto& [arrow, value] : plan.movement_rates()) rates[arrow] = value;
    json pending;
    if (plan.pending_movement)
        pending = json::array({plan.pending_movement->arrow, plan.pending_movement->hold_ms,
                               point_json(plan.pending_movement->before), plan.pending_movement->before_stamp});
    json blocked = json::array();
    for (const auto& arrow : plan.blocked_arrows) blocked.push_back(arrow);
    return json{{"index", plan.index},
                {"started", plan.started},
                {"finished", plan.finished},
                {"direction", plan.direction ? json(*plan.direction) : json()},
                {"groups", groups},
                {"own_center", optional_points(plan.own_center)},
                {"allies", points_json(plan.allies)},
                {"target", optional_points(plan.target)},
                {"approach", optional_points(plan.approach)},
                {"candidate_groups", candidate_groups_json(plan)},
                {"tracked_at", plan.tracked_at},
                {"after", plan.after},
                {"rates", rates},
                {"pending_movement", pending},
                {"blocked", blocked},
                {"hidden_since", plan.hidden_since ? json(*plan.hidden_since) : json()},
                {"home_center", optional_points(plan.home_center)},
                {"retreat_stage",
                 plan.retreat_stage == RetreatStage::None ? json() : json(retreat_stage_name(plan.retreat_stage))},
                {"retreat_attempts", plan.retreat_attempts},
                {"retreat_sent_at", plan.retreat_sent_at},
                {"retreat_input_ok", plan.retreat_input_ok},
                {"last_progress", plan.last_progress},
                {"attack_pending", plan.attack_pending},
                {"attack_sequence", plan.attack_sequence ? *plan.attack_sequence : json()},
                {"attack_started", plan.attack_started},
                {"attack_retries", plan.attack_retries},
                {"attack_returning", plan.attack_returning},
                {"timeout_reason", plan.timeout_reason ? json(*plan.timeout_reason) : json()},
                {"retreat_request_logged", plan.retreat_request_logged},
                {"retreat_at_limit", plan.retreat_at_limit},
                {"search_index", plan.search_index},
                {"center_seen", plan.center_seen},
                {"detail", plan.detail},
                {"last_aim", plan.last_aim},
                {"last_feedback", plan.last_feedback},
                {"battle_deadline", plan.battle_deadline}};
}

}  // namespace

TEST_CASE("BattleCamera replays random battle scenarios exactly like Python") {
    const auto scenarios = load_lines("battle_camera.jsonl");
    REQUIRE(scenarios.size() >= 20);
    int ticks = 0, sequences = 0;
    for (std::size_t n = 0; n < scenarios.size(); ++n) {
        const auto& ops = scenarios[n];
        BattleInputs settings;
        const auto& create = ops.at(0);
        settings.data = create.at("settings");
        const std::optional<double> entered =
            create.at("entered").is_null() ? std::nullopt : std::optional<double>(create.at("entered").get<double>());
        BattleCamera plan(BattleKey{1, 1, 1}, create.at("now").get<double>(), settings, entered);
        for (std::size_t i = 1; i < ops.size(); ++i) {
            const auto& op = ops[i];
            const std::string name = op.at("op");
            const std::string where = "scenario " + std::to_string(n) + " op " + std::to_string(i) + " " + name;
            if (name == "set_pattern") {
                std::vector<int> groups;
                for (const auto& g : op.at("groups")) groups.push_back(g.get<int>());
                plan.set_pattern(op.at("direction").get<int>(), groups, pts(op.at("allies")),
                                 observation_of(op.at("obs")));
            } else if (name == "observe") {
                plan.observe(observation_of(op.at("obs")));
            } else if (name == "finish") {
                if (!op.at("finished_at").is_null()) plan.input_finished_at = op.at("finished_at").get<double>();
                msg::SequenceResult result;
                result.status = op.at("ok").get<bool>() ? msg::SequenceStatus::Completed : msg::SequenceStatus::Failed;
                result.steps_completed = op.at("steps_completed").get<int>();
                for (const auto& r : op.at("reports")) {
                    msg::HidReport report;
                    report.step = r.at("step").get<int>();
                    report.accepted = r.at("accepted").get<bool>();
                    report.pressed = r.at("pressed").get<bool>();
                    result.reports.push_back(report);
                }
                REQUIRE(plan.deliver(op.at("id").get<std::int64_t>(), result));
            } else if (name == "tick") {
                ++ticks;
                const double now = op.at("now").get<double>();
                const auto& expected = op.at("result");
                json actual = json::object();
                bool threw = false;
                try {
                    if (plan.retreat_stage == RetreatStage::Failed && plan.finished && !plan.retry_retreat_at_limit(now)) {
                        actual["skipped"] = true;
                    } else {
                        const auto trigger = plan.retreat_trigger(now);
                        actual["trigger"] = trigger ? json(*trigger) : json();
                        if (trigger && !plan.retreat_request_logged) {
                            plan.timeout_reason = trigger;
                            plan.retreat_request_logged = true;
                        }
                        if (plan.input_running()) {
                            actual["busy"] = true;
                        } else {
                            std::optional<RetreatView> view;
                            if (!op.at("retreat_view").is_null()) {
                                const auto& rv = op.at("retreat_view");
                                const std::string kind = rv.at("view");
                                view = RetreatView{rv.at("stamp").get<double>(),
                                                   kind == "menu"     ? msg::RetreatOverlay::Menu
                                                   : kind == "dialog" ? msg::RetreatOverlay::Dialog
                                                                      : msg::RetreatOverlay::NoOverlay};
                            }
                            const auto sequence =
                                plan.next_sequence(observation_of(op.at("obs")), now, op.at("mouse").get<bool>(),
                                                   op.at("keys").get<bool>(), view, scene_of(op.at("scene")));
                            actual["sequence"] = sequence ? *sequence : json();
                            if (sequence && !sequence->empty()) {
                                ++sequences;
                                plan.input_submitted(expected.at("submitted").get<std::int64_t>());
                                actual["submitted"] = expected.at("submitted");
                            }
                        }
                    }
                } catch (const std::exception& error) {
                    threw = true;
                    INFO(where << " threw " << error.what());
                    CHECK(expected.contains("error"));
                }
                if (!threw) {
                    CHECK_JSON(actual, expected, where);
                }
                if (expected.contains("error")) {
                    CHECK(threw);
                    break;
                }
            }
            if (op.contains("state")) CHECK_JSON(camera_summary(plan), op.at("state"), where);
        }
    }
    CHECK(ticks > 1000);
    CHECK(sequences > 100);
}

namespace {

msg::Phase phase_of(const std::string& name) {
    if (name == "UNKNOWN") return msg::Phase::Unknown;
    if (name == "OFFLINE") return msg::Phase::Offline;
    if (name == "FIELD_READY") return msg::Phase::FieldReady;
    if (name == "FIELD_UNCONFIRMED") return msg::Phase::FieldUnconfirmed;
    if (name == "FIELD_BLOCKED") return msg::Phase::FieldBlocked;
    if (name == "WAITING") return msg::Phase::Waiting;
    if (name == "BATTLE") return msg::Phase::Battle;
    throw std::invalid_argument(name);
}

template <class T>
std::optional<T> opt(const json& value) {
    return value.is_null() ? std::nullopt : std::optional<T>(value.get<T>());
}

msg::StateSnapshot snapshot_of(const json& s) {
    msg::StateSnapshot out;
    out.capture_epoch = s.at("capture_epoch").get<std::uint64_t>();
    out.capturing = s.at("capturing").get<bool>();
    out.connection_closed = s.at("connection_closed").get<bool>();
    out.session = opt<std::int64_t>(s.at("session"));
    out.player = opt<std::uint16_t>(s.at("player"));
    out.phase = phase_of(s.at("phase"));
    out.combat = opt<bool>(s.at("combat"));
    out.combat_epoch = s.at("combat_epoch").get<int>();
    out.field_confirmed = s.at("field_confirmed").get<bool>();
    out.dead = s.at("dead").get<bool>();
    out.checking_whisper = s.at("checking_whisper").get<bool>();
    out.satiety = opt<int>(s.at("satiety"));
    out.ended_until_mono = s.at("ended_until").get<double>();
    out.battle = s.at("battle").get<bool>();
    out.waiting_since = opt<double>(s.at("waiting_since"));
    out.battle_number = s.at("battle_number").get<int>();
    if (!s.at("battle_target").is_null()) {
        const auto& t = s.at("battle_target");
        out.battle_target = msg::BattleTarget{t[0].get<std::uint16_t>(), t[1].get<int>(), t[2].get<int>()};
    }
    for (const auto& e : s.at("entities")) {
        msg::EntitySnapshot entity;
        entity.id = e.at("id").get<std::uint16_t>();
        entity.x = opt<int>(e.at("x"));
        entity.y = opt<int>(e.at("y"));
        entity.seen = e.at("seen").get<double>();
        entity.moved_at = opt<double>(e.at("moved_at"));
        entity.type_code = opt<int>(e.at("type_code"));
        entity.subtype = opt<int>(e.at("subtype"));
        if (!e.at("engagement").is_null()) {
            const auto& g = e.at("engagement");
            entity.engagement = msg::Engagement{opt<std::uint16_t>(g.at("actor")), g.at("stamp").get<double>(),
                                                g.at("hold_s").get<double>()};
        }
        entity.wait_signal_at = opt<double>(e.at("wait_signal_at"));
        entity.paired_signal_at = opt<double>(e.at("paired_signal_at"));
        out.entities.push_back(entity);
    }
    return out;
}

json type_json(const std::optional<MonsterType>& type) {
    if (!type) return json();
    return json::array({type->type_code, type->subtype ? json(*type->subtype) : json()});
}

json hunter_summary(const Hunter& h) {
    json action;
    if (h.field_action) {
        static const char* names[] = {"mode", "prepare", "feed", "recovery"};
        action = json::array({names[static_cast<int>(h.field_action->kind)],
                              h.field_action->kind == FieldAction::Kind::Prepare ? json(h.field_action->epoch) : json()});
    }
    return json{{"enabled", h.enabled},
                {"reason", h.reason},
                {"next_click", h.next_click},
                {"next_candidate_log", h.next_candidate_log},
                {"target_id", h.target_id ? json(*h.target_id) : json()},
                {"target_type", type_json(h.target_type)},
                {"last_clicked_type", type_json(h.last_clicked_type)},
                {"last_confirmed_battle", h.last_confirmed_battle ? json(*h.last_confirmed_battle) : json()},
                {"field_idle_since", h.field_idle_since ? json(*h.field_idle_since) : json()},
                {"observed_battle", h.observed_battle ? json(*h.observed_battle) : json()},
                {"min_satiety", h.min_satiety},
                {"field_action", action},
                {"mode_next", h.mode_next},
                {"mode_setup_after", h.mode_setup_after},
                {"prepared_epoch", h.prepared_epoch ? json(*h.prepared_epoch) : json()},
                {"satiety_chance", h.satiety_chance},
                {"has_future", h.has_future()}};
}

}  // namespace

TEST_CASE("Hunter replays random field scenarios exactly like Python") {
    const auto scenarios = load_lines("hunter.jsonl");
    REQUIRE(scenarios.size() >= 20);
    const json satiety = satiety_file();
    int ticks = 0, submissions = 0, clicks = 0;
    for (std::size_t n = 0; n < scenarios.size(); ++n) {
        const auto& ops = scenarios[n];
        FakePort port;
        FixedRandom random;
        Hunter hunter(port, random);
        hunter.satiety_file = satiety;
        const auto& create = ops.at(0);
        ScreenMapping mapping;
        mapping.y_offset = create.at("mapping").at("y_offset").get<double>();
        if (!create.at("mapping").at("x").is_null()) {
            const auto& x = create.at("mapping").at("x");
            const auto& y = create.at("mapping").at("y");
            mapping.x_coeff = std::array<double, 3>{x[0].get<double>(), x[1].get<double>(), x[2].get<double>()};
            mapping.y_coeff = std::array<double, 3>{y[0].get<double>(), y[1].get<double>(), y[2].get<double>()};
        }
        hunter.enabled = create.at("enabled").get<bool>();
        hunter.min_satiety = create.at("min_satiety").get<int>();
        for (std::size_t i = 1; i < ops.size(); ++i) {
            const auto& op = ops[i];
            const std::string name = op.at("op");
            const std::string where = "scenario " + std::to_string(n) + " op " + std::to_string(i) + " " + name;
            INFO(where);
            if (name == "stop") {
                const int before = port.cancelled;
                hunter.stop();
                CHECK(port.cancelled - before == op.at("cancels").get<int>());
            } else if (name == "enable") {
                hunter.enabled = true;
                hunter.min_satiety = op.at("min_satiety").get<int>();
            } else if (name == "result") {
                msg::SequenceResult result;
                result.status = status_of(op.at("status"));
                result.error = op.at("error").is_null() ? std::string() : op.at("error").get<std::string>();
                for (const auto& r : op.at("reports")) {
                    msg::HidReport report;
                    report.accepted = r.at("accepted").get<bool>();
                    report.channel = r.at("channel").get<std::string>();
                    report.cpu = r.at("cpu").get<int>();
                    report.end_ms = r.at("end_ms").get<double>();
                    report.pressed = r.at("pressed").get<bool>();
                    report.start_ms = r.at("start_ms").get<double>();
                    report.step = r.at("step").get<int>();
                    result.reports.push_back(report);
                }
                result.step_timings = op.at("step_timings");
                REQUIRE(hunter.deliver(op.at("id").get<std::int64_t>(), result));
            } else if (name == "tick") {
                ++ticks;
                const auto state = snapshot_of(op.at("state"));
                HidReadiness status;
                status.running = true;
                status.keyboard = op.at("status").at("keyboard").get<bool>();
                status.absolute_mouse = op.at("status").at("absolute_mouse").get<bool>();
                random.expected = std::deque<json>(op.at("draws").begin(), op.at("draws").end());
                random.mismatches.clear();
                const std::size_t calls_before = port.calls.size();
                const int cancels_before = port.cancelled;
                std::optional<std::string> message;
                bool threw = false;
                try {
                    message = hunter.tick(state, mapping, status, op.at("now").get<double>(), op.at("mono").get<double>());
                } catch (const std::exception& error) {
                    threw = true;
                    INFO("threw " << error.what());
                    CHECK(op.contains("error"));
                }
                if (!threw) CHECK_JSON(message ? json(*message) : json(), op.at("message"), where);
                CHECK(random.mismatches.empty());
                CHECK(random.expected->empty());
                json submitted = json::array();
                for (std::size_t k = calls_before; k < port.calls.size(); ++k) {
                    submitted.push_back(json{{"steps", port.calls[k].steps}, {"jitter", port.calls[k].jitter}});
                    ++submissions;
                    if (port.calls[k].steps.at(0).contains("goto") && port.calls[k].steps.size() == 3) ++clicks;
                }
                CHECK_JSON(submitted, op.at("submitted"), where);
                CHECK(port.cancelled - cancels_before == op.at("cancels").get<int>());
                CHECK_JSON(hunter_summary(hunter), op.at("hunter"), where);
            }
        }
    }
    CHECK(ticks > 1000);
    CHECK(submissions > 100);
    CHECK(clicks > 5);
}
