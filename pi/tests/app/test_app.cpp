// 통합 테스트: 실제 계층과 adapter 를 App 으로 모두 붙이고 외부 경계만 대역으로 바꿔(HID=SimulatedTransport, 캡처=pcapng 파일,
// 화면=루프백 가짜 송신기, 저장=임시 디렉터리) 엔진 스레드가 도는 그대로 메시지가 한 바퀴 도는지 확인한다.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <pcap/pcap.h>

#include "app/app.hpp"
#include "app/app_options.hpp"
#include "bus/bus.hpp"
#include "decide/screen_mapping.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

using namespace pi;
using namespace std::chrono_literals;
using Json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

template <class M>
class Probe {
public:
    explicit Probe(bus::Bus& bus) {
        bus.subscribe<M>([this](const M& message) {
            {
                std::lock_guard lock(mutex_);
                messages_.push_back(message);
            }
            wake_.notify_all();
        });
    }

    std::optional<M> wait(std::function<bool(const M&)> pred, std::chrono::milliseconds timeout = 5s) {
        std::unique_lock lock(mutex_);
        std::optional<M> found;
        wake_.wait_for(lock, timeout, [&] {
            for (const auto& message : messages_)
                if (pred(message)) {
                    found = message;
                    return true;
                }
            return false;
        });
        return found;
    }

    std::optional<M> wait_any(std::chrono::milliseconds timeout = 5s) {
        return wait([](const M&) { return true; }, timeout);
    }

    std::vector<M> all() const {
        std::lock_guard lock(mutex_);
        return messages_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<M> messages_;
};

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device random;
        path = fs::temp_directory_path() / ("pi_app_test_" + std::to_string(random()) + std::to_string(random()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

struct Sender {
    int fd = -1;
    explicit Sender(std::uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0)
            throw std::runtime_error("connect failed");
    }
    ~Sender() {
        if (fd >= 0) ::close(fd);
    }
    char command(int timeout_ms = 3000) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, timeout_ms) <= 0) throw std::runtime_error("read timeout");
        char c = 0;
        if (::recv(fd, &c, 1, 0) != 1) throw std::runtime_error("eof");
        return c;
    }
    void frame(const std::string& magic, std::uint64_t sequence, std::uint64_t sender_ns,
               const std::vector<std::uint8_t>& body) {
        std::vector<std::uint8_t> out(magic.begin(), magic.end());
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(sequence >> s));
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(sender_ns >> s));
        const auto n = static_cast<std::uint32_t>(body.size());
        for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(n >> s));
        out.insert(out.end(), body.begin(), body.end());
        REQUIRE(::send(fd, out.data(), out.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(out.size()));
    }
};

Json ready_mapping() {
    Json mapping = Json::parse(decide::ScreenMapping().to_json().dump());
    mapping["viewport"] = Json::array({240, 0, 1680, 1080});
    mapping["y_offset"] = -60.0;
    // 타일 하나가 1px 인 보정이다. 녹화 캡처의 엔티티가 내 캐릭터에서 멀어도 화면 안으로 투영되게 일부러 작게 잡는다.
    mapping["samples"] = Json::array({Json::array({0, 0, 960, 540}), Json::array({10, 0, 970, 540}),
                                      Json::array({0, 10, 960, 550})});
    return mapping;
}

void put16(std::vector<std::uint8_t>& out, unsigned v) {
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
}

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    put16(out, v >> 16);
    put16(out, v & 0xFFFF);
}

void put_ip(std::vector<std::uint8_t>& out, const std::string& text) {
    in_addr address{};
    REQUIRE(inet_pton(AF_INET, text.c_str(), &address) == 1);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&address);
    out.insert(out.end(), bytes, bytes + 4);
}

std::vector<std::uint8_t> ethernet_frame(const Json& packet) {
    std::vector<std::uint8_t> payload;
    const auto hex = packet.at("payload").get<std::string>();
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        payload.push_back(static_cast<std::uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    std::vector<std::uint8_t> tcp;
    put16(tcp, packet.at("sport").get<unsigned>());
    put16(tcp, packet.at("dport").get<unsigned>());
    put32(tcp, packet.at("seq").get<std::uint32_t>());
    put32(tcp, packet.at("ack").get<std::uint32_t>());
    tcp.push_back(0x50);
    tcp.push_back(packet.at("flags").get<std::uint8_t>());
    put16(tcp, 65535);
    put16(tcp, 0);
    put16(tcp, 0);
    tcp.insert(tcp.end(), payload.begin(), payload.end());
    std::vector<std::uint8_t> out(12, 0xAA);
    put16(out, 0x0800);
    out.push_back(0x45);
    out.push_back(0);
    put16(out, static_cast<unsigned>(20 + tcp.size()));
    put16(out, 1);
    put16(out, 0);
    out.push_back(64);
    out.push_back(6);
    put16(out, 0);
    put_ip(out, packet.at("src").get<std::string>());
    put_ip(out, packet.at("dst").get<std::string>());
    out.insert(out.end(), tcp.begin(), tcp.end());
    out.resize(std::max<std::size_t>(out.size(), 60), 0);
    return out;
}

// tests/data/packet/capture.pcapng 는 인터페이스마다 링크 형식이 달라 libpcap 이 열지 못한다(tshark 는 연다).
// 같은 캡처를 Python 이 풀어 둔 세그먼트 목록(pcapng_packets.jsonl)으로 이더넷 pcap 을 다시 만든다.
fs::path golden_capture_pcap(const fs::path& directory, double time_offset = 0) {
    const fs::path path = directory / "capture.pcap";
    pcap_t* dead = pcap_open_dead(DLT_EN10MB, 262144);
    pcap_dumper_t* dumper = pcap_dump_open(dead, path.c_str());
    REQUIRE(dumper);
    std::ifstream in(std::string(PI_TEST_DATA) + "/packet/pcapng_packets.jsonl");
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const Json packet = Json::parse(line);
        const auto frame = ethernet_frame(packet);
        const double time = packet.at("time_s").get<double>() + time_offset;
        pcap_pkthdr header{};
        header.ts.tv_sec = static_cast<time_t>(time);
        header.ts.tv_usec = static_cast<suseconds_t>(std::llround((time - static_cast<double>(header.ts.tv_sec)) * 1e6));
        header.caplen = header.len = static_cast<bpf_u_int32>(frame.size());
        pcap_dump(reinterpret_cast<u_char*>(dumper), &header, frame.data());
    }
    pcap_dump_close(dumper);
    pcap_close(dead);
    return path;
}

double wall_now() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct LiveCapture {
    fs::path fifo;
    int fd = -1;
    explicit LiveCapture(const fs::path& directory) : fifo(directory / "live.fifo") {
        REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    }
    ~LiveCapture() { close(); }
    void feed(const fs::path& pcap) {
        fd = ::open(fifo.c_str(), O_WRONLY);
        REQUIRE(fd >= 0);
        std::ifstream in(pcap, std::ios::binary);
        const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(::write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size()));
    }
    void close() {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
};

struct Harness {
    TempDir dir;
    bus::Bus bus;
    Probe<msg::CommandReply> replies{bus};
    Probe<msg::ConfigLoaded> configs{bus};
    Probe<msg::HidStatus> hid{bus};
    Probe<msg::CaptureEnded> capture_ended{bus};
    Probe<msg::StateChanged> states{bus};
    Probe<msg::SubmitSequence> submits{bus};
    Probe<msg::CancelSequence> cancels{bus};
    Probe<msg::SequenceFinished> finished{bus};
    Probe<msg::FeedStatus> feed{bus};
    Probe<msg::FrameReading> readings{bus};
    Probe<msg::UiView> views{bus};
    Probe<msg::LogLine> logs{bus};
    Probe<msg::Tick> ticks{bus};
    Probe<msg::FramePolicy> policies{bus};
    Probe<msg::RequestReasonFrame> reason_requests{bus};
    std::unique_ptr<app::App> app;
    std::uint64_t request = 0;

    explicit Harness(bool calibrated = true) {
        auto options = app::options_for_root(PI_SOURCE_DIR);
        options.storage.config_dir = (dir.path / "config").string();
        options.storage.log_dir = (dir.path / "logs").string();
        options.storage.reason_command = {"/bin/true"};
        options.capture.snapshot_dir = (dir.path / "logs" / "packet_snapshots").string();
        options.screen = adapters::ScreenOptions{"127.0.0.1", 0};
        options.hid.simulate = true;
        if (calibrated) {
            fs::create_directories(options.storage.config_dir);
            std::ofstream(fs::path(options.storage.config_dir) / "mapping.json") << ready_mapping().dump(2);
        }
        app = std::make_unique<app::App>(bus, options);
        app->start();
    }
    ~Harness() {
        if (app) app->stop();
    }

    template <class M>
    std::uint64_t send(M message) {
        message.request_id = ++request;
        bus.publish(message);
        return message.request_id;
    }

    msg::CommandReply reply(std::uint64_t id) {
        auto found = replies.wait([id](const msg::CommandReply& r) { return r.request_id == id; });
        REQUIRE(found);
        return *found;
    }

    void start_hid() {
        bus.publish(msg::HidControl{msg::HidControl::Action::Start});
        REQUIRE(hid.wait([](const msg::HidStatus& s) { return s.running && s.keyboard && s.absolute_mouse; }));
        // 판단 계층이 HidStatus 를 반영했는지는 다음 화면 모델(UiView)로 확인한다.
        REQUIRE(views.wait([](const msg::UiView& v) { return v.ble_running && v.ble_mouse; }));
    }

    bool logged(const std::string& part, std::chrono::milliseconds timeout = 5s) {
        return logs.wait([&](const msg::LogLine& l) { return l.text.find(part) != std::string::npos; }, timeout)
            .has_value();
    }
};

}  // namespace

TEST_CASE("the engine thread publishes ticks and storage delivers the saved settings at start") {
    Harness h;
    auto first = h.ticks.wait_any();
    REQUIRE(first);
    REQUIRE(h.ticks.wait([](const msg::Tick& t) { return t.sequence >= 5; }));
    const auto all = h.ticks.all();
    CHECK(all.front().sequence == 1);
    CHECK(all.back().now_mono > all.front().now_mono);
    auto mapping = h.configs.wait([](const msg::ConfigLoaded& c) { return c.name == msg::ConfigName::Mapping; });
    REQUIRE(mapping);
    CHECK(mapping->exists);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return v.mapping_ready; }));
    CHECK(h.logged("앱 로그 저장 위치 · "));
}

TEST_CASE("a live capture flows through interpretation, state and decision into a HID sequence and back") {
    Harness h;
    h.start_hid();
    // 녹화 캡처를 지금 시각으로 옮겨 FIFO 로 흘려 넣고 쓰는 쪽을 열어 두어, 캡처가 끝나지 않은 실시간 캡처처럼 둔다.
    // 녹화의 31번 프레임은 전투 거절 14 라 모든 입력이 멈춘다. 자동 우클릭을 켜면(사용자 확인) 풀리는 것도 함께 지난다.
    const fs::path pcap = golden_capture_pcap(h.dir.path, wall_now() - 1764000500.5 - 5);
    LiveCapture live(h.dir.path);
    REQUIRE(h.reply(h.send(msg::StartCapture{0, "file:" + live.fifo.string(), ""})).ok);
    live.feed(pcap);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return v.rejection_paused; }, 10s));
    // 마지막 패킷(43번, decode_error)까지 상태에 반영될 때까지 기다린다.
    REQUIRE(h.states.wait([](const msg::StateChanged& c) { return c.snapshot->cause.kind == "decode_error"; }, 10s));
    REQUIRE(h.reply(h.send(msg::StartHunting{0, 0})).ok);
    REQUIRE(h.reply(h.send(msg::StopInputs{})).ok);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return !v.rejection_paused && !v.hunting && !v.input_running; }));

    std::shared_ptr<const msg::StateSnapshot> snapshot;
    for (const auto& changed : h.states.all()) snapshot = changed.snapshot;
    REQUIRE(snapshot);
    REQUIRE(snapshot->capturing);
    const auto* own = snapshot->own();
    REQUIRE(own);
    REQUIRE(own->x);
    REQUIRE(own->y);
    // 화면 안으로 투영되는 엔티티만 미리보기 대상이 된다(밖이면 판단 계층이 거부한다).
    const auto mapping = decide::ScreenMapping::from_json(ready_mapping());
    std::optional<msg::EntitySnapshot> target;
    std::optional<msg::PointI> expected;
    for (const auto& entity : snapshot->entities) {
        if (entity.id == own->id || !entity.x || !entity.y) continue;
        try {
            expected = mapping.project(*own->x, *own->y, *entity.x, *entity.y);
            target = entity;
            break;
        } catch (const std::exception&) {
        }
    }
    REQUIRE(target);
    // 자동 우클릭을 켰다 끈 사이 Hunter 가 낸 입력이 있으면 그 결과까지 끝난 뒤에 수동 입력을 낸다.
    const auto before = h.submits.all().size();
    const auto preview = h.reply(h.send(msg::PreviewTarget{0, target->id}));
    REQUIRE(preview.ok);
    auto submit = h.submits.wait([](const msg::SubmitSequence& m) { return m.owner == msg::InputOwner::Manual; });
    REQUIRE(submit);
    CHECK(h.submits.all().size() == before + 1);
    CHECK(submit->steps == Json::array({Json{{"goto", {{"x", expected->x}, {"y", expected->y}}}}}));

    const auto id = submit->id;
    auto done = h.finished.wait([id](const msg::SequenceFinished& f) { return f.id == id; });
    REQUIRE(done);
    CHECK(done->result.status == msg::SequenceStatus::Completed);
    REQUIRE_FALSE(done->result.reports.empty());
    for (const auto& report : done->result.reports) {
        CHECK(report.accepted);
        CHECK(report.channel == "absolute mouse");
    }
    // 판단 계층이 결과를 거둬 Python 과 같은 결과 사전을 로그로 남긴다.
    CHECK(h.logged("\"status\": \"completed\""));
}

TEST_CASE("a battle rejection 14 in the capture pauses inputs and asks the laptop for the reason picture") {
    Harness h;
    h.start_hid();
    REQUIRE(h.reply(h.send(msg::StartCapture{0, "file:" + golden_capture_pcap(h.dir.path).string(), ""})).ok);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return v.rejection_paused; }, 10s));
    CHECK(h.reason_requests.wait_any());
    const auto refused = h.reply(h.send(msg::RunSequence{0, Json::array({Json{{"wait", 10}}})}));
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.");
}

TEST_CASE("the stop inputs command cancels a running manual sequence through the HID adapter") {
    Harness h;
    h.start_hid();
    REQUIRE(h.reply(h.send(msg::RunSequence{0, Json::array({Json{{"wait", 3000}}})})).ok);
    auto submit = h.submits.wait_any();
    REQUIRE(submit);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return v.input_running; }));

    const auto started = std::chrono::steady_clock::now();
    REQUIRE(h.reply(h.send(msg::StopInputs{})).ok);
    CHECK(h.cancels.wait_any());
    const auto id = submit->id;
    auto done = h.finished.wait([id](const msg::SequenceFinished& f) { return f.id == id; });
    REQUIRE(done);
    CHECK(done->result.status == msg::SequenceStatus::Cancelled);
    CHECK(std::chrono::steady_clock::now() - started < 2s);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return !v.input_running && !v.hunting; }));
}

TEST_CASE("a frame from the laptop sender reaches the decision layer as a reading") {
    Harness h;
    REQUIRE(h.app->screen_port() != 0);
    // 판단 계층이 첫 요청 조건을 낸 뒤에 접속한다. 그 전에 요청한 프레임은 조건(policy_id)이 달라 해석 계층이 버린다.
    REQUIRE(h.policies.wait_any());
    Sender sender(h.app->screen_port());
    REQUIRE(sender.command() == 'P');
    auto connected = h.feed.wait([](const msg::FeedStatus& s) { return s.connected; });
    REQUIRE(connected);
    // 첫 요청은 rate 0 이어도 한 장이다(협상). 본문 없는 NONE 응답은 '창 없음' 상태로 판독 없이 판단까지 간다.
    REQUIRE(sender.command() == 'F');
    sender.frame("NONE", 1, 10, {});
    auto reading = h.readings.wait([&](const msg::FrameReading& r) { return r.connection == connected->connection; });
    REQUIRE(reading);
    CHECK_FALSE(reading->jpeg);
    REQUIRE(h.views.wait([](const msg::UiView& v) { return !v.feed_status.empty() && v.feed_status != "노트북 연결 대기"; }));
}

TEST_CASE("shutdown cancels the running input, releases the HID and ends every thread") {
    Harness h;
    h.start_hid();
    REQUIRE(h.reply(h.send(msg::RunSequence{0, Json::array({Json{{"keydown", "shift"}}, Json{{"wait", 5000}}})})).ok);
    auto submit = h.submits.wait_any();
    REQUIRE(submit);
    // keydown 보고서가 실제로 나간 뒤에 끈다. 그 전에 끄면 실행 전 취소라 해제 보고서가 없다(경합).
    REQUIRE(h.hid.wait([](const msg::HidStatus& s) { return s.detail.value("reports_sent", 0) >= 1; }));

    const auto started = std::chrono::steady_clock::now();
    h.bus.publish(msg::Shutdown{});
    REQUIRE(h.app->wait_shutdown(5s));
    CHECK(h.app->shutdown_seen());
    CHECK_FALSE(h.app->engine_running());
    h.app->stop();
    CHECK(std::chrono::steady_clock::now() - started < 5s);

    const auto id = submit->id;
    auto done = h.finished.wait([id](const msg::SequenceFinished& f) { return f.id == id; }, 0ms);
    REQUIRE(done);
    CHECK(done->result.status == msg::SequenceStatus::Cancelled);
    CHECK(done->result.release_errors.empty());
    // 마지막 보고서는 취소된 단계(wait, 1번)에서 보낸 해제(키를 모두 뗀 키보드 보고서)다.
    REQUIRE_FALSE(done->result.reports.empty());
    const auto& release = done->result.reports.back();
    CHECK(release.channel == "keyboard");
    CHECK(release.step == 1);
    CHECK(release.accepted);
    CHECK_FALSE(release.pressed);
    // 저장 adapter 가 마지막으로 멈춰 종료 중 로그까지 application.log 에 남는다.
    std::ifstream log(h.dir.path / "logs" / "application.log");
    const std::string text((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
    CHECK(text.find("앱 로그 저장 위치") != std::string::npos);
}

TEST_CASE("stop without an explicit shutdown still runs the shutdown path") {
    Harness h(false);
    REQUIRE(h.ticks.wait_any());
    h.app->stop();
    CHECK(h.app->shutdown_seen());
    CHECK_FALSE(h.app->engine_running());
}
