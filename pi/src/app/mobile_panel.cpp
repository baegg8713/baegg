#include "app/mobile_panel.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#ifdef PI_MOBILE_HTTP
#include <httplib.h>
#include <curl/curl.h>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <cerrno>
#include <cstdio>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"
#endif

namespace pi::app {
namespace fs = std::filesystem;
#ifdef PI_MOBILE_HTTP
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

class Panel final : public MobilePanel {
public:
    Panel(bus::Bus& bus, const fs::path& root, const fs::path& config_dir, const Json& config)
        : bus_(bus), mobile_dir_(fs::absolute(root / "mobile")), config_dir_(fs::absolute(config_dir)),
          buttons_(config_dir / "sequence_buttons.json"), token_(config.at("token").get<std::string>()),
          webpush_key_(config.value("webpush_key", std::string{})),
          topic_(webpush_key_.empty() ? config.value("ntfy_topic", std::string{}) : "") {
        if (token_.size() < 16) throw std::runtime_error("접속 키는 16자 이상이어야 합니다.");
        if (!topic_.empty() && (topic_.size() < 16 || topic_.size() > 64 ||
            topic_.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos))
            throw std::runtime_error("ntfy 주제 이름을 확인하세요.");
        std::ifstream page(root / "mobile" / "index.html", std::ios::binary);
        if (!page) throw std::runtime_error("mobile/index.html 열기 실패");
        html_.assign(std::istreambuf_iterator<char>(page), {});
        routes();
        const auto host = config.value("bind", std::string("0.0.0.0"));
        const int port = config.value("port", 8088);
        if (port < 1 || port > 65535 || !server_.bind_to_port(host, port))
            throw std::runtime_error("휴대폰 HTTP 포트 바인드 실패");
        server_thread_ = std::thread([this] { server_.listen_after_bind(); });
        if (!topic_.empty() || !webpush_key_.empty()) push_thread_ = std::thread([this] { push_loop(); });
        bus_.subscribe<msg::UiView>([this](const msg::UiView& v) {
            std::lock_guard lock(mutex_);
            state_ = {{"manual", v.mobile_manual}, {"hunting", v.hunting}, {"busy", v.input_running},
                      {"stage", v.stage}, {"feed", v.feed_status}};
        });
        bus_.subscribe<msg::FrameReceived>([this](const msg::FrameReceived& f) {
            std::lock_guard lock(mutex_);
            jpeg_ = f.game_visible ? f.jpeg : nullptr;
            frame_time_ = Clock::now();
            ++frame_;
            wake_.notify_all();
        });
        bus_.subscribe<msg::CommandReply>([this](const msg::CommandReply& reply) {
            std::lock_guard lock(mutex_);
            auto it = replies_.find(reply.request_id);
            if (it != replies_.end()) { it->second = reply; wake_.notify_all(); }
        });
        bus_.subscribe<msg::RejectionAlarm>([this](const msg::RejectionAlarm& alarm) {
            std::lock_guard lock(mutex_);
            last_alert_ = alarm.text;
            if ((!topic_.empty() || !webpush_key_.empty()) && alerts_.size() < 64) alerts_.push_back(alarm.text);
            wake_.notify_all();
        });
        bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { shutdown(); });
        bus_.publish(msg::LogLine{"휴대폰 패널 시작 · " + host + ":" + std::to_string(port), "mobile"});
    }
    ~Panel() override {
        shutdown();
        if (server_thread_.joinable()) server_thread_.join();
        if (push_thread_.joinable()) push_thread_.join();
    }
private:
    void shutdown() {
        { std::lock_guard lock(mutex_); closing_ = true; }
        wake_.notify_all();
        server_.stop();
    }
    Json buttons() const {
        std::ifstream file(buttons_);
        if (!file) return Json::array();
        auto list = Json::parse(file);
        if (!list.is_array()) throw std::runtime_error("시퀀스 버튼 파일 형식 오류");
        return list;
    }
    bool authorized(const httplib::Request& req, httplib::Response& res) const {
        if (req.get_header_value("Authorization") == "Bearer " + token_) return true;
        res.status = 401;
        res.set_content("접속 키를 확인하세요.", "text/plain; charset=utf-8");
        return false;
    }
    void routes() {
        server_.set_payload_max_length(4096);
        server_.set_write_timeout(3, 0);
        server_.set_default_headers({{"Cache-Control","no-store"}, {"Referrer-Policy","no-referrer"},
                                     {"X-Frame-Options","DENY"}, {"X-Content-Type-Options","nosniff"}});
        server_.Get("/", [this](const auto&, auto& res) { res.set_content(html_, "text/html; charset=utf-8"); });
        for (const auto& [name, mime] : std::map<std::string, std::string>{
                {"sw.js", "application/javascript"}, {"panel.webmanifest", "application/manifest+json"},
                {"icon-192.png", "image/png"}, {"icon-512.png", "image/png"}}) {
            server_.Get("/" + name, [this, name, mime](const auto&, auto& res) {
                std::ifstream in(mobile_dir_ / name, std::ios::binary);
                if (!in) { res.status = 404; return; }
                res.set_content(std::string(std::istreambuf_iterator<char>(in), {}), mime);
            });
        }
        server_.Post(R"(/push/(subscribe|unsubscribe|test))", [this](const auto& req, auto& res) {
            if (!authorized(req, res)) return;
            if (webpush_key_.empty()) { res.status = 503; res.set_content("Pi에서 외부 접속 설정을 먼저 실행하세요.", "text/plain; charset=utf-8"); return; }
            const int code = web_push(req.matches[1].str(), req.body);
            if (code) {
                res.status = code == 2 ? 400 : code == 3 ? 410 : 503;
                res.set_content(code == 2 ? "구독 정보 오류 · Android Chrome에서 다시 시도하세요." :
                                code == 3 ? "구독 만료 · 이 기기의 푸시를 다시 켜세요." :
                                "푸시 전송 실패 · Pi 인터넷과 푸시 설정을 확인하세요.", "text/plain; charset=utf-8");
            } else res.status = 204;
        });
        server_.Get("/state", [this](const auto& req, auto& res) {
            if (!authorized(req, res)) return;
            Json state;
            { std::lock_guard lock(mutex_); state = state_; state["alert"] = last_alert_; }
            Json names = Json::array();
            for (const auto& item : buttons()) {
                if (names.size() == 5) break;
                names.push_back(item.at("name").get<std::string>());
            }
            state["slots"] = std::move(names);
            state["pushKey"] = webpush_key_;
            res.set_content(state.dump(), "application/json");
        });
        server_.Get("/frame", [this](const auto& req, auto& res) {
            if (!authorized(req, res)) return;
            std::unique_lock lock(mutex_);
            if (Clock::now() >= next_lease_) {
                next_lease_ = Clock::now() + 1s;
                bus_.publish(msg::MobileViewing{});
            }
            auto after = req.get_header_value("If-None-Match");
            wake_.wait_for(lock, 900ms, [&] {
                return closing_ || (jpeg_ && Clock::now() - frame_time_ < 2s && after != std::to_string(frame_));
            });
            if (closing_ || !jpeg_ || Clock::now() - frame_time_ >= 2s || after == std::to_string(frame_)) {
                res.status = 204; return;
            }
            auto image = jpeg_;
            auto version = std::to_string(frame_);
            lock.unlock();
            res.set_header("ETag", version);
            res.set_content(reinterpret_cast<const char*>(image->data()), image->size(), "image/jpeg");
        });
        server_.Post(R"(/control/(begin|end|[1-5]))", [this](const auto& req, auto& res) {
            if (!authorized(req, res)) return;
            using Action = msg::MobileCommand::Action;
            const std::string button = req.matches[1].str();
            auto action = Action::Sequence;
            Json steps;
            if (button == "begin") action = Action::Begin;
            else if (button == "end") action = Action::End;
            else {
                auto list = buttons();
                const auto index = static_cast<std::size_t>(button[0] - '1');
                if (index >= list.size()) { res.status = 409; res.set_content("Pi에서 시퀀스를 등록하세요.", "text/plain; charset=utf-8"); return; }
                steps = list.at(index).at("steps");
            }
            std::unique_lock lock(mutex_);
            if (closing_) { res.status = 503; return; }
            const auto id = ++request_id_;
            auto it = replies_.try_emplace(id).first;
            bus_.publish(msg::MobileCommand{id, action, std::move(steps)});
            wake_.wait_for(lock, 2s, [&] { return closing_ || it->second.has_value(); });
            auto reply = std::move(it->second);
            replies_.erase(it);
            res.status = !reply ? 503 : reply->ok ? 200 : 409;
            res.set_content(!reply ? "응답 시간 초과 · 현재 상태를 확인하세요." : reply->error, "text/plain; charset=utf-8");
        });
    }
    static size_t discard(char*, size_t size, size_t count, void*) { return size * count; }
    int web_push(const std::string& action, const std::string& body) {
        // A private anonymous file keeps the subscription URL and keys out of the process list.
        auto close_file = [](FILE* file) noexcept { std::fclose(file); };
        std::unique_ptr<FILE, decltype(close_file)> input(std::tmpfile(), close_file);
        if (!input || std::fwrite(body.data(), 1, body.size(), input.get()) != body.size() ||
            std::fseek(input.get(), 0, SEEK_SET) != 0) return 1;
        auto python = (config_dir_ / "webpush-env/bin/python").string();
        auto helper = (mobile_dir_ / "web_push.py").string();
        auto dir = config_dir_.string();
        std::string operation = action;
        char* args[] = {python.data(), helper.data(), dir.data(), operation.data(), nullptr};
        posix_spawn_file_actions_t files;
        if (posix_spawn_file_actions_init(&files)) return 1;
        pid_t child{};
        int error = posix_spawn_file_actions_adddup2(&files, fileno(input.get()), STDIN_FILENO);
        if (!error) error = posix_spawn(&child, python.c_str(), &files, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&files);
        if (error) return 1;
        int status;
        while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return 1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
    void push_loop() {
        const std::string url = "https://ntfy.sh/" + topic_;
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(webpush_key_.empty() ? curl_easy_init() : nullptr, curl_easy_cleanup);
        if (!curl && webpush_key_.empty()) { bus_.publish(msg::LogLine{"휴대폰 알림 초기화 실패", "mobile"}); return; }
        if (curl) {
            curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 5L);
            curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
            curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, &Panel::discard);
        }
        for (;;) {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closing_ || !alerts_.empty(); });
            if (closing_) return;
            auto text = std::move(alerts_.front());
            alerts_.pop_front();
            lock.unlock();
            if (!webpush_key_.empty()) {
                if (web_push("send", text) != 0) bus_.publish(msg::LogLine{"원격 패널 앱 푸시 전송 실패", "mobile"});
                continue;
            }
            curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, text.c_str());
            if (curl_easy_perform(curl.get()) != CURLE_OK)
                bus_.publish(msg::LogLine{"휴대폰 알림 전송 실패 · 인터넷 연결과 ntfy 설정을 확인하세요.", "mobile"});
        }
    }
    bus::Bus& bus_;
    fs::path mobile_dir_, config_dir_, buttons_;
    std::string token_, webpush_key_, topic_, html_, last_alert_;
    httplib::Server server_;
    std::thread server_thread_, push_thread_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool closing_ = false;
    Json state_ = Json::object();
    msg::Bytes jpeg_;
    Clock::time_point frame_time_{}, next_lease_{};
    std::uint64_t frame_ = 0, request_id_ = (1ULL << 62);
    std::map<std::uint64_t, std::optional<msg::CommandReply>> replies_;
    std::deque<std::string> alerts_;
};
}
#endif
std::unique_ptr<MobilePanel> MobilePanel::open(bus::Bus& bus, const std::string& root, const std::string& config_dir) {
    std::ifstream config(fs::path(config_dir) / "mobile.json");
    if (!config) return {};
#ifdef PI_MOBILE_HTTP
    return std::make_unique<Panel>(bus, root, config_dir, nlohmann::json::parse(config));
#else
    throw std::runtime_error("libcpp-httplib-dev와 libcurl 개발 패키지를 설치하고 CMake를 다시 구성하세요.");
#endif
}
}
