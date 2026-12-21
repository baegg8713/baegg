/*
 * [파일 개요] src/decide/battle_camera.cpp
 * (앱으로서 설명) 전투 자동 진행(BattleCamera)의 구현이다. 큰 흐름은 next_sequence 한 함수에 번호 주석 1)~8) 로 나뉘어 있다.
 *   보조 함수: plan_view_move(대상 점이 흰 사각형 안에 들 화살표·시간), opening_sequence(시작 직후 이동), observe(미니맵 부대 추적), measure_movement(화살표 속도 학습),
 *   next_retreat(퇴각 단계 진행·재시도), remaining_attack_steps(실패한 공격의 남은 단계만 재전송).
 * (개발지식을 위한 설명) Python 판(legacy/pi_app/battle_camera.py)을 한 줄씩 옮긴 코드라, Python 결과와 같아야 하는 곳은
 *   py_dist·py_median·py_round(pyfmt.hpp) 같은 Python 호환 함수를 쓴다. tests/decide/test_golden.cpp 가 Python 결과와 비교한다.
 */
// 전투 상태 기계 구현입니다(battle_camera.hpp 설명 참고).
#include "decide/battle_camera.hpp"

#include <algorithm>  // (언어/문법 설명) <algorithm>: std::min/max/sort/stable_sort/find/find_if/clamp 등 범용 알고리즘.
#include <cmath>  // (언어/문법 설명) <cmath>: std::fabs(실수 절댓값) 등 수학 함수.
#include <cstdlib>
#include <iterator>
#include <tuple>

#include "common/battle_color.hpp"
#include "common/screen_geometry.hpp"
#include "decide/battle_inputs.hpp"
#include "decide/color_aim.hpp"
#include "decide/errors.hpp"
#include "decide/geometry.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

using nlohmann::json;  // (언어/문법 설명) using 선언: nlohmann::json 을 이 네임스페이스 안에서 json 으로 바로 부른다.

namespace {

// Arrow 는 화살표 키 → (미니맵 축 0=x·1=y, 흰 사각형 중심이 움직이는 부호)입니다(Python ARROW_AXES, 같은 순서).
// 이동량 측정과 방향 선택에 같은 표를 쓴다.
/*
 * (앱으로서 설명) 화살표 키를 누르면 게임 시점이 움직이고, 미니맵의 흰 사각형(현재 화면 범위)도 같이 움직인다.
 *   예: "right" 를 누르면 흰 사각형 중심의 x(axis 0)가 + 방향(sign 1)으로 움직인다.
 * (언어/문법 설명) constexpr 배열 kArrows 는 컴파일 시간에 만들어지는 읽기 전용 표다. 중괄호 집합 초기화로 struct 를 채운다.
 */
struct Arrow {
    const char* name;
    int axis;
    int sign;
};
constexpr Arrow kArrows[] = {{"right", 0, 1}, {"left", 0, -1}, {"down", 1, 1}, {"up", 1, -1}};

// arrow_info 는 화살표 이름의 축·부호를 찾습니다(모르는 이름은 Python KeyError 문구의 DecisionError).
// 설정·측정이 같은 표(kArrows)를 쓰게 이름으로 찾는 곳을 하나로 둔다.
const Arrow& arrow_info(const std::string& name) {
    for (const auto& arrow : kArrows)
        if (name == arrow.name) return arrow;
    throw DecisionError("'" + name + "'");
}

// axis_of 는 점의 축 값(0=x, 1=y)입니다.
// Python 이 튜플 인덱스로 축을 고르던 계산을 그대로 옮기려고 둡니다.
double axis_of(const msg::PointF& point, int axis) { return axis == 0 ? point.x : point.y; }

// movement_rate 는 화살표의 학습 속도를 돌려주고, 없으면(또는 0 이면) 같은 축 반대 화살표 값을 씁니다.
// 반대 방향도 속도가 같다고 보고 아직 눌러 보지 않은 방향도 진척을 추정하게 한다.
/*
 * (언어/문법 설명) 구조적 바인딩(structured binding, C++17): for (const auto& [key, value] : rates) 는 pair 의 first/second 를 이름으로 꺼낸다.
 *   std::nullopt 는 "값 없음" optional 을 돌려줄 때 쓰는 상수다.
 */
std::optional<double> movement_rate(const RateTable& rates, const std::string& arrow) {
    for (const auto& [key, value] : rates)
        if (key == arrow && value != 0) return value;
    const Arrow& info = arrow_info(arrow);
    for (const auto& candidate : kArrows) {
        if (candidate.axis != info.axis || candidate.sign != -info.sign) continue;
        for (const auto& [key, value] : rates)
            if (key == candidate.name) return value;
    }
    return std::nullopt;
}

// has_command 는 단계가 names 중 하나의 명령을 갖는지입니다(Python set.intersection(step)).
// 단계가 dict 가 아니어도 예외 없이 false 로 다뤄, 사용자 설정이 깨져도 판단이 멈추지 않게 한다.
// (언어/문법 설명) std::initializer_list<const char*>: 호출할 때 {"a","b"} 처럼 중괄호 목록을 그대로 넘길 수 있게 하는 매개변수 타입.
bool has_command(const json& step, std::initializer_list<const char*> names) {
    if (!step.is_object()) return false;
    for (const char* name : names)
        if (step.contains(name)) return true;
    return false;
}

// profile_moves 는 축별 부호 있는 시간(오른쪽·아래 +)을 화살표 누름 목록으로 바꿉니다(kMinPanMs 미만인 축은 뺀다).
// 이동 시간 표 값과, 시작 시퀀스 화살표를 뺀 나머지를 같은 방식으로 입력으로 만들려고 둔다. rate 는 진단·측정용 학습 속도다.
std::vector<ApproachMove> profile_moves(long long h_signed_ms, long long v_signed_ms, const RateTable& rates) {
    std::vector<ApproachMove> moves;
    for (const auto& [value, horizontal] : {std::pair{h_signed_ms, true}, std::pair{v_signed_ms, false}}) {
        const long long hold = std::min(std::llabs(value), kMaxPanMs);
        if (hold < kMinPanMs) continue;
        const std::string arrow = horizontal ? (value > 0 ? "right" : "left") : (value > 0 ? "down" : "up");
        moves.push_back(ApproachMove{arrow, hold, movement_rate(rates, arrow)});
    }
    return moves;
}

}  // namespace

const char* retreat_stage_name(RetreatStage stage) {
    // (언어/문법 설명) enum class 의 모든 값을 case 로 다루면 컴파일러(-Wall 의 -Wswitch)가 값 누락을 경고해 준다. None 은 빈 문자열로 떨어진다.
    switch (stage) {
        case RetreatStage::Open: return "open";
        case RetreatStage::Click: return "click";
        case RetreatStage::Confirm: return "confirm";
        case RetreatStage::Failed: return "failed";
        case RetreatStage::None: break;
    }
    return "";
}

// (앱으로서 설명) 화살표 펄스: keydown → hold_ms 대기 → keyup. 누르는 시간이 길수록 시점이 더 멀리 움직인다.
json arrow_pulse(const std::string& arrow, long long hold_ms) {
    return json::array({json{{"keydown", arrow}}, json{{"wait", hold_ms}}, json{{"keyup", arrow}}});
}

json arrow_press(const std::vector<ApproachMove>& moves) {
    if (moves.size() == 1) return arrow_pulse(moves[0].arrow, moves[0].hold_ms);
    if (moves.size() != 2) throw DecisionError("arrow_press needs one or two arrows");
    // 긴 쪽(first)을 먼저 누르고 간격 뒤 짧은 쪽(second)을 눌러 짧은 쪽을 먼저 뗀다. 긴 쪽 누름 시간은 간격을 포함한다.
    const bool ordered = moves[0].hold_ms >= moves[1].hold_ms;
    const ApproachMove& first = ordered ? moves[0] : moves[1];
    const ApproachMove& second = ordered ? moves[1] : moves[0];
    const long long rest = std::max(1LL, first.hold_ms - kArrowChordGapMs - second.hold_ms);
    return json::array({json{{"keydown", first.arrow}}, json{{"wait", kArrowChordGapMs}}, json{{"keydown", second.arrow}},
                        json{{"wait", second.hold_ms}}, json{{"keyup", second.arrow}}, json{{"wait", rest}},
                        json{{"keyup", first.arrow}}});
}

std::vector<ApproachMove> arrow_holds(const json& steps) {
    std::vector<ApproachMove> holds;
    std::vector<std::pair<std::string, long long>> down;  // 누르고 있는 화살표와 누른 시각(ms)
    long long now = 0;
    for (const auto& step : steps) {
        if (!step.is_object() || step.size() != 1) continue;
        const std::string command = step.begin().key();
        const json& value = step.begin().value();
        if (command == "wait" && value.is_number_integer()) {
            now += value.get<long long>();
            continue;
        }
        if (!value.is_string()) continue;
        const std::string key = value.get<std::string>();
        const bool arrow = std::any_of(std::begin(kArrows), std::end(kArrows), [&](const Arrow& a) { return key == a.name; });
        if (!arrow) continue;
        if (command == "keydown") {
            down.push_back({key, now});
        } else if (command == "keyup") {
            auto it = std::find_if(down.begin(), down.end(), [&](const auto& item) { return item.first == key; });
            if (it == down.end()) continue;
            const long long held = now - it->second;
            down.erase(it);
            auto hold = std::find_if(holds.begin(), holds.end(), [&](const ApproachMove& m) { return m.arrow == key; });
            if (hold == holds.end()) holds.push_back(ApproachMove{key, held, std::nullopt});
            else hold->hold_ms += held;
        }
    }
    // 누른 시간이 0 인 화살표는 시점을 움직이지 않으므로 측정·예측에서 뺀다.
    holds.erase(std::remove_if(holds.begin(), holds.end(), [](const ApproachMove& m) { return m.hold_ms <= 0; }), holds.end());
    return holds;
}

/*
 * (앱으로서 설명) 미니맵에서 대상 부대 점들이 흰 사각형(현재 화면) 안쪽(사방 margin 여유를 뺀 영역)에 들어오도록 시점을 옮길 양을 축마다 구한다.
 *   옮길 양(미니맵 px) / 학습 속도(px/ms) = 누를 시간. 한 축 속도만 알면 배율 비로 다른 축을 추정하고, 아무것도 모르면 설정 pan_ms 로 한 번 재 본다.
 * (개발지식을 위한 설명) 축마다 "시점을 need 만큼 옮기면 점 구간 [low, high] 가 [c+need-inner, c+need+inner] 에 든다" 는
 *   need 의 허용 구간 [need_min, need_max] 를 구하고, 0 이 그 안이면 이동이 필요 없다. 밖이면 경계보다 inner/2 더 안쪽을 노린다.
 */
std::vector<ApproachMove> plan_view_move(const msg::PointF& camera, const std::vector<msg::PointF>& points,
                                         const RateTable& rates, const std::set<std::string>& blocked,
                                         const ViewMoveInput& input) {
    std::vector<ApproachMove> moves;
    if (points.empty()) return moves;
    const double margin = std::clamp(input.margin, 0.0, 0.45);
    const double halves[2] = {common::kViewportBoxWidth / 2.0, common::kViewportBoxHeight / 2.0};
    for (int axis = 0; axis < 2; ++axis) {
        double low = axis_of(points[0], axis), high = low;
        for (const auto& point : points) {
            low = std::min(low, axis_of(point, axis));
            high = std::max(high, axis_of(point, axis));
        }
        const double inner = halves[axis] * (1 - 2 * margin);
        // 부대가 안쪽 영역보다 넓으면 전부 넣을 수 없으므로 부대 중앙만 넣는다.
        if (high - low > 2 * inner) low = high = (low + high) / 2;
        const double origin = axis_of(camera, axis);
        const double need_min = high - origin - inner;
        const double need_max = low - origin + inner;
        double need = 0;
        if (need_min > 0) need = std::min(need_min + inner / 2, need_max);
        else if (need_max < 0) need = std::max(need_max - inner / 2, need_min);
        if (std::fabs(need) < kMinMovement) continue;
        const char* name = axis == 0 ? (need > 0 ? "right" : "left") : (need > 0 ? "down" : "up");
        // 막힌 방향(맵 끝)은 눌러도 움직이지 않으므로 누르지 않는다. 그 축은 지금 위치에서 체력바를 기다린다.
        if (blocked.count(name)) continue;
        auto rate = movement_rate(rates, name);
        if (!rate) {
            // 화면 px 로 본 스크롤 속도가 가로·세로 같다고 보고, 다른 축 속도를 배율 비로 바꿔 추정한다.
            const auto other = movement_rate(rates, axis == 0 ? "down" : "right");
            if (other && input.axis_ratio > 0) rate = axis == 0 ? *other / input.axis_ratio : *other * input.axis_ratio;
        }
        const long long hold = rate && *rate > 0
            ? std::clamp(std::llround(std::fabs(need) / *rate), kMinPanMs, kMaxPanMs)
            : input.probe_ms;
        moves.push_back(ApproachMove{name, hold, rate});
    }
    return moves;
}

/*
 * (앱으로서 설명) 전투 시작 시각(진입 패킷 시각이 있으면 그것, 없으면 지금)부터 16초 뒤를 퇴각 제한 시각으로, 정체 감시 기준을 시작 시각으로 둔다.
 * (언어/문법 설명) 매개변수 이름 key_ 는 멤버 key 와 구분하려는 것. ": key(key_), settings_(settings)" 가 멤버 초기화 목록이다.
 *   참조 멤버(settings_)는 반드시 초기화 목록에서 묶어야 한다(본문에서 대입 불가).
 */
BattleCamera::BattleCamera(BattleKey key_, double now, const BattleInputs& settings, std::optional<double> entered_at,
                           const CameraProfiles* profiles)
    : key(key_), color_mode(common::is_color_mode(settings.data)), profiles_(profiles), settings_(settings) {
    const double base = entered_at ? *entered_at : now;
    battle_deadline = base + kBattleLimitSeconds;
    last_progress = base;
}

CandidateGroup* BattleCamera::group(int slot) {
    for (auto& [key_slot, value] : candidate_groups)
        if (key_slot == slot) return &value;  // (언어/문법 설명) &value: 벡터 안 요소의 주소를 돌려준다. 벡터가 재할당되면 무효가 되므로 바로 쓰고 오래 들고 있지 않는다.
    return nullptr;
}

/*
 * (앱으로서 설명) 배치(pattern)가 확정되면 공격 순서를 정한다. 예: 내 방향이 6시, 상대가 3·9·12시면
 *   6시에서 시계 방향 거리(offset)로 정렬하되 정반대(offset 6 = 12시)는 맨 뒤로 → [9, 3, 12].
 *   그리고 시작 프레임의 미니맵 점으로 내 부대 중심(own_center)과 상대 부대별 추적 기록(candidate_groups)을 만든다.
 * (개발지식을 위한 설명) ((slot - me) % 12 + 12) % 12 는 음수 나머지를 0~11 로 맞추는 모듈러 연산 관용구다(C++ 의 % 는 음수를 돌려줄 수 있다).
 */
void BattleCamera::set_pattern(int me, const std::vector<int>& slots, const std::vector<msg::PointF>& allies_in,
                               const std::optional<Observation>& observation) {
    direction = me;
    std::vector<int> remaining;
    for (int slot : {3, 6, 9, 12})  // (언어/문법 설명) {3, 6, 9, 12} 초기화 목록을 범위 for 로 돈다. std::find 는 [begin, end) 에서 값을 찾고 못 찾으면 end 를 돌려준다.
        if (std::find(slots.begin(), slots.end(), slot) != slots.end() && slot != me) remaining.push_back(slot);
    auto offset = [me](int slot) { return ((slot - me) % 12 + 12) % 12; };  // (언어/문법 설명) 람다 [me](int slot){...}: 지역 변수 me 를 값으로 캡처하는 이름 없는 함수 객체.
    std::stable_sort(remaining.begin(), remaining.end(), [&](int a, int b) {  // (언어/문법 설명) std::stable_sort: 같은 키끼리는 원래 순서를 유지하는 정렬. [&] 는 바깥 변수(offset)를 참조로 캡처한다.
        return std::make_tuple(offset(a) == 6, offset(a)) < std::make_tuple(offset(b) == 6, offset(b));
    });
    groups = remaining;
    if (!observation) return;
    tracked_at = observation->stamp;
    home_center = observation->center;
    center_seen = observation->center.has_value();
    if (color_mode) {
        // 첫 대상의 이동 시간 표는 배치 확정 프레임의 시야에서 잰다(시작 시퀀스 화살표까지 포함한 이동).
        color_approach.origin = observation->center;
        fuse(*observation);
    }
    auto opening = [&](int slot) -> std::vector<msg::PointF> {  // (언어/문법 설명) -> std::vector<msg::PointF>: 람다의 반환 타입을 명시(return {} 가 빈 벡터임을 알게 하려고).
        for (const auto& [sector, points] : observation->groups)
            if (sector == slot) return points;
        return {};
    };
    allies = !allies_in.empty() ? allies_in : opening(me);
    // 내 부대 점이 없으면 조준 기준을 못 정하므로 후보군도 만들지 않는다.
    if (allies.empty()) return;
    own_center = mean_point(allies);  // (언어/문법 설명) mean_point 는 geometry.hpp 의 점들 평균 함수.
    // 색상 식별 모드의 조준 기준점은 이 순간의 아군 중심(이상치 제외)으로 고정한다. 몇 명만 움직여도 기준이 흔들리지 않게.
    if (color_mode) ally_anchor = robust_center(allies);
    for (int slot : *groups) {
        const auto points = opening(slot);
        if (!points.empty()) candidate_groups.push_back({slot, CandidateGroup{points, mean_point(points), points, points}});  // (언어/문법 설명) push_back({slot, CandidateGroup{...}}): 중괄호로 pair<int, CandidateGroup> 를 바로 만든다.
    }
}

/*
 * (앱으로서 설명) 새 프레임의 미니맵 점들을 "어느 부대의 점인가"로 다시 배정해 부대를 따라간다.
 *   각 점에 대해 부대(상대 부대들 + 내 부대)의 직전 점들 중 가장 가까운 거리를 구해 순위를 매기고,
 *   18px(kGroupTrackRadius)보다 멀면 버리고, 1·2위 차이가 0.75px 미만이면 애매하다고 보고 판독기가 준 방향 구역으로만 판정한다.
 *   점을 받은 부대는 reference(마지막 점)와 guide(평균 위치)를 갱신한다. 점을 못 받은 부대는 직전 기록을 유지한다.
 * (개발지식을 위한 설명) 최근접 이웃(nearest neighbor) 배정 + 모호성 마진. 간단하지만 부대가 방향 구역 경계를 넘을 때 끊기지 않는다.
 * (언어/문법 설명) const std::vector<...>* 포인터를 모아 두는 것은 복사 없이 여러 벡터를 가리키기 위해서다.
 */
void BattleCamera::observe(const std::optional<Observation>& observation) {
    if (!observation) return;
    if (observation->stamp <= tracked_at) return;
    tracked_at = observation->stamp;
    if (color_mode) fuse(*observation);
    center_seen = center_seen || observation->center.has_value();
    if (!home_center) home_center = observation->center;
    if (candidate_groups.empty()) return;
    // 내 부대도 기준에 넣어 내 점이 상대 부대로 잘못 배정되지 않게 한다.
    std::vector<std::pair<int, const std::vector<msg::PointF>*>> references;
    for (const auto& [slot, value] : candidate_groups) references.push_back({slot, &value.reference});
    const int me = direction.value_or(0);  // (언어/문법 설명) optional::value_or(0): 값이 있으면 그 값, 없으면 0.
    references.push_back({me, &allies});
    std::vector<std::pair<int, std::vector<msg::PointF>>> seen;
    for (const auto& [slot, cloud] : references) seen.push_back({slot, {}});
    auto seen_for = [&](int slot) -> std::vector<msg::PointF>& {  // (언어/문법 설명) 참조를 돌려주는 람다(-> std::vector<msg::PointF>&): 돌려받은 벡터에 바로 push_back 할 수 있다.
        for (auto& [key_slot, points] : seen)
            if (key_slot == slot) return points;
        throw DecisionError(std::to_string(slot));
    };
    for (const auto& [sector, points] : observation->groups) {
        for (const auto& point : points) {
            // 각 부대 기준 점들 중 가장 가까운 점까지의 거리로 부대를 줄 세운다(동점이면 방향 번호가 작은 쪽).
            std::vector<std::pair<double, int>> ranked;
            for (const auto& [slot, cloud] : references) {
                if (cloud->empty()) throw DecisionError("min() iterable argument is empty");
                double nearest = py_dist(point, (*cloud)[0]);
                for (std::size_t i = 1; i < cloud->size(); ++i) nearest = std::min(nearest, py_dist(point, (*cloud)[i]));
                ranked.push_back({nearest, slot});
            }
            std::sort(ranked.begin(), ranked.end());  // (언어/문법 설명) pair 의 기본 < 비교로 (거리, 방향) 순 정렬 → 동점이면 방향 번호가 작은 쪽이 앞.
            const auto [nearest, owner] = ranked[0];  // (언어/문법 설명) const auto [nearest, owner] = ranked[0]; 구조적 바인딩으로 pair 를 두 변수로 나눈다(복사).
            if (nearest > kGroupTrackRadius) continue;
            std::vector<int> nearby;
            for (const auto& [distance, slot] : ranked)
                if (distance - nearest < kGroupAssignmentMargin) nearby.push_back(slot);
            // 후보가 하나면 그 부대로, 여럿이면 점이 있는 방향 구역이 후보에 있을 때만 그 구역 부대로 준다.
            const bool sector_nearby = std::find(nearby.begin(), nearby.end(), sector) != nearby.end();
            if (nearby.size() == 1 || sector_nearby) seen_for(nearby.size() == 1 ? owner : sector).push_back(point);
        }
    }
    const auto& mine = seen_for(me);
    if (!mine.empty()) allies = mine;
    for (auto& [slot, value] : candidate_groups) {
        value.points = seen_for(slot);
        if (!value.points.empty()) {
            value.reference = value.points;
            value.guide = mean_point(value.points);
        }
    }
}

// (언어/문법 설명) std::vector<double>(samples.begin(), samples.end()): 반복자 범위로 deque 를 vector 로 복사해 중앙값 함수에 넘긴다.
RateTable BattleCamera::movement_rates() const {
    RateTable out;
    for (const auto& [arrow, samples] : rates)
        out.push_back({arrow, py_median(std::vector<double>(samples.begin(), samples.end()))});
    return out;
}

/*
 * (앱으로서 설명) 화살표를 누르기 전(pending.before)과 뒤(center)의 흰 사각형 중심을 비교해 화살표(축)마다 실제 이동량을 잰다.
 *   누른 축으로 0.75px 이상 움직였으면 유효, 그중 2px 이상이면 속도(px/ms)를 그 화살표의 최근 3개 표본에 넣는다.
 *   움직이지 않은 채 0.24초(kNoMovementTimeout)가 지나면 그 화살표를 "막힘(blocked)"으로 기록한다(맵 가장자리 등).
 *   대상 쪽으로 가까워졌으면 진척으로 보고 정체 감시 기준(last_progress)을 미룬다. 측정 결과는 진단용 last_feedback JSON 에 남긴다.
 * (개발지식을 위한 설명) 피드백 기반 보정: 고정 속도 상수 대신 실제 게임 반응을 관찰해 학습하므로 PC 성능·게임 설정 차이에 적응한다.
 */
bool BattleCamera::measure_movement(double stamp, const msg::PointF& center) {
    const PendingMovement pending = *pending_movement;  // (언어/문법 설명) *pending_movement: optional 의 값을 꺼낸다(값이 없으면 미정의 동작이라, 호출하는 쪽이 있을 때만 부른다).
    const msg::PointF delta{center.x - pending.before.x, center.y - pending.before.y};
    // 화살표마다 누른 축으로 kMinMovement 이상 움직였는지 본다. 하나만 눌렀으면 다른 축 흔들림이 max(3px, 이동량의 절반) 이하여야 한다.
    std::vector<double> movements;
    std::vector<bool> usable;
    for (const auto& move : pending.moves) {
        const Arrow& info = arrow_info(move.arrow);
        const double movement = axis_of(delta, info.axis) * info.sign;
        movements.push_back(movement);
        usable.push_back(movement >= kMinMovement &&
                         (pending.moves.size() > 1 || std::fabs(axis_of(delta, 1 - info.axis)) <= std::max(3.0, movement * .5)));
    }
    const bool all_usable = std::all_of(usable.begin(), usable.end(), [](bool value) { return value; });
    const bool any_usable = std::any_of(usable.begin(), usable.end(), [](bool value) { return value; });
    // 시작 시퀀스의 화살표는 속도를 배울 기회일 뿐이라 기다리지 않는다(대상이 이미 보이면 바로 공격해야 한다).
    if (!all_usable && !pending.opening && stamp < after + kNoMovementTimeout) return false;
    // 어느 방향이든 움직였으면 이전 막힘 기록은 지형이 바뀐 것으로 보고 지운다.
    if (any_usable) blocked_arrows.clear();
    std::optional<double> first_sample;
    for (std::size_t i = 0; i < pending.moves.size(); ++i) {
        const ApproachMove& move = pending.moves[i];
        if (usable[i]) {
            // 짧은 이동은 JPEG 흔들림 비중이 커서 속도로 배우지 않는다(움직였다는 사실만 쓴다).
            if (movements[i] < kMinLearnMovement) continue;
            const double sample = movements[i] / static_cast<double>(move.hold_ms);
            if (i == 0) first_sample = sample;
            auto it = std::find_if(rates.begin(), rates.end(), [&](const auto& item) { return item.first == move.arrow; });  // (언어/문법 설명) std::find_if: 조건(람다)이 참인 첫 요소의 반복자. 람다 매개변수의 auto 는 C++14 제네릭 람다.
            if (it == rates.end()) {
                rates.push_back({move.arrow, {}});
                it = rates.end() - 1;  // (언어/문법 설명) rates.end() - 1: 방금 push_back 한 마지막 요소를 가리키는 반복자(vector 반복자는 산술이 된다).
            }
            it->second.push_back(sample);
            if (it->second.size() > 3) it->second.pop_front();  // (언어/문법 설명) pop_front: deque 의 맨 앞(가장 오래된 표본)을 지운다.
        } else if (!pending.opening &&
                   (!move.rate || *move.rate * static_cast<double>(move.hold_ms) >= kMinLearnMovement)) {
            // 충분히 움직였어야 할 누름이 안 움직였을 때만 막힘(맵 끝)으로 본다. 예상 이동이 1px 남짓이면 흔들림에 묻힐 수 있다.
            blocked_arrows.insert(move.arrow);
        }
    }
    CandidateGroup* target_group =
        groups && !groups->empty() && index < groups->size() ? group((*groups)[index]) : nullptr;
    // 대상 안내점에 kMinMovement 이상 가까워졌을 때만 진척으로 쳐서 정체 감시를 미룬다.
    if (any_usable && target_group &&
        py_dist(pending.before, target_group->guide) - py_dist(center, target_group->guide) >= kMinMovement)
        last_progress = std::max(stamp, last_progress);
    json rates_json = json::object();
    for (const auto& [arrow, value] : movement_rates()) rates_json[arrow] = value;
    json moves = json::array();
    for (std::size_t i = 0; i < pending.moves.size(); ++i)
        moves.push_back(json{{"arrow", pending.moves[i].arrow},
                             {"hold_ms", pending.moves[i].hold_ms},
                             {"movement_px", movements[i]},
                             {"usable", usable[i]}});
    const ApproachMove& first = pending.moves.front();
    last_feedback = json{{"arrow", first.arrow},
                         {"hold_ms", first.hold_ms},
                         {"moves", moves},
                         {"before", point_json(pending.before)},
                         {"after", point_json(center)},
                         {"delta", point_json(delta)},
                         {"before_requested_at", pending.before_stamp},
                         {"after_requested_at", stamp},
                         {"sample_px_per_ms", first_sample ? json(*first_sample) : json()},  // (언어/문법 설명) json() 은 null 값. 표본이 없으면 JSON 에 null 로 기록된다.
                         {"rates_px_per_ms", rates_json},
                         {"sample_px_per_press", usable[0] ? json(movements[0]) : json()}};
    ++feedback_serial;
    pending_movement.reset();  // (언어/문법 설명) optional::reset(): 값을 비운다(nullopt 대입과 같음).
    return true;
}

/*
 * (앱으로서 설명) 퇴각 단계 시퀀스가 마우스·키보드 중 무엇을 쓰는지 보고, 필요한 BLE 장치가 연결됐는지 확인한다.
 * (언어/문법 설명) json::at(key) 는 키가 없으면 예외를 던진다(operator[] 와 달리 없는 키를 만들지 않는다).
 */
bool BattleCamera::retreat_input_ready(RetreatStage stage, bool mouse_ready, bool keys_ready) const {
    const json& steps = settings_.data.at("retreat").at(retreat_stage_name(stage));
    bool mouse = false, keys = false;
    for (const auto& step : steps) {
        if (!step.is_object() || step.empty()) continue;
        // 각 단계의 첫 명령 이름만 본다(Python next(iter(step))).
        const std::string command = step.begin().key();
        if (command == "goto" || command == "click" || command == "mousedown" || command == "mouseup") mouse = true;
        if (command == "keyboard" || command == "keyboard_string" || command == "keydown" || command == "keyup")
            keys = true;
    }
    return (mouse_ready || !mouse) && (keys_ready || !keys);  // (언어/문법 설명) (A || !needA) && (B || !needB): "필요한 장치는 모두 준비됨" 을 논리식으로 표현.
}

/*
 * (앱으로서 설명) 전투 진행을 끝내고 퇴각 1단계(Esc 로 메뉴 열기)를 시작한다. 퇴각 장치가 아직 없으면 끝내지 않고 다음 주기에 다시 시도한다.
 */
std::optional<json> BattleCamera::finish(const std::string& reason, double now, bool mouse_ready, bool keys_ready) {
    if (!retreat_input_ready(RetreatStage::Open, mouse_ready, keys_ready)) {
        detail = reason + " · 퇴각 입력 장치 연결 대기";
        return std::nullopt;
    }
    finished = true;
    retreat_at_limit = retreat_at_limit || now >= battle_deadline;
    attack_pending = false;
    pending_movement.reset();
    return send_retreat_step(RetreatStage::Open, now, reason);
}

// (앱으로서 설명) 16초 전에 일찍 시작한 퇴각이 실패(Failed)했다면, 16초가 되는 순간 퇴각을 한 번 더 시작하도록 상태를 되돌린다.
bool BattleCamera::retry_retreat_at_limit(double now) {
    if (retreat_stage != RetreatStage::Failed || retreat_at_limit || now < battle_deadline) return false;
    finished = false;
    timeout_reason = "전투 진입 후 " + std::to_string(static_cast<int>(kBattleLimitSeconds)) + "초 경과 · 퇴각 재시도";
    retreat_request_logged = false;
    return true;
}

// (개발지식을 위한 설명) 단계별 재시도 카운터: 같은 단계를 다시 보내면 +1, 새 단계면 1 로 초기화. 최대 kRetreatAttempts(2)회.
json BattleCamera::send_retreat_step(RetreatStage stage, double now, const std::string& detail_text) {
    retreat_attempts = retreat_stage == stage ? retreat_attempts + 1 : 1;
    retreat_stage = stage;
    retreat_sent_at = now;
    retreat_input_ok = false;
    detail = detail_text;
    return settings_.data.at("retreat").at(retreat_stage_name(stage));
}

/*
 * (앱으로서 설명) 퇴각 진행 판단. 입력 뒤 들어온 "신선한" 화면 판독(status)을 보고:
 *   - 확인창(Dialog)이 보이면 → Confirm(Enter)
 *   - Open 단계에서 메뉴(Menu)가 보이면 → Click(중앙 좌클릭)
 *   - 기대한 창이 아직 안 보이면 시간 초과(1초, Confirm 은 2초)까지 기다림
 *   - 화면이 없고 감시 퇴각이면 직전 HID 성공을 근거로 다음 단계
 *   - 아니면 같은 단계 재시도(최대 2회), 그래도 안 되면 Failed + 원인 문구
 * (개발지식을 위한 설명) 상태 기계 + 관측 기반 전이(transition). 입력이 "먹었는지"를 HID 결과가 아니라 화면으로 확인하는 것이 핵심이다.
 *   HID 의 accepted 는 로컬 BlueZ 가 받았다는 뜻일 뿐 게임이 반응했다는 보장이 아니기 때문이다.
 */
std::optional<json> BattleCamera::next_retreat(const std::optional<RetreatView>& observation, double now,
                                               bool mouse_ready, bool keys_ready) {
    const RetreatStage stage = retreat_stage;
    if (stage == RetreatStage::Failed) return std::nullopt;
    const double since = std::max(after, retreat_sent_at);
    std::optional<msg::RetreatOverlay> status;
    // 마지막 입력 이후에 요청됐고 kFrameMaxAge 이내인 화면만 지금 상태로 믿는다.
    if (observation && observation->stamp > since && now - observation->stamp <= kFrameMaxAge) status = observation->view;
    const double elapsed = now - since;
    // 게임이 창을 그릴 시간을 주려고 단계 사이에 설정 간격(retreat_gap_ms)을 둔다.
    if (elapsed < settings_.data.at("retreat_gap_ms").get<double>() / 1000) return std::nullopt;
    using msg::RetreatOverlay;  // (언어/문법 설명) 함수 안 using 선언: 이후 RetreatOverlay::Menu 처럼 msg:: 없이 쓴다.
    // 확인창이 보이면 메뉴 단계를 건너뛰어서라도 바로 확인으로 간다.
    if (stage != RetreatStage::Confirm && status == RetreatOverlay::Dialog) {  // (언어/문법 설명) optional<T> == T 비교: optional 이 비어 있으면 false, 값이 있으면 값끼리 비교한다.
        if (retreat_input_ready(RetreatStage::Confirm, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Confirm, now, "퇴각 확인창 감지 · Enter");
        detail = "퇴각 확인창 감지 · 입력 장치 연결 대기";
        return std::nullopt;
    }
    if (stage == RetreatStage::Open && status == RetreatOverlay::Menu) {
        if (retreat_input_ready(RetreatStage::Click, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Click, now, "퇴각 메뉴 감지 · 중앙 좌클릭");
        detail = "퇴각 메뉴 감지 · 입력 장치 연결 대기";
        return std::nullopt;
    }
    // 기대한 창이 아직 안 보이면 시간 초과까지 기다린다. Enter 뒤에는 전투 종료 패킷을 2초까지 기다린다.
    if (elapsed < (stage == RetreatStage::Confirm ? 2 : kRetreatFrameTimeout)) return std::nullopt;
    // 감시 퇴각은 영상이 끊긴 상태에서 일어날 수 있어, 화면 확인 없이 직전 입력이 HID 에서 성공했을 때만 다음 단계로 간다.
    if (!status && (stage == RetreatStage::Open || stage == RetreatStage::Click) && retreat_input_ok && timeout_reason) {
        const RetreatStage next_stage = stage == RetreatStage::Open ? RetreatStage::Click : RetreatStage::Confirm;
        const std::string label = stage == RetreatStage::Open ? "중앙 좌클릭" : "Enter";
        if (retreat_input_ready(next_stage, mouse_ready, keys_ready))
            return send_retreat_step(next_stage, now, "퇴각 화면 수신 시간 초과 · " + label);
        detail = "퇴각 화면 수신 시간 초과 · " + label + " 입력 장치 연결 대기";
        return std::nullopt;
    }
    if (retreat_attempts < kRetreatAttempts) {
        // HID 전송 자체가 실패했고 화면도 없으면 같은 단계를 다시 보낸다.
        if (!retreat_input_ok && !status && retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(stage, now, "퇴각 입력 실패 · 같은 단계 재시도");
        // 아래 셋은 화면으로 '이전 단계가 아직 그대로' 임이 확인된 경우에만 같은 입력을 한 번 더 보낸다.
        if (stage == RetreatStage::Open && status == RetreatOverlay::NoOverlay &&
            retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Open, now, "퇴각 메뉴 미검출 · Esc 재시도");
        if (stage == RetreatStage::Click && status == RetreatOverlay::Menu &&
            retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Click, now, "퇴각 메뉴가 열려 있음 · 좌클릭 재시도");
        if (stage == RetreatStage::Confirm && status == RetreatOverlay::Dialog &&
            retreat_input_ready(stage, mouse_ready, keys_ready))
            return send_retreat_step(RetreatStage::Confirm, now, "퇴각 확인창이 열려 있음 · Enter 재시도");
    }
    // 재시도할 근거가 없거나 횟수를 다 썼다. 원인별 문구를 남기고 멈춘다(제한 시각 재시도는 retry_retreat_at_limit).
    retreat_stage = RetreatStage::Failed;
    if (!keys_ready && status == RetreatOverlay::Dialog)
        detail = "퇴각 실패 · 확인창 감지 후 BLE 키보드 연결 대기 시간 초과";
    else if ((stage == RetreatStage::Open || stage == RetreatStage::Click) && status == RetreatOverlay::Menu && !mouse_ready)
        detail = "퇴각 실패 · 메뉴 확인 후 BLE 마우스 연결 대기 시간 초과";
    else if (!status && stage != RetreatStage::Confirm)
        detail = "퇴각 실패 · 입력 후 유효한 화면을 받지 못함";
    else if (stage == RetreatStage::Open)
        detail = "퇴각 실패 · Esc 입력 후 시스템 메뉴 미검출";
    else if (stage == RetreatStage::Click)
        detail = "퇴각 실패 · 좌클릭 후 확인창 미검출";
    else if (stage == RetreatStage::Confirm)
        detail = "퇴각 결과 미확인 · Enter 후 전투 종료 패킷 없음";
    else
        throw DecisionError("None");   // Python 은 retreat_stage=None 이면 KeyError 였다
    return std::nullopt;
}

// (앱으로서 설명) 정체 감시: 퇴각 전이고 마지막 진척으로부터 6초가 지났으면 true.
bool BattleCamera::stalled(double now) const { return !finished && now >= last_progress + kBattleStallSeconds; }

/*
 * (앱으로서 설명) 퇴각을 시작해야 할 사유 문구(없으면 비어 있음). 우선순위: 이미 정한 사유 → 16초 경과 → 6초 정체.
 *   엔진은 이 사유가 생기면 실행 중인 어떤 입력이든 취소하고(감시 취소) 퇴각한다.
 * (개발지식을 위한 설명) 워치독(watchdog) 타이머: 정상 흐름이 어디서 막히든 시간 기준으로 강제 탈출한다.
 * (언어/문법 설명) return timeout_reason; 처럼 optional<string> 을 그대로 돌려주거나, string 을 돌려주면 optional 로 암시적 변환된다.
 */
std::optional<std::string> BattleCamera::retreat_trigger(double now) const {
    if (finished) return std::nullopt;
    if (timeout_reason && !timeout_reason->empty()) return timeout_reason;
    if (now >= battle_deadline) return "전투 진입 후 " + std::to_string(static_cast<int>(kBattleLimitSeconds)) + "초 경과";
    if (stalled(now)) return std::to_string(static_cast<int>(kBattleStallSeconds)) + "초간 진행 없음 · " + detail;
    return std::nullopt;
}

/*
 * (앱으로서 설명) 공격 시퀀스가 중간에 BLE 오류로 실패했을 때, 이미 게임에 들어간 단계는 빼고 남은 단계만 돌려준다.
 *   공격 키(e 등)가 이미 나갔으면 처음부터 다시 보내면 두 번 공격하게 되기 때문이다.
 *   남은 단계에 클릭이 있으면 그 앞에 마지막 조준 좌표 goto 를 다시 붙인다(그 사이 커서가 움직였을 수 있음).
 *   반환: 효과 입력이 하나도 안 나갔으면 nullopt(처음부터 다시 계획), 아니면 남은 단계(빈 배열이면 공격은 끝난 것).
 * (개발지식을 위한 설명) 부분 실패 후 재개(resume) — 멱등하지 않은 작업(공격)을 재시도할 때 중복 실행을 피하는 방법.
 */
std::optional<json> BattleCamera::remaining_attack_steps(const msg::SequenceResult& result) {
    const json sequence = attack_sequence ? *attack_sequence : json::array();
    long long completed = result.steps_completed;
    for (const auto& report : result.reports)
        if (report.step == completed && report.accepted && report.pressed) {
            // 누름은 전송됐고 뗌에서 실패한 단계는 이미 게임에 효과가 났다고 보고 완료로 센다.
            completed += 1;
            break;
        }
    const std::size_t done = static_cast<std::size_t>(std::clamp<long long>(completed, 0, sequence.size()));  // (언어/문법 설명) std::clamp<long long>(v, lo, hi): v 를 [lo, hi] 범위로 자른다. 템플릿 인자를 명시해 타입을 맞춘다.
    for (std::size_t i = 0; i < done; ++i)
        if (has_command(sequence[i], {"keyboard", "keydown", "click", "mousedown", "keyboard_string"}))
            attack_started = true;
    if (!attack_started) return std::nullopt;
    json remaining = json::array();
    for (std::size_t i = done; i < sequence.size(); ++i) remaining.push_back(sequence[i]);
    for (const auto& step : remaining) {
        if (has_command(step, {"goto"})) break;
        if (has_command(step, {"click", "mousedown", "mouseup"})) {
            // 재시도 사이에 커서가 움직였을 수 있으므로 클릭 전에 마지막 조준 좌표로 다시 옮긴다.
            std::optional<json> position;
            for (std::size_t i = done; i-- > 0;)  // (언어/문법 설명) for (i = done; i-- > 0;) 는 부호 없는 size_t 로 거꾸로 도는 관용구(i 가 0 아래로 감기지 않게 비교 후 감소).
                if (has_command(sequence[i], {"goto"})) {
                    position = sequence[i];
                    break;
                }
            if (!position) throw DecisionError("");   // Python StopIteration(문구 없음)
            remaining = join_steps(json::array({*position}), remaining);
            break;
        }
    }
    return remaining;
}

// (앱으로서 설명) 엔진이 이 전투의 시퀀스를 HID 에 제출한 직후 부른다. 결과가 올 때까지 next_sequence 는 새 입력을 내지 않는다.
void BattleCamera::input_submitted(std::int64_t id) {
    input_id_ = id;
    input_result_.reset();
}

// (앱으로서 설명) SequenceFinished 의 결과를 받는다. 지금 기다리는 id 가 아니면(늦은 결과·다른 주인) 무시한다.
bool BattleCamera::deliver(std::int64_t id, const msg::SequenceResult& result) {
    if (!input_id_ || *input_id_ != id || input_result_) return false;
    input_result_ = result;
    return true;
}

/*
 * (앱으로서 설명) 매 Tick 엔진이 부르는 전투 판단 본체. 아래 번호 순서대로 위에서 걸리면 그 자리에서 반환한다.
 *   1) 입력 결과 거두기(성공→다음 대상, 실패→재시도/재계획/퇴각)  2) 퇴각 중이면 퇴각만
 *   3) 흰 사각형 탐색  4) 대상 모두 처리 → 퇴각  5) 시작 시퀀스 1회
 *   6) 신선한 프레임 확인·화살표 이동 측정  7) 대상이 안 보이면 화살표로 시점 이동  8) 보이면 조준 공격(+시점 복귀)
 *   반환이 nullopt 면 이번 Tick 엔 입력 없음이고, detail 에 UI 에 보일 대기 이유가 남는다.
 * (개발지식을 위한 설명) "결정 함수" 패턴: 부작용은 자기 상태 갱신뿐이고, 실제 입력 전송은 호출자(DecisionEngine)가 한다.
 *   그래서 테스트는 이 함수의 반환 시퀀스만 보고 판단이 맞는지 검증할 수 있다.
 */
std::optional<json> BattleCamera::next_sequence(const std::optional<Observation>& observation, double now,
                                                bool mouse_ready, bool keys_ready,
                                                const std::optional<RetreatView>& retreat_view,
                                                const std::optional<msg::BattleScene>& scene,
                                                const std::optional<msg::ColorScene>& color) {
    const auto trigger = retreat_trigger(now);
    if (trigger) timeout_reason = trigger;
    // 1) 앞서 제출한 입력이 있으면 끝날 때까지 기다리고, 끝났으면 결과를 반영한다.
    if (input_id_) {
        if (!input_result_) return std::nullopt;
        const msg::SequenceResult result = *input_result_;
        input_id_.reset();
        input_result_.reset();
        const double completed_at = input_finished_at ? *input_finished_at : now;
        input_finished_at.reset();
        // 입력이 끝난 뒤 요청된 프레임만 그 입력의 결과로 본다.
        after = std::max(after, completed_at);
        if (trigger) return finish(*trigger + " · Esc", now, mouse_ready, keys_ready);
        if (finished) {
            retreat_input_ok = result.ok();
            const char* name = retreat_stage == RetreatStage::Open    ? "시스템 메뉴"  // (언어/문법 설명) 중첩 삼항 연산자: Open 이면 "시스템 메뉴", Click 이면 "확인창", 그 밖이면 "전투 종료 패킷".
                               : retreat_stage == RetreatStage::Click ? "확인창"
                                                                      : "전투 종료 패킷";
            if (retreat_stage != RetreatStage::Open && retreat_stage != RetreatStage::Click &&
                retreat_stage != RetreatStage::Confirm)
                throw DecisionError(std::string("'") + retreat_stage_name(retreat_stage) + "'");
            detail = std::string(result.ok() ? "퇴각" : "퇴각 입력 실패") + " · " + name + " 확인 대기";
            return next_retreat(retreat_view, now, mouse_ready, keys_ready);
        }
        bool fall_through = true;  // (개발지식을 위한 설명) Python 의 if/elif 흐름을 그대로 옮기려고 둔 플래그(항상 true). 구조를 원본과 맞춰 비교하기 쉽게 한다.
        if (!result.ok()) {
            color_approach.failed_input = true;
            // 중간에 끊긴 입력은 시점이 얼마나 움직였는지 알 수 없다.
            if (color_mode) tracker.mark_unknown();
            pending_movement.reset();
            detail = "BLE 입력 실패 · 새 미니맵 대기";
            const auto repeat = attack_pending ? remaining_attack_steps(result) : std::nullopt;
            if (!repeat) {
                // 공격이 아니었거나 공격 효과가 안 나갔다: 새 프레임으로 처음부터 다시 계획한다.
                attack_pending = false;
                attack_sequence.reset();
                return std::nullopt;
            }
            if (!repeat->empty()) {
                // 남은 단계 재시도는 2회까지. 그 이상이면 입력 경로가 불안정하다고 보고 퇴각한다.
                if (attack_retries >= 2) return finish("공격 후 남은 입력 실패 · 퇴각", now, mouse_ready, keys_ready);
                attack_retries += 1;
                attack_sequence = repeat;
                detail = "공격 이후 남은 입력 재시도";
                return repeat;
            }
            // 빈 목록이면 실패한 것은 마지막 뗌뿐이라 공격은 끝난 것으로 보고 아래로 내려간다.
        }
        if (fall_through) {
            if (attack_pending) {
                // 공격(+시점 복귀)이 끝났다. 다음 대상으로 넘어가며 대상별 상태를 비운다.
                index += 1;
                attack_pending = false;
                attack_sequence.reset();
                target.reset();
                approach.reset();
                last_aim = json();
                hidden_since.reset();
                blocked_arrows.clear();
                color_approach = ColorApproach{};
                last_progress = now;
                detail = attack_returning ? "시점 복귀 입력 완료 · 새 프레임 대기" : "마지막 공격 대기 완료";
            } else {
                detail = "입력 완료 · 새 프레임 대기";
            }
        }
    }
    // 2) 퇴각 중이면 퇴각 단계만 진행한다.
    if (finished) return next_retreat(retreat_view, now, mouse_ready, keys_ready);
    if (trigger) return finish(*trigger + " · Esc", now, mouse_ready, keys_ready);
    observe(observation);
    if (attack_pending) return std::nullopt;
    if (!groups || groups->empty()) {
        detail = !groups ? "전투 패턴 읽기" : "미니맵에서 상대 부대 확인 대기";
        return std::nullopt;
    }
    // 4) 모든 대상을 처리했으면 퇴각한다.
    if (index == groups->size()) {
        completed_targets = true;
        return finish("모든 대상 처리 완료 · Esc", now, mouse_ready, keys_ready);
    }
    // 5) 시작 시퀀스(기본 Q·6·inward 우클릭)는 마우스가 필요하므로 연결을 기다려 한 번만 보낸다.
    if (!started) {
        if (!mouse_ready) {
            detail = "전투 시작 · BLE 마우스 연결 대기";
            return std::nullopt;
        }
        started = true;
        detail = std::to_string(*direction) + "시 · 전투 시작 시퀀스";
        const auto opening = settings_.data.contains("opening")
            ? settings_.data.at("opening").at(std::to_string(*direction)) : opening_steps(*direction);
        return opening_sequence(join_steps(opening, resolve_start(settings_.data.at("start"), *direction)));
    }
    // 6) 지금 대상: 새롭고 신선한 프레임과 온전한 흰 사각형이 있어야 판단한다.
    const int target_direction = (*groups)[index];
    const std::string prefix = std::to_string(target_direction) + "시 · ";
    const json inputs = settings_.data.at("targets").at(index);
    if (!observation) return std::nullopt;
    const double captured_after = observation->stamp;
    if (captured_after <= after) return std::nullopt;
    if (now - captured_after > kFrameMaxAge) {
        detail = prefix + "프레임이 600ms 이상 지연됨";
        return std::nullopt;
    }
    // 색상 식별 모드는 흰 사각형이 없어도 테두리 매칭·배경 이동량으로 정한 시야 중심으로 진행한다.
    std::optional<CameraFix> fix;
    if (color_mode) fix = fuse(*observation);
    else if (observation->center) fix = CameraFix{*observation->center, CameraSource::WhiteBox};
    if (!fix) {
        detail = prefix + (color_mode ? "시야 위치 확인 대기 · 흰 사각형·테두리·이동량 모두 없음" : "흰 테두리 전체 확인 대기");
        return std::nullopt;
    }
    const msg::PointF center = fix->center;
    const double settle = color_mode ? common::color_settings(settings_.data).settle_ms / 1000.0 : kCameraSettle;
    bool waiting_for_motion = false;
    if (pending_movement) {
        const double before_stamp = pending_movement->before_stamp;
        // 입력 완료가 아직 반영되지 않았거나 입력 직후 안정화 시간 안의 프레임이면 측정하지 않는다.
        if (after <= before_stamp || captured_after <= after + settle) {
            detail = prefix + "화살표 입력 후 시점 확인 대기";
            return std::nullopt;
        }
        waiting_for_motion = !measure_movement(captured_after, center);
    }
    if (waiting_for_motion) {
        detail = prefix + "화살표 입력 후 시점 확인 대기";
        return std::nullopt;
    }
    after = captured_after;
    CandidateGroup* target_group = group(target_direction);
    last_aim = json{{"direction", target_direction},
                    {"center", point_json(center)},
                    {"own_center", own_center ? point_json(*own_center) : json()},
                    {"health_bars", scene ? scene->bars.size() : 0}};  // (언어/문법 설명) 삼항 연산자의 두 결과 타입(size_t 와 int)은 공통 타입으로 맞춰진 뒤 JSON 숫자가 된다.
    if (!target_group) {
        detail = prefix + "진입 프레임에서 후보군 미검출";
        return std::nullopt;
    }
    const msg::PointF guide = target_group->guide;
    last_aim["candidate_points"] = points_json(target_group->candidates);
    last_aim["minimap_guide"] = point_json(guide);
    last_aim["live_group_points"] = points_json(target_group->points);
    if (color_mode) {
        if (color && color->center_overlay) {
            detail = prefix + "화면 중앙 가림 · 조준 대기";
            return std::nullopt;
        }
        return color_attack(color, *fix, captured_after, now, mouse_ready, keys_ready, target_direction, inputs);
    }
    if (scene && scene->center_overlay) {
        detail = prefix + "화면 중앙 가림 · 조준 대기";
        return std::nullopt;
    }
    const BattleView view = battle_view(settings_.data);
    const msg::PointF scale{view.scale_x, view.scale_y};
    // 내 부대와 다른 상대 부대의 점은 대상 체력바 연관에서 제외한다.
    std::vector<msg::PointF> excluded = allies;
    for (const auto& [slot, other] : candidate_groups)
        if (slot != target_direction) excluded.insert(excluded.end(), other.reference.begin(), other.reference.end());  // (언어/문법 설명) vector::insert(위치, 시작, 끝): 다른 벡터의 범위를 끝에 이어 붙인다.
    const auto visual = visible_enemy_group(scene, center, target_group->reference, excluded, scale);  // (앱으로서 설명) visible_enemy_group(geometry.cpp): 프레임의 체력바들 중 대상 부대에 해당하는 것을 미니맵 위치와 연관 지어 찾는다.
    if (!visual) {
        // 7) 대상 체력바가 안 보이면 대상 점들이 흰 사각형(여유를 뺀 안쪽)에 들어오도록 시점을 옮긴다.
        if (!hidden_since) hidden_since = captured_after;
        last_aim["projected_group_guide"] = point_json(project_target(center, guide, scale));
        const long long probe_ms = inputs.at("pan_ms").get<long long>();
        const std::vector<msg::PointF>& points = target_group->points.empty() ? target_group->reference : target_group->points;
        auto moves = plan_view_move(center, points, movement_rates(), blocked_arrows, view_input(probe_ms, view.margin));
        if (!moves.empty()) return move_camera(moves, center, captured_after, target_direction, "흰 사각형 안으로 이동");
        // 사각형 안인데 두 프레임(0.2초) 넘게 체력바가 안 보이면 부대 중앙을 화면 중앙 근처로 다시 옮긴다.
        if (captured_after - *hidden_since >= 2.0 / kBattleFps) {
            moves = plan_view_move(center, {guide}, movement_rates(), blocked_arrows, view_input(probe_ms, .45));
            if (!moves.empty()) return move_camera(moves, center, captured_after, target_direction, "체력바 미검출 · 중앙으로 다시 이동");
        }
        detail = prefix + "후보군 화면 내 체력바 확인 대기";
        return std::nullopt;
    }
    // 8) 대상이 보인다: 몬스터 중심(체력바 가운데·설정 거리 아래)에서 아군 기준점 쪽으로 lead_px 당긴 지점에 마우스를 옮기고 공격 시퀀스를 보낸다.
    hidden_since.reset();
    // 아군 기준점은 시작 때 아군 위치를 맵 정중앙 쪽으로 설정 거리만큼 옮긴 점이다(부대가 시작 후 안쪽으로 들어가기 때문).
    const msg::PointF own_reference =
        toward(*own_center, {common::kMinimapCenterX, common::kMinimapCenterY}, view.ally_center_px);
    const msg::PointF own_screen = project_target(center, own_reference, scale);
    const json lead_json = inputs.at("lead_px");
    const double lead_px = lead_json.get<double>();
    const msg::PointF aim_center = visual->center;
    if (!in_playfield(aim_center)) {
        detail = prefix + "보정 조준점이 전투 화면 밖";
        return std::nullopt;
    }
    const msg::PointI desktop_target = desktop_cursor(aim_center);
    const msg::PointI aim = attack_cursor(own_screen, aim_center, lead_px);  // (앱으로서 설명) attack_cursor: 적 중심에서 내 부대 쪽으로 lead_px 당긴 데스크톱 조준 좌표(geometry.cpp). 몬스터가 다가오는 쪽을 노린다.
    json bars = json::array();
    for (const auto& bar : visual->bars) bars.push_back(json::array({bar.x, bar.y, bar.w, bar.h}));
    last_aim["target"] = point_json(visual->position);
    last_aim["own_reference"] = point_json(own_reference);
    last_aim["matched_health_bars"] = bars;
    last_aim["screen_target"] = point_json(aim_center);
    last_aim["desktop_target"] = json::array({desktop_target.x, desktop_target.y});
    last_aim["desktop_aim"] = json::array({aim.x, aim.y});
    last_aim["lead_px"] = lead_json;
    last_aim["applied_lead_px"] =
        py_round(py_dist({static_cast<double>(desktop_target.x), static_cast<double>(desktop_target.y)},
                         {static_cast<double>(aim.x), static_cast<double>(aim.y)}),
                 1);
    last_aim["aim_segment"] = json::array({point_json(own_screen), point_json(aim_center)});
    last_aim["screen_roi_age_ms"] = py_round((now - captured_after) * 1000, 1);
    last_aim["association_error_minimap_px"] = py_round(visual->association_error, 2);
    if (now - captured_after > kAimFrameMaxAge) {
        detail = prefix + "최신 전투 화면 대기";
        return std::nullopt;
    }
    if (!mouse_ready) {
        detail = prefix + "마우스 조준을 위한 BLE 마우스 연결 대기";
        return std::nullopt;
    }
    target = visual->position;
    approach = msg::PointF{target->x - own_center->x, target->y - own_center->y};
    pending_movement.reset();
    attack_pending = true;
    last_progress = now;
    // 시점 복귀는 다음 대상이 남아 있을 때만 붙인다(마지막 대상 뒤에는 바로 퇴각).
    const json& return_steps = inputs.at("return");
    const bool has_return = !(return_steps.is_null() || (return_steps.is_array() && return_steps.empty()) ||
                              (return_steps.is_object() && return_steps.empty()));
    attack_returning = has_return && index + 1 < groups->size();
    json sequence = at_aim(inputs.at("attack"), aim);  // (앱으로서 설명) 공격 시퀀스 앞에 조준 좌표로의 goto 를 붙인다(battle_inputs.cpp at_aim).
    detail = std::to_string(index + 1) + "번째 · " + prefix + "앞 " + py_number(lead_json) + "px (" +
             std::to_string(aim.x) + "," + std::to_string(aim.y) + ") · 공격 시퀀스";
    if (attack_returning) {
        sequence = join_steps(sequence, return_steps);
        detail += " → 시점 복귀";
    }
    attack_sequence = sequence;
    attack_started = false;
    attack_retries = 0;
    return sequence;
}

ViewMoveInput BattleCamera::view_input(long long probe_ms, double margin) const {
    const BattleView view = battle_view(settings_.data);
    return ViewMoveInput{margin, probe_ms, view.scale_x / view.scale_y};
}

/*
 * (앱으로서 설명) 시작 시퀀스(시작 1 + 시작 2)를 받아, 첫 대상 쪽 시점 이동을 바로 뒤에 붙인다.
 *   시작 시퀀스의 화살표(기본: 시작 위치에서 안쪽으로 100ms)로 시점이 어디로 갈지 학습 속도로 예측하고, 거기서 첫 대상 점들이
 *   흰 사각형 안에 들도록 이동을 계산한다. 속도를 모르면(첫 전투) 이동은 붙이지 않고 시작 화살표로 속도만 배운다.
 *   어느 경우든 시작 화살표(+붙인 이동)를 측정 대기로 남겨 다음 프레임에서 실제 이동량으로 속도를 배운다.
 * (개발지식을 위한 설명) 프레임 왕복(입력 완료 → 다음 요청 프레임 → 판독)을 한 번 줄이는 예측 제어다. 예측이 틀려도 다음 프레임의 폐루프가 바로잡는다.
 */
json BattleCamera::opening_sequence(const json& start) {
    json sequence = start;
    if (!home_center) return sequence;
    std::vector<ApproachMove> holds = arrow_holds(start);
    const RateTable learned = movement_rates();
    msg::PointF predicted = *home_center;
    bool predictable = true;
    for (const auto& hold : holds) {
        const auto rate = movement_rate(learned, hold.arrow);
        if (!rate) {
            predictable = false;
            break;
        }
        const Arrow& info = arrow_info(hold.arrow);
        (info.axis == 0 ? predicted.x : predicted.y) += info.sign * *rate * static_cast<double>(hold.hold_ms);
    }
    CandidateGroup* first = groups && !groups->empty() ? group(groups->front()) : nullptr;
    const CameraProfile* profile = color_mode && first ? profile_for(groups->front(), 0) : nullptr;
    if (profile) {
        // 색상 식별 모드에서 이 배치를 배웠으면 표의 시간으로 첫 대상까지 한 번에 옮긴다.
        // 표는 배치 확정 시야에서 잰 전체 이동이라, 시작 시퀀스 화살표가 이미 움직인 만큼은 축마다 뺀다.
        long long opening_h = 0, opening_v = 0;
        for (const auto& hold : holds) {
            const Arrow& info = arrow_info(hold.arrow);
            (info.axis == 0 ? opening_h : opening_v) += info.sign * hold.hold_ms;
        }
        const auto moves = profile_moves(CameraProfiles::signed_ms(profile->h_arrow, profile->h_ms) - opening_h,
                                         CameraProfiles::signed_ms(profile->v_arrow, profile->v_ms) - opening_v, learned);
        color_approach.profile_used = true;
        color_approach.moves = 1;
        if (!moves.empty()) {
            sequence = join_steps(sequence, arrow_press(moves));
            for (const auto& move : moves) {
                auto same = std::find_if(holds.begin(), holds.end(), [&](const ApproachMove& m) { return m.arrow == move.arrow; });
                if (same == holds.end()) holds.push_back(move);
                else same->hold_ms += move.hold_ms;
            }
        }
        last_aim = json{{"direction", groups->front()},
                        {"center", point_json(*home_center)},
                        {"steering", "이동 시간 표로 첫 대상 쪽 이동"}};
        detail += " → 이동 시간 표로 첫 대상 쪽 이동";
    } else if (predictable && first) {
        const long long probe_ms = settings_.data.at("targets").at(0).at("pan_ms").get<long long>();
        const auto moves =
            plan_view_move(predicted, first->candidates, learned, {}, view_input(probe_ms, battle_view(settings_.data).margin));
        // 속도를 아는 축만 붙인다. 모르는 축을 탐색용 짧은 누름으로 보내면 예측이 아니라 추측이 되기 때문이다.
        std::vector<ApproachMove> known;
        for (const auto& move : moves)
            if (move.rate) known.push_back(move);
        if (!known.empty()) {
            sequence = join_steps(sequence, arrow_press(known));
            if (color_mode) color_approach.moves = 1;
            for (const auto& move : known) {
                auto same = std::find_if(holds.begin(), holds.end(), [&](const ApproachMove& m) { return m.arrow == move.arrow; });
                if (same == holds.end()) holds.push_back(ApproachMove{move.arrow, move.hold_ms, move.rate});
                else same->hold_ms += move.hold_ms;
            }
            last_aim = json{{"direction", groups->front()},
                            {"center", point_json(*home_center)},
                            {"predicted_center", point_json(predicted)},
                            {"steering", "시작 직후 첫 대상 쪽으로 이동"}};
            detail += " → 첫 대상 쪽으로 이동";
        }
    }
    // 같은 축의 반대 화살표를 함께 눌렀으면 순이동만 보여 화살표별 속도를 가를 수 없으므로 그 축은 재지 않는다.
    std::vector<ApproachMove> measured;
    for (const auto& hold : holds) {
        const Arrow& info = arrow_info(hold.arrow);
        const bool opposed = std::any_of(holds.begin(), holds.end(), [&](const ApproachMove& other) {
            return arrow_info(other.arrow).axis == info.axis && other.arrow != hold.arrow;
        });
        if (!opposed) measured.push_back(hold);
    }
    if (!measured.empty()) pending_movement = PendingMovement{measured, *home_center, tracked_at, true};
    if (color_mode) track_command(holds);
    return sequence;
}

// (앱으로서 설명) 고른 화살표들을 "측정 대기"로 기록하고(입력 전 흰 사각형 중심·시각) 그 누름 시퀀스를 돌려준다. 다음 프레임에서 measure_movement 가 결과를 잰다.
json BattleCamera::move_camera(const std::vector<ApproachMove>& moves, const msg::PointF& center, double stamp,
                               int target_direction, const char* steering) {
    pending_movement = PendingMovement{moves, center, stamp, false};
    if (color_mode) track_command(moves);
    json rates_json = json::object();
    for (const auto& [arrow, value] : movement_rates()) rates_json[arrow] = value;
    json pressed = json::array();
    std::string text;
    for (const auto& move : moves) {
        pressed.push_back(json{{"arrow", move.arrow},
                               {"hold_ms", move.hold_ms},
                               {"rate_px_per_ms", move.rate ? json(*move.rate) : json()}});
        text += (text.empty() ? "" : "+") + move.arrow + " " + std::to_string(move.hold_ms) + "ms";
    }
    last_aim["arrow"] = moves.front().arrow;
    last_aim["hold_ms"] = moves.front().hold_ms;
    last_aim["rate_px_per_ms"] = moves.front().rate ? json(*moves.front().rate) : json();
    last_aim["moves"] = pressed;
    last_aim["rates_px_per_ms"] = rates_json;
    last_aim["steering"] = steering;
    detail = std::to_string(target_direction) + "시 · " + steering + " " + text + " → 새 프레임 확인";
    return arrow_press(moves);
}

std::optional<CameraFix> BattleCamera::fuse(const Observation& observation) {
    const BattleView view = battle_view(settings_.data);
    return tracker.update(observation.stamp, observation.center, observation.border_center, observation.motion,
                          {view.scale_x, view.scale_y});
}

const CameraProfile* BattleCamera::profile_for(int target_direction, std::size_t order) const {
    if (!profiles_ || !direction) return nullptr;
    const CameraProfile* profile = profiles_->find(ProfileKey{*direction, target_direction, static_cast<int>(order)});
    return profile && profile->samples > 0 && (profile->h_ms > 0 || profile->v_ms > 0) ? profile : nullptr;
}

std::optional<json> BattleCamera::color_move(const std::vector<ApproachMove>& moves, const msg::PointF& center,
                                             double stamp, int target_direction, const char* steering, double now,
                                             bool mouse_ready, bool keys_ready) {
    const int limit = common::color_settings(settings_.data).max_extra_moves;
    // 첫 이동 뒤의 이동이 추가 이동이다. 상한(0 이면 제한 없음)에 닿았으면 정체 6초를 기다리지 않고 퇴각한다.
    if (limit > 0 && color_approach.moves >= 1 + limit)
        return finish(std::to_string(target_direction) + "시 · 색상 검출 실패 · 추가 이동 " + std::to_string(limit) +
                          "회 초과 · Esc",
                      now, mouse_ready, keys_ready);
    color_approach.moves += 1;
    return move_camera(moves, center, stamp, target_direction, steering);
}

/*
 * (앱으로서 설명) 색상 식별 모드의 대상 하나 처리. 순서:
 *   1) 색 묶음을 미니맵으로 되돌려 대상 부대 점과 맞춘다(visible_color_group).
 *   2) 안 보이면: 이 대상의 첫 이동이고 이동 시간 표가 있으면 표 값으로, 아니면 미니맵 점 기준(plan_view_move)으로 옮긴다.
 *   3) 보이는데 가장자리에서 잘렸으면 중앙 쪽으로 한 번 더 옮긴다(추가 이동 상한 안에서).
 *   4) 노트북 px 하나로 조준점을 계산하고(solve_color_aim) 공격 시퀀스를 낸다. 조건이 맞으면 이동 시간 표본을 남긴다.
 */
std::optional<json> BattleCamera::color_attack(const std::optional<msg::ColorScene>& color, const CameraFix& fix,
                                               double captured_after, double now, bool mouse_ready, bool keys_ready,
                                               int target_direction, const json& inputs) {
    const std::string prefix = std::to_string(target_direction) + "시 · ";
    const common::ColorSettings options = common::color_settings(settings_.data);
    const BattleView view = battle_view(settings_.data);
    const msg::PointF scale{view.scale_x, view.scale_y};
    const msg::PointF center = fix.center;
    CandidateGroup* target_group = group(target_direction);
    if (!color_approach.origin) color_approach.origin = center;
    last_aim["mode"] = "color";
    last_aim["camera_source"] = camera_source_name(fix.source);
    if (tracker.predicted()) last_aim["camera_predicted"] = point_json(*tracker.predicted());
    last_aim["color_clusters"] = color ? color->clusters.size() : 0;
    last_aim["color_pixels"] = color ? color->pixels : 0;
    last_aim["approach_moves"] = color_approach.moves;
    std::vector<msg::PointF> excluded = allies;
    for (const auto& [slot, other] : candidate_groups)
        if (slot != target_direction) excluded.insert(excluded.end(), other.reference.begin(), other.reference.end());
    const auto visual =
        visible_color_group(color, center, target_group->reference, excluded, scale, options.assoc_px, options.assoc_relaxed_px);
    const long long probe_ms = inputs.at("pan_ms").get<long long>();
    if (!visual) {
        if (!hidden_since) hidden_since = captured_after;
        last_aim["projected_group_guide"] = point_json(project_target(center, target_group->guide, scale));
        // 이 대상의 첫 이동이면 이동 시간 표를 먼저 쓴다(첫 대상은 시작 시퀀스에 이미 붙였다).
        if (color_approach.moves == 0) {
            if (const CameraProfile* profile = profile_for(target_direction, index)) {
                const auto moves = profile_moves(CameraProfiles::signed_ms(profile->h_arrow, profile->h_ms),
                                                 CameraProfiles::signed_ms(profile->v_arrow, profile->v_ms), movement_rates());
                if (!moves.empty()) {
                    color_approach.profile_used = true;
                    return color_move(moves, center, captured_after, target_direction, "이동 시간 표로 이동", now,
                                      mouse_ready, keys_ready);
                }
            }
        }
        const std::vector<msg::PointF>& points = target_group->points.empty() ? target_group->reference : target_group->points;
        auto moves = plan_view_move(center, points, movement_rates(), blocked_arrows, view_input(probe_ms, view.margin));
        if (!moves.empty())
            return color_move(moves, center, captured_after, target_direction, "흰 사각형 안으로 이동", now, mouse_ready,
                              keys_ready);
        if (captured_after - *hidden_since >= 2.0 / kBattleFps) {
            moves = plan_view_move(center, {target_group->guide}, movement_rates(), blocked_arrows, view_input(probe_ms, .45));
            if (!moves.empty())
                return color_move(moves, center, captured_after, target_direction, "색상 미검출 · 중앙으로 다시 이동", now,
                                  mouse_ready, keys_ready);
        }
        detail = prefix + "후보군 화면 내 색상 확인 대기";
        return std::nullopt;
    }
    hidden_since.reset();
    const msg::ColorCluster& cluster = visual->cluster;
    // 가장자리에서 잘린 부대는 밀도 중심이 안쪽으로 치우친다. 추가 이동이 남았으면 부대를 화면 안쪽으로 한 번 더 옮긴다.
    const int limit = options.max_extra_moves;
    if (cluster.edge && (limit == 0 || color_approach.moves < 1 + limit)) {
        const auto moves =
            plan_view_move(center, {visual->position}, movement_rates(), blocked_arrows, view_input(probe_ms, .45));
        if (!moves.empty())
            return color_move(moves, center, captured_after, target_direction, "가장자리 잘림 · 중앙으로 이동", now,
                              mouse_ready, keys_ready);
    }
    // 아군 기준점은 배치 확정 때 고정한 아군 중심(이상치 제외)을 지금 시야로 투영한 점이다.
    const msg::PointF ally_minimap = ally_anchor ? *ally_anchor : mean_point(allies);
    const json lead_json = inputs.at("lead_px");
    ColorAimInput aim_input;
    aim_input.monster_frame = cluster.center;
    aim_input.ally_frame = project_target(center, ally_minimap, scale);
    aim_input.map_center_frame = project_target(center, {common::kMinimapCenterX, common::kMinimapCenterY}, scale);
    aim_input.skin_dx = options.skin_dx;
    aim_input.skin_dy = options.skin_dy;
    aim_input.ally_offset = options.ally_offset_px;
    aim_input.lead = lead_json.get<double>();
    const ColorAim aim = solve_color_aim(aim_input);
    const msg::PointF monster_frame{aim.monster.x / 1.5, aim.monster.y / 1.5};
    last_aim["target"] = point_json(visual->position);
    last_aim["color_cluster"] = json{{"center", point_json(cluster.center)},
                                     {"centroid", point_json(cluster.centroid)},
                                     {"box", json::array({cluster.x, cluster.y, cluster.w, cluster.h})},
                                     {"pixels", cluster.pixels},
                                     {"edge", cluster.edge}};
    last_aim["skin_center"] = point_json(aim.skin_center);
    last_aim["monster_adjusted"] = point_json(aim.monster);
    last_aim["ally_minimap"] = point_json(ally_minimap);
    last_aim["ally_center"] = point_json(aim.ally_raw);
    last_aim["ally_adjusted"] = point_json(aim.ally);
    last_aim["desktop_aim"] = json::array({aim.aim.x, aim.aim.y});
    last_aim["lead_px"] = lead_json;
    last_aim["applied_lead_px"] = py_round(aim.applied_lead, 1);
    last_aim["line_error_px"] = py_round(aim.line_error, 2);
    last_aim["toward_ally"] = aim.toward_ally;
    last_aim["screen_roi_age_ms"] = py_round((now - captured_after) * 1000, 1);
    last_aim["association_error_minimap_px"] = py_round(visual->association_error, 2);
    last_aim["association"] = visual->relaxed ? "relaxed" : "strict";
    if (!in_playfield(monster_frame)) {
        detail = prefix + "보정 조준점이 전투 화면 밖";
        return std::nullopt;
    }
    if (now - captured_after > kAimFrameMaxAge) {
        detail = prefix + "최신 전투 화면 대기";
        return std::nullopt;
    }
    if (!mouse_ready) {
        detail = prefix + "마우스 조준을 위한 BLE 마우스 연결 대기";
        return std::nullopt;
    }
    // 이동 시간 표본: 출발 시야에서 '대상 부대 중심이 화면 중앙에 오는 시야' 까지의 이동을 학습 속도로 ms 로 바꾼다(§7-2).
    //   부대가 잘리지 않았고, 시야 중심을 확인했으며(흰 사각형·테두리·이동량), 입력 실패가 없었을 때만 배운다.
    //   첫 대상은 배치 확정 시야가 출발점이라, 그 시야가 없었으면(시작 화살표 이동을 뺄 수 없으니) 배우지 않는다.
    //   완화 반경으로 고른 묶음과 방향키 추정 위치는 대상·위치가 확실하지 않아 배우지 않는다.
    if (options.profile_learning && !cluster.edge && !visual->relaxed && fix.source != CameraSource::None &&
        fix.source != CameraSource::DeadReckoning && color_approach.origin &&
        !color_approach.failed_input && direction && !(index == 0 && !home_center)) {
        const msg::PointF displacement{visual->position.x - color_approach.origin->x, visual->position.y - color_approach.origin->y};
        ProfileSample sample;
        sample.key = ProfileKey{*direction, target_direction, static_cast<int>(index)};
        const RateTable rates_now = movement_rates();
        for (int axis = 0; axis < 2; ++axis) {
            const double amount = axis == 0 ? displacement.x : displacement.y;
            std::optional<long long> value;
            if (std::fabs(amount) < kMinMovement) {
                value = 0;
            } else {
                const char* arrow = axis == 0 ? (amount > 0 ? "right" : "left") : (amount > 0 ? "down" : "up");
                if (const auto rate = movement_rate(rates_now, arrow); rate && *rate > 0)
                    value = static_cast<long long>(std::llround(amount / *rate));
            }
            (axis == 0 ? sample.h_signed_ms : sample.v_signed_ms) = value;
        }
        sample.used_profile = color_approach.profile_used;
        sample.extra_moves = std::max(0, color_approach.moves - 1);
        if (sample.h_signed_ms || sample.v_signed_ms) {
            profile_samples.push_back(sample);
            last_aim["profile_sample"] = json{{"h_ms", sample.h_signed_ms ? json(*sample.h_signed_ms) : json()},
                                              {"v_ms", sample.v_signed_ms ? json(*sample.v_signed_ms) : json()},
                                              {"displacement", point_json(displacement)}};
        }
    }
    if (options.save_overlay) {
        last_overlay = json{{"direction", target_direction},
                            {"index", index},
                            {"camera_source", camera_source_name(fix.source)},
                            {"clusters", json::array()},
                            {"target_box", json::array({cluster.x, cluster.y, cluster.w, cluster.h})},
                            {"skin_center", point_json(aim.skin_center)},
                            {"monster", point_json(aim.monster)},
                            {"ally_raw", point_json(aim.ally_raw)},
                            {"ally", point_json(aim.ally)},
                            {"aim", json::array({aim.aim.x, aim.aim.y})},
                            {"lead_px", lead_json},
                            {"applied_lead_px", py_round(aim.applied_lead, 1)},
                            {"line_error_px", py_round(aim.line_error, 2)}};
        if (color)
            for (const auto& other : color->clusters)
                last_overlay["clusters"].push_back(json::array({other.x, other.y, other.w, other.h}));
        ++overlay_serial;
    }
    target = visual->position;
    approach = msg::PointF{target->x - ally_minimap.x, target->y - ally_minimap.y};
    pending_movement.reset();
    attack_pending = true;
    last_progress = now;
    const json& return_steps = inputs.at("return");
    const bool has_return = !(return_steps.is_null() || (return_steps.is_array() && return_steps.empty()) ||
                              (return_steps.is_object() && return_steps.empty()));
    attack_returning = has_return && index + 1 < groups->size();
    // 시점 복귀(3→3)는 이동량을 알 수 없으므로 그 뒤 위치는 흰 사각형·테두리·이어진 이동량으로 다시 확인한다.
    if (attack_returning) tracker.mark_unknown();
    json sequence = at_aim(inputs.at("attack"), aim.aim);
    detail = std::to_string(index + 1) + "번째 · " + prefix + "색상 · 앞 " + py_number(lead_json) + "px (" +
             std::to_string(aim.aim.x) + "," + std::to_string(aim.aim.y) + ") · 공격 시퀀스";
    if (attack_returning) {
        sequence = join_steps(sequence, return_steps);
        detail += " → 시점 복귀";
    }
    attack_sequence = sequence;
    attack_started = false;
    attack_retries = 0;
    return sequence;
}

void BattleCamera::track_command(const std::vector<ApproachMove>& moves) {
    const RateTable learned = movement_rates();
    msg::PointF delta;
    for (const auto& move : moves) {
        const auto rate = move.rate ? move.rate : movement_rate(learned, move.arrow);
        if (!rate || *rate <= 0) {
            tracker.mark_unknown();
            return;
        }
        const Arrow& info = arrow_info(move.arrow);
        (info.axis == 0 ? delta.x : delta.y) += info.sign * *rate * static_cast<double>(move.hold_ms);
    }
    tracker.add_command(delta);
}

}  // namespace pi::decide
