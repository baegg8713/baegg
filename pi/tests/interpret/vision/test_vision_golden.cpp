// Python 화면 판독 결과(tests/golden/vision.py 가 만든 tests/data/vision)와 C++ 판독을 비교한다.
/*
 * [파일 개요] tests/interpret/vision/test_vision_golden.cpp
 * (앱으로서 설명) 화면 판독 전체(미니맵 분석, 흰 박스, 마름모 마스크, 체력바, 퇴각 창)를 300장 이상의 골든 프레임으로 Python 판과 비교한다.
 *   실제 게임 캡처, 합성 프레임, 퇴각 메뉴·확인창, 이상한 입력이 섞여 있다. 마지막 TEST_CASE 는 모드별 판독 시간을 출력한다.
 * (개발지식을 위한 설명) 골든 데이터 구성: frames.bin(JPEG 들을 이어 붙인 하나의 바이너리) + cases.json(각 사례의 offset·length·기대값).
 *   큰 이미지를 파일 수백 개로 두지 않고 한 덩어리로 묶는 방식이다. 기대값 비교는 Diff 가 불일치 설명을 모아 한 번에 보여 준다.
 *   실수는 1e-6 이내면 같다고 본다(부동소수점 비교는 == 를 쓰지 않는다).
 */
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include "common/screen_geometry.hpp"
#include "interpret/vision/battle_scene.hpp"
#include "interpret/vision/frame_analysis.hpp"
#include "interpret/vision/minimap.hpp"

namespace vision = pi::interpret::vision;
namespace msg = pi::msg;
using nlohmann::json;

namespace {

// kHpCenterOffset 은 classify_battle_frame 의 기본 몬스터 중심 거리(frame px)다.
const double kHpCenterOffset = pi::common::desktop_to_frame_y(pi::common::kDefaultHpCenterOffsetPx);


// (언어/문법 설명) 집합체(aggregate) struct 라 cases.push_back({이름, jpeg, 기대값}) 처럼 중괄호로 바로 만들 수 있다.
struct GoldenCase {
    std::string name;
    std::vector<std::uint8_t> jpeg;
    json expected;
};

std::vector<GoldenCase> load_cases() {
    const std::string dir = std::string(PI_TEST_DATA) + "/vision/";
    // (언어/문법 설명) std::ios::binary 는 줄바꿈 변환 없이 바이트 그대로 읽게 한다.
    std::ifstream blob_file(dir + "frames.bin", std::ios::binary);
    // (언어/문법 설명) istreambuf_iterator 두 개(시작, 끝)로 파일 전체를 벡터에 읽는 관용구다. 바깥 괄호는 "가장 성가신 구문 분석"(함수 선언으로 해석) 문제를 피한다.
    std::vector<std::uint8_t> blob((std::istreambuf_iterator<char>(blob_file)), std::istreambuf_iterator<char>());
    std::ifstream cases_file(dir + "cases.json");
    const json root = json::parse(cases_file);
    std::vector<GoldenCase> cases;
    for (const auto& entry : root.at("cases")) {
        const auto offset = entry.at("offset").get<std::size_t>();
        const auto length = entry.at("length").get<std::size_t>();
        cases.push_back({entry.at("name").get<std::string>(),
                         std::vector<std::uint8_t>(blob.begin() + offset, blob.begin() + offset + length),
                         entry.at("expected")});
    }
    return cases;
}

// (개발지식을 위한 설명) 골든 파일을 한 번만 읽어 여러 TEST_CASE 가 공유한다(지연 초기화된 함수 안 static).
const std::vector<GoldenCase>& cases() {
    static const std::vector<GoldenCase> loaded = load_cases();
    return loaded;
}

// Diff 는 한 사례의 불일치 설명을 모은다.
struct Diff {
    std::vector<std::string> problems;
    void add(const std::string& where, const std::string& what) { problems.push_back(where + ": " + what); }
};

bool close(double a, double b) { return std::abs(a - b) <= 1e-6; }

void compare_points(Diff& diff, const std::string& where, const std::vector<msg::PointF>& actual, const json& expected) {
    if (actual.size() != expected.size()) {
        diff.add(where, "point count " + std::to_string(actual.size()) + " != " + std::to_string(expected.size()));
        return;
    }
    for (std::size_t i = 0; i < actual.size(); ++i) {
        const double x = expected[i][0].get<double>(), y = expected[i][1].get<double>();
        if (!close(actual[i].x, x) || !close(actual[i].y, y)) {
            std::ostringstream text;
            text << "point " << i << " (" << actual[i].x << "," << actual[i].y << ") != (" << x << "," << y << ")";
            diff.add(where, text.str());
        }
    }
}

void compare_camera(Diff& diff, const std::string& where, const std::optional<msg::CameraReading>& actual,
                    const json& expected) {
    if (expected.is_null() != !actual.has_value()) {
        diff.add(where, "camera presence differs");
        return;
    }
    if (!actual) return;
    const auto& center = expected.at("center");
    if (center.is_null() != !actual->center.has_value()) {
        diff.add(where, "center presence differs");
    } else if (actual->center && (!close(actual->center->x, center[0].get<double>()) ||
                                  !close(actual->center->y, center[1].get<double>()))) {
        diff.add(where, "center differs");
    }
    const auto& groups = expected.at("groups");
    if (groups.size() != actual->groups.size()) diff.add(where, "group keys differ (" + groups.dump() + ")");
    // (언어/문법 설명) nlohmann::json 의 items() 는 객체의 (키, 값) 쌍을 돌려주므로 구조적 바인딩으로 받을 수 있다.
    for (const auto& [key, points] : groups.items()) {
        const auto found = actual->groups.find(std::stoi(key));
        if (found == actual->groups.end()) {
            diff.add(where, "missing group " + key);
            continue;
        }
        compare_points(diff, where + ".groups[" + key + "]", found->second, points);
    }
}

void compare_scene(Diff& diff, const std::string& where, const std::optional<msg::BattleScene>& actual,
                   const json& expected) {
    if (expected.is_null() != !actual.has_value()) {
        diff.add(where, "scene presence differs");
        return;
    }
    if (!actual) return;
    if (actual->center_overlay != expected.at("overlay").get<bool>()) diff.add(where, "overlay differs");
    // 골든(Python)의 발밑점은 바 너비 비례(y+h+round(1.16w))였고 지금 몬스터 중심은 바 가운데 + 설정 거리라, 바 사각형만 Python 과 비교한다.
    // 중심이 전투 영역 밖인 바는 버려지므로, 두 규칙 중 한쪽에서만 영역 밖인 바는 다른 쪽 결과에 없어도 된다.
    auto playfield = [](double x, double y) {
        return pi::common::kPlayfieldLeft <= x && x < pi::common::kPlayfieldRight && pi::common::kPlayfieldTop <= y &&
               y < pi::common::kPlayfieldBottom;
    };
    std::vector<std::vector<int>> wanted;
    for (const auto& bar : expected.at("bars")) {
        const auto values = bar.get<std::vector<int>>();
        if (playfield(values[0] + values[2] / 2.0, values[1] + values[3] + kHpCenterOffset))
            wanted.push_back({values[0], values[1], values[2], values[3]});
    }
    std::vector<std::vector<int>> got;
    for (const auto& b : actual->bars) {
        if (b.anchor.x != b.x + b.w / 2.0 || b.anchor.y != b.y + b.h + kHpCenterOffset)
            diff.add(where, "anchor is not the bar middle plus the configured offset");
        const int old_foot_y = b.y + b.h + static_cast<int>(std::nearbyint(b.w * 1.16));
        // Python 규칙으로는 영역 밖이라 골든에 없는 바는 비교에서 뺀다.
        if (playfield(b.x + b.w / 2, old_foot_y)) got.push_back({b.x, b.y, b.w, b.h});
    }
    if (got != wanted) diff.add(where, "bars differ (" + std::to_string(got.size()) + " != " + std::to_string(wanted.size()) + ")");
}

msg::ReadingMode mode_of(const std::string& name) {
    if (name == "camera") return msg::ReadingMode::Camera;
    if (name == "retreat") return msg::ReadingMode::Retreat;
    return msg::ReadingMode::Pattern;
}

std::string retreat_name(msg::RetreatOverlay overlay) {
    // (언어/문법 설명) enum class 의 모든 값을 case 로 다루면 컴파일러가 빠진 값을 경고(-Wswitch)할 수 있다. 그래서 default 를 쓰지 않는다.
    switch (overlay) {
        case msg::RetreatOverlay::Menu: return "menu";
        case msg::RetreatOverlay::Dialog: return "dialog";
        case msg::RetreatOverlay::NoOverlay: return "none";
        case msg::RetreatOverlay::Unknown: break;
    }
    return "unknown";
}

void compare_classify(Diff& diff, const GoldenCase& c, const std::string& mode, const json& expected) {
    const auto actual = vision::classify_battle_frame(c.jpeg, mode_of(mode));
    const std::string where = "classify[" + mode + "]";
    if (actual.detail != expected.at("detail").get<std::string>()) {
        diff.add(where, "detail '" + actual.detail + "' != '" + expected.at("detail").get<std::string>() + "'");
    }
    const auto& direction = expected.at("direction");
    if (direction.is_null() != !actual.direction.has_value() ||
        (actual.direction && *actual.direction != direction.get<int>())) {
        diff.add(where, "direction differs");
    }
    compare_camera(diff, where + ".camera", actual.camera, expected.at("camera"));
    compare_scene(diff, where + ".scene", actual.scene, expected.at("scene"));
    const auto& pattern = expected.at("pattern");
    if (pattern.is_null() != !actual.pattern.has_value()) {
        diff.add(where, "pattern presence differs");
    } else if (actual.pattern) {
        if (actual.pattern->text != pattern.at("text").get<std::string>()) diff.add(where, "pattern text differs");
        if (actual.pattern->me != pattern.at("me").get<int>()) diff.add(where, "pattern me differs");
        if (actual.pattern->others != pattern.at("others").get<std::vector<int>>()) diff.add(where, "others differ");
        if (actual.pattern->exception) diff.add(where, "pattern marked exception");
        compare_points(diff, where + ".allies", actual.pattern->allies, pattern.at("allies"));
    }
    if (mode == "retreat" && actual.retreat == msg::RetreatOverlay::Unknown &&
        expected.at("detail").get<std::string>() != vision::kResolutionReason) {
        diff.add(where, "retreat unknown");
    }
}

void compare_decoded(Diff& diff, const GoldenCase& c) {
    const auto& e = c.expected;
    const cv::Mat frame = cv::imdecode(c.jpeg, cv::IMREAD_COLOR);
    const auto analysis = vision::analyze(frame);
    const auto& d = analysis.detection;
    const auto& a = e.at("analyze");
    if (a.at("me").is_null() != !d.me.has_value() || (d.me && *d.me != a.at("me").get<int>())) {
        diff.add("analyze", "me differs");
    }
    if (d.others != a.at("others").get<std::vector<int>>()) diff.add("analyze", "others differ");
    if (d.reason != a.at("reason").get<std::string>()) diff.add("analyze", "reason '" + d.reason + "'");
    if (d.valid() != a.at("valid").get<bool>()) diff.add("analyze", "valid differs");
    if (d.output() != a.at("output").get<std::string>()) diff.add("analyze", "output differs");
    const auto& clusters = a.at("clusters");
    if (clusters.size() != d.clusters.size()) {
        diff.add("analyze", "cluster count differs");
    } else {
        for (std::size_t i = 0; i < clusters.size(); ++i) {
            if (!close(d.clusters[i].x, clusters[i][0].get<double>()) ||
                !close(d.clusters[i].y, clusters[i][1].get<double>()) || d.clusters[i].count != clusters[i][2].get<int>()) {
                diff.add("analyze", "cluster " + std::to_string(i) + " differs");
            }
        }
    }
    const auto& sides = a.at("box_sides");
    if (sides.size() != d.box_sides.size()) diff.add("analyze", "box_sides keys differ");
    for (const auto& [key, names] : sides.items()) {
        const auto found = d.box_sides.find(std::stoi(key));
        if (found == d.box_sides.end() || vision::side_names(found->second) != names.get<std::vector<std::string>>()) {
            diff.add("analyze", "box_sides[" + key + "] differs");
        }
    }
    std::vector<std::vector<int>> lines;
    for (const auto& line : d.white_lines) lines.push_back({line[0], line[1], line[2], line[3]});
    if (lines != a.at("white_lines").get<std::vector<std::vector<int>>>()) diff.add("analyze", "white_lines differ");

    const cv::Mat& roi = analysis.roi;
    const auto boxes = vision::find_white_boxes(roi);
    const auto& expected_boxes = e.at("boxes");
    if (boxes.size() != expected_boxes.size()) {
        diff.add("boxes", "count differs");
    } else {
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            const auto& b = expected_boxes[i];
            const auto& r = boxes[i].rect;
            if (r.x != b[0].get<int>() || r.y != b[1].get<int>() || r.width != b[2].get<int>() ||
                r.height != b[3].get<int>() ||
                vision::side_names(boxes[i].sides) != b[4].get<std::vector<std::string>>()) {
                diff.add("boxes", "box " + std::to_string(i) + " differs");
            }
        }
    }
    const cv::Mat mask = vision::diamond_mask(roi);
    std::int64_t count = 0, position = 0;
    for (int r = 0; r < mask.rows; ++r) {
        for (int col = 0; col < mask.cols; ++col) {
            // (언어/문법 설명) cv::Mat::at<T>(행, 열) 은 픽셀 하나를 T 타입으로 읽는다(범위 검사는 디버그 빌드에서만).
            if (mask.at<std::uint8_t>(r, col)) {
                ++count;
                // (개발지식을 위한 설명) 마스크 전체를 저장하지 않고 "켜진 픽셀 수 + 위치 합" 두 숫자로 요약해 비교한다(가벼운 지문 비교).
                position += std::int64_t(r) * mask.cols + col;
            }
        }
    }
    if (count != e.at("diamond")[0].get<std::int64_t>() || position != e.at("diamond")[1].get<std::int64_t>()) {
        diff.add("diamond", "mask differs");
    }
    compare_camera(diff, "camera_plain", vision::observe_camera(roi), e.at("camera_plain"));
    compare_camera(diff, "camera_dim", vision::observe_camera(roi, {3, 6, 9, 12}), e.at("camera_dim"));
    compare_scene(diff, "scene", vision::observe_battle_scene(frame, kHpCenterOffset), e.at("scene"));
    if (retreat_name(vision::detect_retreat_overlay(frame)) != e.at("retreat").get<std::string>()) {
        diff.add("retreat", "overlay differs");
    }
}

}  // namespace

// (개발지식을 위한 설명) 골든 데이터 자체가 충분히 다양한지(유효 배치·예외·메뉴·확인창·체력바 수) 확인하는 "데이터에 대한 테스트"다.
TEST_CASE("Golden data covers real captures, synthetic frames, retreat dialogs and odd inputs") {
    const auto& all = cases();
    REQUIRE(all.size() > 300);
    int valid = 0, exception = 0, menus = 0, dialogs = 0, bars = 0;
    for (const auto& c : all) {
        const auto& pattern = c.expected.at("classify").at("pattern");
        // (언어/문법 설명) bool 을 int 에 더하면 true 는 1, false 는 0 으로 바뀐다(개수 세기 관용구).
        valid += !pattern.at("pattern").is_null();
        exception += pattern.at("detail").get<std::string>().starts_with("예외 패턴");
        if (c.expected.contains("retreat")) {
            menus += c.expected.at("retreat") == "menu";
            dialogs += c.expected.at("retreat") == "dialog";
            bars += static_cast<int>(c.expected.at("scene").at("bars").size());
        }
    }
    CHECK(valid >= 30);
    CHECK(exception >= 30);
    CHECK(menus >= 5);
    CHECK(dialogs >= 5);
    CHECK(bars >= 50);
}

// (앱으로서 설명) 앱이 실제로 부르는 진입점 classify_battle_frame 을 세 판독 모드 모두에서 Python 과 비교한다.
TEST_CASE("classify_battle_frame matches Python for every golden frame and mode") {
    int failures = 0;
    for (const auto& c : cases()) {
        Diff diff;
        for (const char* mode : {"pattern", "camera", "retreat"}) {
            compare_classify(diff, c, mode, c.expected.at("classify").at(mode));
        }
        if (!diff.problems.empty()) {
            ++failures;
            INFO(c.name);
            for (const auto& problem : diff.problems) UNSCOPED_INFO(problem);
            CHECK(diff.problems.empty());
        }
    }
    CHECK(failures == 0);
}

// (앱으로서 설명) 진입점 아래의 부품 함수(analyze, find_white_boxes, diamond_mask, observe_camera 등)를 하나씩 비교해 어디서 어긋났는지 좁힌다.
TEST_CASE("Minimap, health bar and retreat functions match Python on decoded golden frames") {
    int failures = 0;
    for (const auto& c : cases()) {
        if (!c.expected.contains("analyze")) continue;
        Diff diff;
        compare_decoded(diff, c);
        if (!diff.problems.empty()) {
            ++failures;
            INFO(c.name);
            for (const auto& problem : diff.problems) UNSCOPED_INFO(problem);
            CHECK(diff.problems.empty());
        }
    }
    CHECK(failures == 0);
}

// (앱으로서 설명) Pi 에서 프레임 한 장 판독 시간을 가늠하려고 평균·최대 시간을 출력한다(단언보다 측정 목적).
TEST_CASE("Frame reading time per mode is reported") {
    // (언어/문법 설명) 블록 안의 using 별칭: 이 TEST_CASE 안에서만 clock 이 steady_clock 을 뜻한다.
    using clock = std::chrono::steady_clock;
    std::vector<const GoldenCase*> frames;
    for (const auto& c : cases()) {
        if (c.expected.contains("analyze")) frames.push_back(&c);
    }
    REQUIRE(!frames.empty());
    // (언어/문법 설명) duration<double, std::micro> 로 바꾸면 마이크로초 단위 실수 값을 얻는다.
    auto micros = [](clock::duration d) { return std::chrono::duration<double, std::micro>(d).count(); };
    double decode = 0;
    for (const auto* c : frames) {
        const auto start = clock::now();
        const cv::Mat frame = cv::imdecode(c->jpeg, cv::IMREAD_COLOR);
        decode += micros(clock::now() - start);
    }
    std::cout << "[vision timing] " << frames.size() << " frames, JPEG decode avg " << decode / frames.size() / 1000
              << " ms\n";
    for (const char* mode : {"pattern", "camera", "retreat"}) {
        double total = 0, worst = 0;
        for (const auto* c : frames) {
            const auto start = clock::now();
            const auto result = vision::classify_battle_frame(c->jpeg, mode_of(mode));
            const double elapsed = micros(clock::now() - start);
            total += elapsed;
            worst = std::max(worst, elapsed);
            CHECK(!result.detail.empty());
        }
        std::cout << "[vision timing] classify " << mode << " (decode included) avg " << total / frames.size() / 1000
                  << " ms, max " << worst / 1000 << " ms\n";
    }
}
