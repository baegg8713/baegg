// 저장 adapter 버스 종단 테스트: 임시 디렉터리에 설정·진단·영상 기록·거절 사진을 쓰고 파일 내용을 확인한다.
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "adapters/storage/file_util.hpp"
#include "adapters/storage/storage_adapter.hpp"
#include "bus/bus.hpp"
#include "common/py_json.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/storage.hpp"

namespace fs = std::filesystem;
using namespace pi;
using Bytes = std::vector<std::uint8_t>;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        char pattern[] = "/tmp/pi_storage_test_XXXXXX";
        path = mkdtemp(pattern);
    }
    ~TempDir() { fs::remove_all(path); }
};

double mono() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <class Pred>
bool pump(bus::Bus& bus, Pred pred, double seconds = 5) {
    double deadline = mono() + seconds;
    while (!pred()) {
        if (mono() > deadline) return false;
        bus.wait(std::chrono::milliseconds(5));
        bus.dispatch();
    }
    return true;
}

std::string slurp(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> lines_of(const fs::path& path) {
    std::vector<std::string> lines;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

Bytes real_jpeg() {
    cv::Mat image(8, 12, CV_8UC3, cv::Scalar(10, 200, 30));
    std::vector<std::uint8_t> out;
    cv::imencode(".jpg", image, out);
    return out;
}

struct Harness {
    TempDir dir;
    bus::Bus bus;
    bus::Recorder<msg::ConfigLoaded> loaded{bus};
    bus::Recorder<msg::ConfigSaved> saved{bus};
    bus::Recorder<msg::LogLine> logs{bus};
    bus::Recorder<msg::TraceOpened> opened{bus};
    bus::Recorder<msg::TraceStats> stats{bus};
    std::unique_ptr<adapters::StorageAdapter> adapter;
    adapters::StoragePaths paths;
    explicit Harness(std::vector<std::string> command = {"/bin/sh", "-c", "exit 0"}, double timeout = 60) {
        paths.config_dir = (dir.path / "config").string();
        paths.log_dir = (dir.path / "logs").string();
        paths.satiety_sequence = (dir.path / "포만감.json").string();
        paths.reason_command = std::move(command);
        paths.reason_timeout_s = timeout;
        adapter = std::make_unique<adapters::StorageAdapter>(bus, paths);
    }
    ~Harness() { adapter->stop(); }
    bool has_log(const std::string& text) {
        for (const auto& line : logs.messages)
            if (line.text == text) return true;
        return false;
    }
    bool has_log_prefix(const std::string& text) {
        for (const auto& line : logs.messages)
            if (line.text.rfind(text, 0) == 0) return true;
        return false;
    }
    const msg::ConfigLoaded* last_loaded(msg::ConfigName name) {
        const msg::ConfigLoaded* found = nullptr;
        for (const auto& m : loaded.messages)
            if (m.name == name) found = &m;
        return found;
    }
    void publish(auto message) {
        bus.publish(std::move(message));
        bus.dispatch();
    }
};

}  // namespace

TEST_CASE("Saved configs round trip through reload in Python indent format", "[storage]") {
    Harness h;
    msg::Json mapping = {{"viewport", {240, 0, 1680, 1080}}, {"y_offset", -80}, {"samples", msg::Json::array()},
                         {"method", "한글"}};
    h.publish(msg::SaveConfig{msg::ConfigName::Mapping, mapping, 1});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 1; }));
    CHECK(h.saved.last().ok);
    CHECK(h.saved.last().request_id == 1);
    fs::path file = fs::path(h.paths.config_dir) / "mapping.json";
    CHECK(slurp(file) == common::py_dumps(mapping, 2));
    CHECK(slurp(file).find("\"method\": \"한글\"") != std::string::npos);
    CHECK_FALSE(fs::exists(fs::path(h.paths.config_dir) / "mapping.tmp"));

    h.publish(msg::ReloadConfigs{});
    REQUIRE(pump(h.bus, [&] { return h.loaded.size() == 5; }));
    const auto* m = h.last_loaded(msg::ConfigName::Mapping);
    REQUIRE(m);
    CHECK(m->exists);
    CHECK(m->error.empty());
    CHECK(m->data == mapping);
    for (auto name : {msg::ConfigName::CornerRecords, msg::ConfigName::BattleInputs, msg::ConfigName::SequenceButtons,
                      msg::ConfigName::SatietySequence}) {
        const auto* other = h.last_loaded(name);
        REQUIRE(other);
        CHECK_FALSE(other->exists);
        CHECK(other->data.is_null());
    }
}

TEST_CASE("Python indent dump matches json.dumps indent 2", "[storage]") {
    nlohmann::ordered_json value = nlohmann::ordered_json::parse(R"({"b": [1, {"c": []}], "a": {}, "s": "한글\n"})");
    CHECK(common::py_dumps(value, 2) ==
          "{\n  \"b\": [\n    1,\n    {\n      \"c\": []\n    }\n  ],\n  \"a\": {},\n  \"s\": \"한글\\n\"\n}");
    CHECK(common::py_dumps(value) == "{\"b\": [1, {\"c\": []}], \"a\": {}, \"s\": \"한글\\n\"}");
}

TEST_CASE("Battle inputs get a trailing newline and null data deletes the file", "[storage]") {
    Harness h;
    msg::Json inputs = {{"start", msg::Json::array()}};
    h.publish(msg::SaveConfig{msg::ConfigName::BattleInputs, inputs, 2});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 1; }));
    fs::path file = fs::path(h.paths.config_dir) / "battle_inputs.json";
    CHECK(slurp(file) == common::py_dumps(inputs, 2) + "\n");
    h.publish(msg::SaveConfig{msg::ConfigName::BattleInputs, nullptr, 3});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 2; }));
    CHECK(h.saved.last().ok);
    CHECK_FALSE(fs::exists(file));
    // 없는 파일을 지워도 성공이다(Python unlink(missing_ok) 와 같다).
    h.publish(msg::SaveConfig{msg::ConfigName::BattleInputs, nullptr, 4});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 3; }));
    CHECK(h.saved.last().ok);
}

TEST_CASE("Atomic save replaces the old file and failures keep it", "[storage]") {
    Harness h;
    fs::path file = fs::path(h.paths.config_dir) / "corner_records.json";
    std::ofstream(file) << "[1]";
    h.publish(msg::SaveConfig{msg::ConfigName::CornerRecords, msg::Json::array({2}), 5});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 1; }));
    CHECK(slurp(file) == "[\n  2\n]");
    // 임시 파일 자리를 디렉터리로 막으면 쓰기가 실패하고 원본은 그대로다.
    fs::create_directory(fs::path(h.paths.config_dir) / "corner_records.tmp");
    h.publish(msg::SaveConfig{msg::ConfigName::CornerRecords, msg::Json::array({3}), 6});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 2; }));
    CHECK_FALSE(h.saved.last().ok);
    CHECK(h.saved.last().error.rfind("[Errno ", 0) == 0);
    CHECK(slurp(file) == "[\n  2\n]");
    // request_id 가 0 이면 결과 대신 로그로 알린다.
    h.publish(msg::SaveConfig{msg::ConfigName::CornerRecords, msg::Json::array({4}), 0});
    REQUIRE(pump(h.bus, [&] { return h.has_log_prefix("설정 저장 실패 · corner_records.json · [Errno "); }));
    CHECK(h.saved.size() == 2);
}

TEST_CASE("Satiety sequence is read only, BOM tolerant and reloaded when it changes", "[storage]") {
    Harness h;
    std::ofstream(h.paths.satiety_sequence) << "\xEF\xBB\xBF[{\"wait\": 100}]";
    h.publish(msg::SaveConfig{msg::ConfigName::SatietySequence, msg::Json::array(), 1});
    REQUIRE(pump(h.bus, [&] { return h.saved.size() == 1; }));
    CHECK_FALSE(h.saved.last().ok);
    CHECK(h.saved.last().error == "포만감.json 은 읽기 전용입니다.");

    h.publish(msg::ReloadConfigs{});
    REQUIRE(pump(h.bus, [&] { return h.loaded.size() == 5; }));
    const auto* satiety = h.last_loaded(msg::ConfigName::SatietySequence);
    REQUIRE(satiety);
    CHECK(satiety->data == msg::Json::parse(R"([{"wait": 100}])"));

    std::ofstream(h.paths.satiety_sequence) << "[{\"wait\": 250}, {\"wait\": 1}]";
    REQUIRE(pump(h.bus, [&] { return h.loaded.size() == 6; }, 3));
    CHECK(h.loaded.last().name == msg::ConfigName::SatietySequence);
    CHECK(h.loaded.last().data == msg::Json::parse(R"([{"wait": 250}, {"wait": 1}])"));

    std::ofstream(h.paths.satiety_sequence) << "[{broken";
    REQUIRE(pump(h.bus, [&] { return h.loaded.size() == 7; }, 3));
    CHECK(h.loaded.last().exists);
    CHECK(h.loaded.last().data.is_null());
    CHECK_FALSE(h.loaded.last().error.empty());

    fs::remove(h.paths.satiety_sequence);
    REQUIRE(pump(h.bus, [&] { return h.loaded.size() == 8; }, 3));
    CHECK_FALSE(h.loaded.last().exists);
}

TEST_CASE("Arbitrary JSON files are read and written atomically", "[storage]") {
    Harness h;
    bus::Recorder<msg::JsonFileRead> read(h.bus);
    bus::Recorder<msg::JsonFileWritten> written(h.bus);
    std::string path = (h.dir.path / "seq" / "steps.json").string();
    msg::Json steps = msg::Json::parse(R"([{"goto": {"x": 1, "y": 2}}, {"wait": 30}])");
    h.publish(msg::WriteJsonFile{1, path, steps});
    REQUIRE(pump(h.bus, [&] { return written.size() == 1; }));
    CHECK(written.last().ok);
    CHECK(slurp(path) == common::py_dumps(steps, 2));
    h.publish(msg::ReadJsonFile{2, path});
    REQUIRE(pump(h.bus, [&] { return read.size() == 1; }));
    CHECK(read.last().ok);
    CHECK(read.last().data == steps);
    h.publish(msg::ReadJsonFile{3, (h.dir.path / "missing.json").string()});
    REQUIRE(pump(h.bus, [&] { return read.size() == 2; }));
    CHECK_FALSE(read.last().ok);
    CHECK(read.last().error.rfind("[Errno 2] No such file or directory: '", 0) == 0);
}

TEST_CASE("Trace writes start, frame and end lines with Python field order", "[storage]") {
    Harness h;
    h.publish(msg::TraceOpen{1, 7});
    REQUIRE(h.opened.size() == 1);
    fs::path folder = h.opened.last().path;
    CHECK(folder.parent_path() == fs::path(h.paths.log_dir) / "battle_diagnostics");
    CHECK(std::regex_match(folder.filename().string(), std::regex(R"(\d{8}_\d{6}_\d{6}_battle_7)")));
    REQUIRE(h.stats.size() == 1);
    CHECK(h.stats.last().dropped == 0);

    h.publish(msg::TraceEvent{1, "start", {{"fps", 10}, {"connection", 3}}, nullptr});
    Bytes jpeg{0xFF, 0xD8, 1, 2, 0xFF, 0xD9};
    h.publish(msg::TraceEvent{1, "frame", {{"detail", "전투"}}, msg::make_bytes(jpeg)});
    h.publish(msg::TraceEvent{1, "end", {{"stage", "앱 종료"}, {"dropped", 0}}, nullptr});
    h.publish(msg::TraceClose{1});
    h.publish(msg::TraceEvent{1, "late", {}, nullptr});
    fs::path manifest = folder / "trace.jsonl";
    REQUIRE(pump(h.bus, [&] { return lines_of(manifest).size() == 3; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto lines = lines_of(manifest);
    REQUIRE(lines.size() == 3);
    CHECK(std::regex_match(lines[0], std::regex(R"(\{"event": "start", "time": "\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}", )"
                                                R"("monotonic": [0-9.e+]+, "connection": 3, "fps": 10\})")));
    auto frame = nlohmann::json::parse(lines[1]);
    CHECK(frame["detail"] == "전투");
    std::string image = frame["image"];
    char expected[64];
    std::snprintf(expected, sizeof expected, "%.6f_frame.jpg", frame["monotonic"].get<double>());
    CHECK(image == expected);
    CHECK(slurp(folder / image) == std::string(jpeg.begin(), jpeg.end()));
    CHECK_FALSE(frame.contains("sha256"));
    CHECK(nlohmann::json::parse(lines[2])["stage"] == "앱 종료");
}

TEST_CASE("Trace keeps at most 240 unnamed images per folder", "[storage]") {
    Harness h;
    h.publish(msg::TraceOpen{1, 1});
    fs::path folder = h.opened.last().path;
    auto image = msg::make_bytes({0xFF, 0xD8, 0xFF, 0xD9});
    for (int i = 0; i < 242; ++i) {
        h.publish(msg::TraceEvent{1, "frame", {{"index", i}}, image});
        // 큐(64)가 넘치지 않게 쓰기를 기다린다.
        if (i % 32 == 31) REQUIRE(pump(h.bus, [&] { return lines_of(folder / "trace.jsonl").size() == std::size_t(i + 1); }));
    }
    REQUIRE(pump(h.bus, [&] { return lines_of(folder / "trace.jsonl").size() == 242; }));
    auto lines = lines_of(folder / "trace.jsonl");
    auto last = nlohmann::json::parse(lines.back());
    CHECK(last["image_limit_reached"] == true);
    CHECK_FALSE(last.contains("image"));
    CHECK(nlohmann::json::parse(lines[239]).contains("image"));
    CHECK(nlohmann::json::parse(lines[240])["image_limit_reached"] == true);
    // 파일 이름이 monotonic 마이크로초라 같은 순간의 기록은 같은 파일을 덮어쓴다(Python 과 같다). 그래서 기록 줄로 센다.
    std::size_t with_image = 0;
    for (const auto& line : lines) with_image += nlohmann::json::parse(line).contains("image");
    CHECK(with_image == 240);
    CHECK(h.stats.last().dropped == 0);
}

TEST_CASE("Trace queue overflow drops entries and reports the count", "[storage]") {
    Harness h;
    h.publish(msg::TraceOpen{1, 1});
    auto image = msg::make_bytes(Bytes(200000, 0x55));
    for (int i = 0; i < 400; ++i) h.bus.publish(msg::TraceEvent{1, "frame", {{"index", i}}, image});
    h.bus.dispatch();
    REQUIRE(pump(h.bus, [&] { return h.stats.size() > 1; }));
    CHECK(h.stats.last().dropped > 0);
    CHECK(h.stats.last().dropped == h.stats.size() - 1);
}

TEST_CASE("Recording frames are archived with sequence and sender time names and sha256", "[storage]") {
    Harness h;
    Bytes jpeg{0xFF, 0xD8, 1, 2, 0xFF, 0xD9};
    msg::FrameReceived frame;
    frame.jpeg = msg::make_bytes(jpeg);
    frame.recording = 1780000000123456789;
    frame.timing.frame_id = 12;
    frame.timing.sequence = 5;
    frame.timing.sender_ns = 99;
    frame.timing.bytes = 6;
    frame.timing.expected_fps = 20;
    frame.timing.scheduled_at = 1.5;
    frame.timing.received_at = 1.75;
    frame.timing.request_wall_ns = 10;
    frame.timing.received_wall_ns = 11;
    frame.timing.frame_request = "R";
    h.publish(frame);
    msg::FrameReceived unrecorded = frame;
    unrecorded.recording.reset();
    h.publish(unrecorded);
    fs::path folder = fs::path(h.paths.log_dir) / "video_rx" / "rejection_1780000000123456789";
    REQUIRE(pump(h.bus, [&] { return lines_of(folder / "frames.jsonl").size() == 1; }));
    CHECK(slurp(folder / "00000005_99.jpg") == std::string(jpeg.begin(), jpeg.end()));
    auto line = lines_of(folder / "frames.jsonl")[0];
    CHECK(line.find("\"frame_id\": 12, \"sequence\": 5, \"sender_ns\": 99, \"bytes\": 6, \"expected_fps\": 20, "
                    "\"scheduled_at\": 1.5, \"received_at\": 1.75, \"request_wall_ns\": 10, \"received_wall_ns\": 11, "
                    "\"ready_at\": null, \"analyzed_wall_ns\": null, \"frame_request\": \"R\", "
                    "\"image\": \"00000005_99.jpg\", "
                    "\"sha256\": \"c1c2b34cac7879f01428e2157695950295b52352e37dfacee95c14bb44ab4578\", "
                    "\"dropped\": 0}") != std::string::npos);
    CHECK(line.rfind("{\"event\": \"received\", \"time\": ", 0) == 0);
}

TEST_CASE("Sha256 matches hashlib", "[storage]") {
    using adapters::storage_detail::sha256_hex;
    std::string abc = "abc";
    CHECK(sha256_hex(reinterpret_cast<const std::uint8_t*>(abc.data()), abc.size()) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    std::string many(1000, 'a');
    CHECK(sha256_hex(reinterpret_cast<const std::uint8_t*>(many.data()), many.size()) ==
          "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");
}

TEST_CASE("Reason frame is saved as PNG and the post process runs", "[storage]") {
    Harness h;
    msg::FrameReceived frame;
    frame.reason = true;
    frame.jpeg = msg::make_bytes(real_jpeg());
    h.publish(frame);
    REQUIRE(pump(h.bus, [&] { return h.has_log("전투 거절 14 사진 후처리 완료"); }));
    fs::path png = fs::path(h.paths.log_dir) / "14" / "reason.png";
    CHECK(h.has_log("전투 거절 14 사진 저장 · " + png.string()));
    cv::Mat image = cv::imread(png.string());
    CHECK(image.cols == 12);
    CHECK(image.rows == 8);
    CHECK_FALSE(fs::exists(fs::path(h.paths.log_dir) / "14" / "reason.tmp"));
    // 거절 사진은 영상 기록에 넣지 않는다.
    CHECK_FALSE(fs::exists(fs::path(h.paths.log_dir) / "video_rx"));
}

TEST_CASE("A hanging post process is killed after the timeout", "[storage]") {
    Harness h({"/bin/sh", "-c", "sleep 5"}, 0.3);
    msg::FrameReceived frame;
    frame.reason = true;
    frame.jpeg = msg::make_bytes(real_jpeg());
    double started = mono();
    h.publish(frame);
    REQUIRE(pump(h.bus, [&] { return h.has_log("전투 거절 14 사진 후처리 시간 초과 · 0.3초 뒤 강제 종료"); }));
    CHECK(mono() - started < 2.0);
}

TEST_CASE("Post process exit code and spawn failure are logged", "[storage]") {
    {
        Harness h({"/bin/sh", "-c", "exit 3"});
        msg::FrameReceived frame;
        frame.reason = true;
        frame.jpeg = msg::make_bytes(real_jpeg());
        h.publish(frame);
        REQUIRE(pump(h.bus, [&] { return h.has_log("전투 거절 14 사진 후처리 실패 · 종료 코드 3"); }));
    }
    {
        Harness h({"/nonexistent/python", "x.py"});
        msg::FrameReceived frame;
        frame.reason = true;
        frame.jpeg = msg::make_bytes(real_jpeg());
        h.publish(frame);
        REQUIRE(pump(h.bus, [&] {
            return h.has_log("전투 거절 14 사진 후처리 시작 실패 · [Errno 2] No such file or directory: "
                             "'/nonexistent/python'");
        }));
    }
}

TEST_CASE("An undecodable reason frame is not saved and runs nothing", "[storage]") {
    Harness h;
    msg::FrameReceived frame;
    frame.reason = true;
    frame.jpeg = msg::make_bytes({1, 2, 3});
    h.publish(frame);
    REQUIRE(pump(h.bus, [&] { return h.has_log("전투 거절 14 사진 저장 실패 · JPEG 해석 실패"); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    h.bus.dispatch();
    CHECK_FALSE(h.has_log("전투 거절 14 사진 후처리 완료"));
}

TEST_CASE("Log lines are appended to application.log with the local clock", "[storage]") {
    Harness h;
    h.publish(msg::LogLine{"캡처 종료", "ui"});
    h.publish(msg::LogLine{"두 번째", ""});
    fs::path file = fs::path(h.paths.log_dir) / "application.log";
    REQUIRE(pump(h.bus, [&] { return lines_of(file).size() == 2; }));
    auto lines = lines_of(file);
    CHECK(std::regex_match(lines[0], std::regex(R"(\d\d:\d\d:\d\d 캡처 종료)")));
    CHECK(std::regex_match(lines[1], std::regex(R"(\d\d:\d\d:\d\d 두 번째)")));
}

TEST_CASE("Shutdown flushes queued trace entries and ignores later ones", "[storage]") {
    Harness h;
    h.publish(msg::TraceOpen{1, 2});
    fs::path folder = h.opened.last().path;
    for (int i = 0; i < 10; ++i) h.bus.publish(msg::TraceEvent{1, "frame", {{"index", i}}, nullptr});
    h.bus.publish(msg::Shutdown{});
    h.bus.publish(msg::TraceEvent{1, "after", {}, nullptr});
    h.bus.dispatch();
    h.adapter->stop();
    auto lines = lines_of(folder / "trace.jsonl");
    CHECK(lines.size() == 10);
}
