// 화면 매핑·좌상단 보정 테스트(legacy/tests/test_pi_app.py MappingTests, test_corner_calibration.py 를 옮긴 것).
/*
 * [파일 개요] tests/decide/test_mapping.cpp
 * (앱으로서 설명) 게임 좌표(타일) → 노트북 화면 좌표(1920x1080) 변환과, 그 변환 계수를 사용자가 직접 기록해 구하는
 *   "좌상단 보정"(CornerCalibration)을 시험한다. 자동 사냥이 몬스터를 우클릭하려면 이 변환이 정확해야 한다.
 *   보정 한 회: begin → 사용자가 화면 (240,0)을 우클릭 → 캐릭터가 도착하면 finish. 3회 이상 모아 apply 로 계수를 구한다.
 * (개발지식을 위한 설명) 두 종류의 테스트가 섞여 있다.
 *   - ScreenMapping: 최소제곱 fit·투영·경계 검사·JSON 저장/로드 왕복(round trip) 같은 순수 계산.
 *   - CornerCalibration: 시간에 따라 패킷을 관찰하는 상태 기계. CornerFixture 가 "내 좌표 패킷 도착" 같은 사건을
 *     함수 호출로 흉내 내고, 시각(stamp)을 인자로 넘겨 실제로 기다리지 않는다.
 *   오류는 DecisionError 의 문구까지 비교한다. 이 문구가 그대로 사용자 화면에 나가기 때문이다.
 * (언어/문법 설명) TEST_CASE 사이에 namespace { } 를 다시 열어 그 아래 테스트만 쓰는 fixture 를 둘 수 있다.
 */
#include <catch2/catch_test_macros.hpp>

#include "decide/corner_calibration.hpp"
#include "decide/errors.hpp"
#include "decide/screen_mapping.hpp"
#include "helpers.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

msg::PointI I(int x, int y) { return {x, y}; }

/*
 * (개발지식을 위한 설명) error_of 는 "예외가 나야 하는 호출"을 실행하고 그 메시지를 돌려준다. 문구 비교를 한 줄로 쓰려는 helper 다.
 * (언어/문법 설명) 매개변수 auto&& (C++20 축약 함수 템플릿): 어떤 람다든 받는다. try/catch 로 DecisionError 만 잡고,
 *   예외가 없으면 빈 문자열을 돌려준다. catch 는 const 참조로 받아 복사·슬라이싱을 피한다.
 */
std::string error_of(auto&& call) {
    try {
        call();
    } catch (const DecisionError& error) {
        return error.what();
    }
    return {};
}

ScreenMapping with_coeff(std::array<double, 3> x, std::array<double, 3> y, double y_offset = -80) {
    ScreenMapping mapping;
    mapping.x_coeff = x;
    mapping.y_coeff = y;
    mapping.y_offset = y_offset;
    return mapping;
}

}  // namespace

// (앱으로서 설명) 기준점 4개로 계수를 맞추면 투영이 맞고, click_target 에만 y_offset 이 더해지며, 게임 영역 밖은 오류다.
TEST_CASE("fitted affine mapping keeps the projection, y offset and viewport bounds") {
    ScreenMapping m;
    m.y_offset = 10;
    m.samples = {{0, 0, 960, 540}, {10, 0, 1060, 540}, {0, 10, 960, 590}, {10, 10, 1060, 590}};
    m.fit();
    CHECK(m.project(100, 100, 110, 110) == I(1060, 590));
    CHECK(m.click_target(100, 100, 110, 110) == I(1060, 600));
    CHECK(*m.max_error < 1e-6);
    m.viewport = {0, 0, 1000, 1080};
    // (언어/문법 설명) CHECK_THROWS_AS(식, 타입) 는 식이 그 타입의 예외를 던져야 통과한다.
    CHECK_THROWS_AS(m.project(100, 100, 110, 110), DecisionError);
}

// (앱으로서 설명) 기준점이 일직선이면 2차원 변환을 정할 수 없으므로 거부하고 계수를 비워 둔다.
TEST_CASE("collinear samples are rejected and leave the coefficients empty") {
    ScreenMapping m;
    m.samples = {{0, 0, 0, 0}, {1, 1, 5, 5}, {2, 2, 10, 10}};
    // (언어/문법 설명) [&] 람다로 호출을 감싸 error_of 에 넘긴다. 람다는 "나중에 실행할 코드 조각"이다.
    CHECK(error_of([&] { m.fit(); }) == "기준점이 일직선입니다. 서로 다른 방향에서 3개 이상 지정하세요.");
    CHECK_FALSE(m.x_coeff);
    ScreenMapping few;
    few.samples = {{0, 0, 0, 0}};
    CHECK(error_of([&] { few.fit(); }) == "기준점이 3개 이상 필요합니다.");
}

// (앱으로서 설명) 내 캐릭터는 항상 화면 중앙(960,540)에 보이므로 내 좌표는 중앙으로 투영된다.
TEST_CASE("player projects to the screen center and the y offset is added only to clicks") {
    auto m = with_coeff({45, -45, 960}, {24.5, 24.5, 540}, 10);
    // 예전 코드는 플레이어 자신을 (510,785)로 투영했다.
    CHECK(m.project(100, 100, 100, 100) == I(960, 540));
    CHECK(m.project(100, 100, 101, 100) == I(1005, 564));
    CHECK(m.click_target(100, 100, 101, 100) == I(1005, 574));
    m.y_offset = -10;
    CHECK(m.project(100, 100, 100, 100) == I(960, 540));
    CHECK(m.project(100, 100, 101, 100) == I(1005, 564));
    CHECK(m.click_target(100, 100, 101, 100) == I(1005, 554));
}

// (앱으로서 설명) 옛 보정 파일의 잘못된 절편이 있어도 원점은 화면 중앙에 고정된다.
TEST_CASE("anchor stays fixed even with a bad legacy intercept") {
    const auto m = with_coeff({45, -45, 510}, {24.5, 24.5, 785});
    CHECK(m.project(0, 0, 0, 0) == I(960, 540));
}

// (앱으로서 설명) 몬스터 클릭 허용 범위 X 250~1600, Y 75~890 은 경계값을 포함한다(경계값 테스트).
TEST_CASE("monster click bounds apply after the offset and include the endpoints") {
    const auto m = with_coeff({1, 0, 0}, {0, 1, 0}, -10);
    CHECK(m.click_target(0, 0, -710, -455) == I(250, 75));
    CHECK(m.click_target(0, 0, 640, 360) == I(1600, 890));
    // (언어/문법 설명) 구조적 바인딩 auto& [x, y] 로 pair 의 두 값을 이름 붙여 꺼낸다(C++17).
    for (const auto& [x, y] : {std::pair{-711, -455}, std::pair{-710, -456}, std::pair{641, 360}, std::pair{640, 361}})
        CHECK(error_of([&] { m.click_target(0, 0, x, y); }) == "몬스터 클릭 범위 밖의 대상입니다.");
    CHECK(m.project(0, 0, -711, -455) == I(249, 85));
}

// (개발지식을 위한 설명) 저장 → 문자열 → 다시 읽기 왕복 테스트: 파일 형식이 바뀌어도 값이 보존되는지 확인한다(Python 판과 같은 형식).
TEST_CASE("mapping json round trip keeps fields and refits from samples") {
    ScreenMapping m;
    m.y_offset = -55.5;
    m.samples = {{0, 0, 960, 540}, {1, 0, 1005, 564.5}, {0, 1, 915, 564.5}};
    m.fit();
    m.method = "corner_estimate";
    const auto saved = m.to_json();
    CHECK(saved["viewport"] == json::array({240, 0, 1680, 1080}));
    CHECK(saved.begin().key() == "width");
    const auto loaded = ScreenMapping::from_json(json::parse(saved.dump()));
    CHECK(loaded.viewport == m.viewport);
    CHECK(loaded.method == "corner_estimate");
    CHECK(loaded.y_offset == -55.5);
    CHECK(loaded.project(100, 100, 101, 100) == m.project(100, 100, 101, 100));
    CHECK(error_of([] { ScreenMapping::from_json(json{{"zoom", 1}}); }) ==
          "ScreenMapping.__init__() got an unexpected keyword argument 'zoom'");
}

namespace {

/*
 * (개발지식을 위한 설명) CornerFixture 는 보정 기록 상태 기계를 몰아 주는 작은 시뮬레이터다.
 *   movement_packet = 클라이언트가 이동 요청을 보냄(C2S), position = 서버가 내 좌표를 알려 줌(S2C), move = 보정 한 회 전체.
 *   world(StateSnapshot)를 직접 고친 뒤 observe 로 알려 주므로 상태 계층 없이 판단 계층 부품만 시험한다.
 */
// CornerFixture 는 Python CornerTests.setUp 과 같은 월드입니다(본캐 1 이 (100,100), 서버 'server').
struct CornerFixture {
    msg::StateSnapshot world;
    CornerCalibration cal;

    CornerFixture() {
        world.player = 1;
        world.server_ip = "server";
        world.entities.push_back(entity(1, 100, 100, 100));
    }
    msg::EntitySnapshot& own() { return *find_entity(world, 1); }
    void movement_packet(double stamp, const std::string& dst = "server") {
        cal.observe(CornerObservation{msg::Direction::C2S, "client_movement_candidate", stamp, dst}, world, stamp);
    }
    void position(double stamp, int x, int y) {
        own().x = x;
        own().y = y;
        own().seen = stamp;
        cal.observe(CornerObservation{msg::Direction::S2C, "entity_position_updates", stamp, ""}, world, stamp);
    }
    void move(double stamp, std::pair<int, int> start) {
        position(stamp, start.first, start.second);
        cal.begin(world, stamp);
        movement_packet(stamp + .1);
        position(stamp + 1, start.first - 15, start.second - 5);
        CHECK_FALSE(cal.tick(world, stamp + 2));
        CHECK_FALSE(cal.tick(world, stamp + 3.6));
        CHECK(cal.active());
        CHECK(cal.finish(world, stamp + 3.6));
        CHECK_FALSE(cal.active());
    }
    void set_records(const std::vector<std::pair<std::array<double, 2>, std::array<double, 2>>>& pairs) {
        json records = json::array();
        for (const auto& [start, end] : pairs)
            records.push_back(json{{"start", start}, {"end", end}, {"screen_start", {960, 540}}, {"screen_target", {240, 0}}});
        cal.load(records);
    }
};

}  // namespace

// (앱으로서 설명) 기록은 모이기만 하고 자동 적용되지 않는다. 사용자가 apply 를 눌러야 계수가 바뀐다. 저장·복원도 확인한다.
TEST_CASE("independent corner records are kept, never auto applied, and survive a save and load") {
    CornerFixture f;
    ScreenMapping mapping;
    mapping.y_offset = 0;
    for (const auto& [stamp, start] : {std::pair{100.0, std::pair{100, 100}}, std::pair{110.0, std::pair{250, 340}},
                                       std::pair{120.0, std::pair{400, 250}}, std::pair{130.0, std::pair{200, 500}}}) {
        f.movement_packet(stamp - 1);
        f.move(stamp, start);
    }
    REQUIRE(f.cal.records.size() == 4);
    CHECK(f.cal.records[1].raw["start"] == json::array({250, 340}));
    CHECK(f.cal.records[1].raw["end"] == json::array({235, 335}));
    CHECK_FALSE(mapping.x_coeff);  // 3개·4개가 되어도 자동 적용하지 않는다
    f.cal.apply(mapping);
    CHECK(mapping.project(100, 100, 85, 95) == I(240, 0));
    CHECK(mapping.project(100, 100, 100, 100) == I(960, 540));
    CHECK_THROWS_AS(mapping.project(100, 100, 80, 100), DecisionError);
    const auto loaded = ScreenMapping::from_json(json::parse(mapping.to_json().dump()));
    CHECK(loaded.viewport == std::array<double, 4>{240, 0, 1680, 1080});
    CHECK(loaded.project(100, 100, 85, 95) == I(240, 0));
    CornerCalibration restored;
    restored.load(json::parse(f.cal.records_json().dump()));
    CHECK(restored.records_json() == f.cal.records_json());
}

// (앱으로서 설명) 기록이 2개뿐이면 변환을 구할 수 없다는 안내를 보인다.
TEST_CASE("corner apply needs three records") {
    CornerFixture f;
    f.move(100, {100, 100});
    f.move(110, {200, 200});
    ScreenMapping mapping;
    CHECK(error_of([&] { f.cal.apply(mapping); }) == "서로 다른 출발 위치에서 이동 기록을 3개 이상 수집하세요.");
}

// (앱으로서 설명) begin 전의 이동이나 다른 서버로 가는 패킷은 보정 기록에 섞이지 않는다.
TEST_CASE("moves before arming and packets to another server are ignored") {
    CornerFixture f;
    f.movement_packet(100);
    f.position(101, 90, 90);
    CHECK_FALSE(f.cal.tick(f.world, 105));
    CHECK(f.cal.records.empty());
    f.cal.begin(f.world, 105);
    f.movement_packet(106, "other");
    CHECK_FALSE(f.cal.pending()->clicked);
}

TEST_CASE("several movement markers do not cancel the record") {
    CornerFixture f;
    f.move(100, {100, 100});
    f.position(110, 250, 250);
    f.cal.begin(f.world, 110);
    f.movement_packet(110.1);
    f.movement_packet(111);
    CHECK(f.cal.active());
    CHECK(f.cal.records.size() == 1);
}

// (앱으로서 설명) 이동 요청 패킷을 놓쳐도 내 좌표만으로 진행 상황을 보여 주고 사용자가 직접 끝낼 수 있다.
TEST_CASE("missing client marker still tracks my position and allows a manual finish") {
    CornerFixture f;
    f.cal.begin(f.world, 100);
    f.position(101, 85, 95);
    f.cal.tick(f.world, 105);
    CHECK(f.cal.message.find("내 좌표 수신 1회") != std::string::npos);
    CHECK(f.cal.message == "내 ID 1 · 출발 (100, 100) → 현재 (85,95) · 내 좌표 수신 1회 · 마지막 좌표 4.0초 전 · 도착했다면 이동 종료를 누르세요.");
    CHECK(f.cal.finish(f.world, 105));
    CHECK(f.cal.records.back().raw["end"] == json::array({85, 95}));
    CHECK(f.cal.records.back().raw["finish_source"] == "manual");
}

// (앱으로서 설명) 오래된 좌표나 내 캐릭터가 없는 상태로는 기록을 끝낼 수 없다(틀린 기록이 계산을 망치지 않게).
TEST_CASE("manual finish rejects a stale or missing own position") {
    CornerFixture f;
    f.cal.begin(f.world, 100);
    CHECK(error_of([&] { f.cal.finish(f.world, 110); }).find("새로 수신") != std::string::npos);
    f.world.entities.clear();
    f.cal.tick(f.world, 111);
    CHECK(f.cal.message.find("찾지 못했습니다") != std::string::npos);
    CHECK(error_of([&] { f.cal.finish(f.world, 111); }).find("찾지 못했습니다") != std::string::npos);
    CHECK(f.cal.records.empty());
}

// (앱으로서 설명) 다른 엔티티의 좌표 갱신은 내 이동으로 세지 않는다.
TEST_CASE("other entity updates do not count as my position") {
    CornerFixture f;
    f.cal.begin(f.world, 100);
    f.world.entities.push_back(entity(2, 85, 95, 101));
    f.cal.observe(CornerObservation{msg::Direction::S2C, "entity_position_updates", 101, ""}, f.world, 101);
    CHECK(f.cal.pending()->updates == 0);
    CHECK_THROWS_AS(f.cal.finish(f.world, 101), DecisionError);
}

// (앱으로서 설명) 기록은 시간 제한 없이 기다리고, 끝낼 때의 가장 최근 좌표를 저장한다.
TEST_CASE("no automatic finish or timeout and the latest position is saved") {
    CornerFixture f;
    f.cal.begin(f.world, 100);
    f.position(101, 85, 95);
    f.cal.tick(f.world, 200);
    CHECK(f.cal.active());
    CHECK(f.cal.records.empty());
    f.position(201, 84, 94);
    f.cal.finish(f.world, 202);
    CHECK(f.cal.records.back().raw["end"] == json::array({84, 94}));
}

// (앱으로서 설명) 전투가 시작되면 진행 중인 기록만 취소하고 이미 끝난 기록은 남긴다.
TEST_CASE("battle cancels only the running record and keeps the completed ones") {
    CornerFixture f;
    f.move(100, {100, 100});
    f.position(110, 250, 250);
    f.cal.begin(f.world, 110);
    f.world.battle = true;
    f.cal.tick(f.world, 111);
    CHECK_FALSE(f.cal.active());
    CHECK(f.cal.records.size() == 1);
    CHECK(f.cal.message == "전투 신호로 현재 기록 취소 · 기존 기록 유지");
}

// (앱으로서 설명) 회차마다 이동량이 크게 다르면(벽에 막힌 경우 등) 적용을 거부한다(중앙값 25% 규칙).
TEST_CASE("inconsistent corner records are rejected") {
    CornerFixture f;
    f.move(100, {100, 100});
    f.move(110, {200, 200});
    f.move(120, {300, 300});
    f.cal.records.back().end[0] = 299;
    f.cal.records.back().end[1] = 298;
    ScreenMapping mapping;
    CHECK(error_of([&] { f.cal.apply(mapping); }) == "기록별 이동량 차이가 큽니다. 벽/맵 경계에 막힌 기록을 삭제하세요.");
}

// (앱으로서 설명) 게임 축 방향은 가정하지 않고 기록으로 측정한다.
TEST_CASE("reversed world axes are measured instead of assumed") {
    CornerFixture f;
    f.set_records({{{100, 100}, {115, 105}}, {{100, 100}, {115, 105}}, {{100, 100}, {115, 105}}});
    ScreenMapping m;
    m.y_offset = 0;
    f.cal.apply(m);
    CHECK(m.project(100, 100, 115, 105) == I(240, 0));
    CHECK(m.project(100, 100, 100, 100) == I(960, 540));
}

// (앱으로서 설명) 기록끼리 축 방향이 반대면 명확한 오류로 거부한다.
TEST_CASE("conflicting axis directions are rejected with a clear error") {
    CornerFixture f;
    f.set_records({{{100, 100}, {85, 95}}, {{100, 100}, {85, 95}}, {{100, 100}, {115, 105}}, {{100, 100}, {115, 105}}});
    ScreenMapping mapping;
    CHECK(error_of([&] { f.cal.apply(mapping); }).find("방향이 서로 반대") != std::string::npos);
}

// (앱으로서 설명) Y 보정(y_offset)은 클릭 지점에만 영향을 주고 보정 기록과 계수 계산에는 영향을 주지 않는다.
TEST_CASE("y offset affects neither the records nor the calibration") {
    CornerFixture f;
    f.move(100, {100, 100});
    f.move(110, {200, 200});
    f.move(120, {300, 300});
    const json before = f.cal.records_json();
    ScreenMapping m1, m2;
    m1.y_offset = -200;
    m2.y_offset = 300;
    f.cal.apply(m1);
    f.cal.apply(m2);
    CHECK(f.cal.records_json() == before);
    CHECK(m1.x_coeff == m2.x_coeff);
    CHECK(m1.y_coeff == m2.y_coeff);
    CHECK(m1.project(100, 100, 100, 100) == I(960, 540));
    CHECK(m1.project(100, 100, 100, 100) == m2.project(100, 100, 100, 100));
    CHECK(m1.click_target(100, 100, 100, 100) == I(960, 340));
    CHECK(m2.click_target(100, 100, 100, 100) == I(960, 840));
}

// (앱으로서 설명) 화면 배치가 다른(다른 화면 좌표로 찍은) 옛 기록 파일은 읽지 않는다.
TEST_CASE("corner record loading rejects records from another screen layout") {
    CornerCalibration cal;
    CHECK(error_of([&] { cal.load(json::object()); }) == "이동 기록 파일 형식 오류");
    CHECK(error_of([&] {
              cal.load(json::array({json{{"start", {1, 2}}, {"end", {3, true}}, {"screen_start", {960, 540}},
                                         {"screen_target", {240, 0}}}}));
          }) == "이동 기록 좌표 형식 오류");
    CHECK(error_of([&] {
              cal.load(json::array({json{{"start", {1, 2}}, {"end", {3, 4}}, {"screen_start", {960, 540}}}}));
          }) == "기록의 화면 좌표가 현재 설정과 다릅니다.");
    CHECK(cal.records.empty());
}
