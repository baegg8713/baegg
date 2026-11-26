// Python 화면 판독 결과(tests/golden/vision.py 가 만든 tests/data/vision)와 C++ 판독을 비교한다.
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

#include "interpret/vision/battle_scene.hpp"
#include "interpret/vision/frame_analysis.hpp"
#include "interpret/vision/minimap.hpp"

namespace vision = pi::interpret::vision;
namespace msg = pi::msg;
using nlohmann::json;

namespace {

struct GoldenCase {
    std::string name;
    std::vector<std::uint8_t> jpeg;
    json expected;
};

std::vector<GoldenCase> load_cases() {
    const std::string dir = std::string(PI_TEST_DATA) + "/vision/";
    std::ifstream blob_file(dir + "frames.bin", std::ios::binary);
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
    const auto& bars = expected.at("bars");
    if (bars.size() != actual->bars.size()) {
        diff.add(where, "bar count " + std::to_string(actual->bars.size()) + " != " + std::to_string(bars.size()));
        return;
    }
    for (std::size_t i = 0; i < bars.size(); ++i) {
        const auto& b = actual->bars[i];
        const std::vector<int> got{b.x, b.y, b.w, b.h, int(b.anchor.x), int(b.anchor.y)};
        if (got != bars[i].get<std::vector<int>>()) diff.add(where, "bar " + std::to_string(i) + " differs");
    }
}

msg::ReadingMode mode_of(const std::string& name) {
    if (name == "camera") return msg::ReadingMode::Camera;
    if (name == "retreat") return msg::ReadingMode::Retreat;
    return msg::ReadingMode::Pattern;
}

std::string retreat_name(msg::RetreatOverlay overlay) {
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
            if (mask.at<std::uint8_t>(r, col)) {
                ++count;
                position += std::int64_t(r) * mask.cols + col;
            }
        }
    }
    if (count != e.at("diamond")[0].get<std::int64_t>() || position != e.at("diamond")[1].get<std::int64_t>()) {
        diff.add("diamond", "mask differs");
    }
    compare_camera(diff, "camera_plain", vision::observe_camera(roi), e.at("camera_plain"));
    compare_camera(diff, "camera_dim", vision::observe_camera(roi, {3, 6, 9, 12}), e.at("camera_dim"));
    compare_scene(diff, "scene", vision::observe_battle_scene(frame), e.at("scene"));
    if (retreat_name(vision::detect_retreat_overlay(frame)) != e.at("retreat").get<std::string>()) {
        diff.add("retreat", "overlay differs");
    }
}

}  // namespace

TEST_CASE("Golden data covers real captures, synthetic frames, retreat dialogs and odd inputs") {
    const auto& all = cases();
    REQUIRE(all.size() > 300);
    int valid = 0, exception = 0, menus = 0, dialogs = 0, bars = 0;
    for (const auto& c : all) {
        const auto& pattern = c.expected.at("classify").at("pattern");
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

TEST_CASE("Frame reading time per mode is reported") {
    using clock = std::chrono::steady_clock;
    std::vector<const GoldenCase*> frames;
    for (const auto& c : cases()) {
        if (c.expected.contains("analyze")) frames.push_back(&c);
    }
    REQUIRE(!frames.empty());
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
