// 휴대폰 원격 패널 구현입니다(mobile_panel.hpp 설명 참고).
/*
 * (앱으로서 설명) 요청 흐름:
 *   휴대폰 → HTTP 스레드(cpp-httplib 의 작업 스레드) → 버스 publish(MobileCommand·SaveConfig) → 엔진 스레드가 처리
 *   → 답(CommandReply·ConfigSaved)이 같은 request_id 로 돌아오면 기다리던 HTTP 스레드를 깨워 응답한다.
 *   화면·상태·버튼 목록은 버스 메시지(UiView·FrameReceived·ConfigLoaded)를 받아 이 객체가 들고 있다가 그대로 돌려준다.
 * (개발지식을 위한 설명) 버스 handler 는 엔진 스레드에서, HTTP handler 는 httplib 스레드에서 돈다.
 *   두 쪽이 함께 쓰는 값은 모두 mutex_ 로 보호한다. 엔진 스레드가 오래 막히지 않게 handler 는 값만 바꾸고 바로 끝낸다.
 */
#include "app/mobile_panel.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "app/mobile_config.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

#ifdef PI_MOBILE_HTTP
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <httplib.h>
#include <unistd.h>

#include "app/mobile_notifier.hpp"
#include "common/sequence_buttons.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#endif

namespace pi::app {

namespace fs = std::filesystem;

namespace {

// publish_off 는 패널이 꺼져 있다는 상태와 그 이유를 Pi 화면 휴대폰 탭에 알립니다.
// 휴대폰에서 접속이 안 될 때 Pi 화면만 보고 원인(설정 없음·라이브러리 없음·포트 충돌)을 알게 한다.
void publish_off(bus::Bus& bus, const std::string& problem) {
    msg::MobilePanelStatus status;
    status.problem = problem;
    bus.publish(std::move(status));
}

}  // namespace

#ifdef PI_MOBILE_HTTP
namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// kReplyTimeout 은 휴대폰 명령(MobileCommand·SaveConfig)의 답을 기다리는 최대 시간입니다.
// 엔진은 보통 수 ms 안에 답한다. 넘으면 503 으로 끝내 휴대폰 버튼이 계속 '처리 중' 으로 남지 않게 한다.
constexpr auto kReplyTimeout = 2s;
// kFrameWait 는 /frame 이 새 화면을 기다리는 최대 시간(롱 폴링)이고, kFrameMaxAge 는 보여 줄 화면의 최대 나이입니다.
// 휴대폰이 빈 응답을 반복해 받지 않게 잠시 기다리되, 노트북 송신이 멈춘 옛 화면을 지금 화면처럼 보이지 않게 한다.
constexpr auto kFrameWait = 900ms;
constexpr auto kFrameMaxAge = 2s;
// kViewingLease 는 휴대폰이 화면을 보고 있다고 엔진에 알리는 간격입니다(MobileViewing).
// 엔진은 3초 동안 화면 요청 속도를 올린다. 매 요청마다 보내면 버스만 바빠진다.
constexpr auto kViewingLease = 1s;
// kStatusInterval 은 '최근 휴대폰 접속' 을 Pi 화면에 다시 알리는 최소 간격입니다.
// 휴대폰은 초당 여러 번 요청하므로 요청마다 보내지 않는다.
constexpr auto kStatusInterval = 5s;
// kPayloadLimit 은 휴대폰이 보내는 요청 본문의 최대 크기(바이트)입니다.
// 가장 큰 본문인 푸시 구독·배정 저장도 1KB 안팎이다. 큰 본문으로 메모리를 쓰게 하는 요청을 막는다.
constexpr std::size_t kPayloadLimit = 4096;
// kRequestIdBase 는 패널이 붙이는 request_id 의 시작 값입니다.
// UI(0x5549…)와 다른 범위에서 시작해, 같은 CommandReply·ConfigSaved 를 받는 UI 와 번호가 겹치지 않게 한다.
constexpr std::uint64_t kRequestIdBase = 1ULL << 62;
constexpr const char* kText = "text/plain; charset=utf-8";

// kStaticFiles 는 접속 키 없이 내려주는 mobile/ 폴더의 파일과 MIME 형식입니다.
// 홈 화면 설치(PWA)와 알림(서비스 워커)은 Chrome 이 키 없이 가져가므로 이 목록만 열어 둔다.
const std::map<std::string, std::string> kStaticFiles = {
    {"index.html", "text/html; charset=utf-8"},
    {"sw.js", "application/javascript"},
    {"panel.webmanifest", "application/manifest+json"},
    {"icon-192.png", "image/png"},
    {"icon-512.png", "image/png"},
};

// host_name 은 Pi 의 호스트 이름입니다(같은 LAN 주소 http://<이름>.local:포트/ 에 쓴다).
std::string host_name() {
    char name[256] = {};
    if (::gethostname(name, sizeof(name) - 1) != 0 || name[0] == '\0') return "raspberrypi";
    return name;
}

// clock_text 는 지금 시각을 HH:MM:SS(Pi 시간대)로 만듭니다(최근 접속·최근 알림 표시).
std::string clock_text() {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char out[16];
    std::strftime(out, sizeof(out), "%H:%M:%S", &local);
    return out;
}

// The panel owns the rolling history even while no phone is connected.
struct PanelHistory {
    struct Hour {
        int normal = 0;
        int abnormal = 0;
        double active = 0;
    };
    std::map<std::time_t, Hour> hours;
    std::deque<Json> alerts;
    double last_update = 0;
    bool running = false;

    static std::time_t hour_start(std::time_t stamp) {
        std::tm local{};
        localtime_r(&stamp, &local);
        return stamp - local.tm_min * 60 - local.tm_sec;
    }

    void update(double now, bool enabled) {
        const auto hour = hour_start(static_cast<std::time_t>(now));
        const auto oldest = hour - 11 * 3600;
        if (running && now > last_update) {
            double start = std::max(last_update, static_cast<double>(oldest));
            while (start < now) {
                const auto bucket = hour_start(static_cast<std::time_t>(start));
                const double end = std::min(now, static_cast<double>(bucket + 3600));
                hours[bucket].active += end - start;
                start = end;
            }
        }
        hours.erase(hours.begin(), hours.lower_bound(oldest));
        last_update = now;
        running = enabled;
    }

    void record(const msg::BattleCounted& battle) {
        auto& entry = hours[hour_start(static_cast<std::time_t>(battle.ended_at))];
        if (battle.normal) ++entry.normal;
        else ++entry.abnormal;
    }

    void add_alert(const std::string& text) {
        alerts.push_front(Json{{"time", clock_text()}, {"text", text}});
        if (alerts.size() > 100) alerts.pop_back();
    }

    Json recent_hours(std::time_t now) const {
        Json rows = Json::array();
        const auto current = hour_start(now);
        for (int i = 0; i < 12; ++i) {
            const auto stamp = current - 3600 * i;
            std::tm local{};
            localtime_r(&stamp, &local);
            const auto found = hours.find(stamp);
            const Hour entry = found == hours.end() ? Hour{} : found->second;
            rows.push_back({{"hour", local.tm_hour}, {"normal", entry.normal}, {"abnormal", entry.abnormal},
                            {"seconds", std::min(3600, static_cast<int>(entry.active))}});
        }
        return rows;
    }
};

// same_secret 은 두 문자열을 길이가 같으면 끝까지 비교합니다(첫 다른 글자에서 멈추지 않는다).
// 응답 시간 차이로 접속 키를 한 글자씩 맞혀 가는 공격을 막는다.
bool same_secret(const std::string& given, const std::string& expected) {
    if (given.size() != expected.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < given.size(); i++)
        diff |= static_cast<unsigned char>(given[i] ^ expected[i]);
    return diff == 0;
}

// fail 은 사람이 읽는 오류 문구로 응답합니다. 휴대폰 화면은 이 문구를 그대로 보인다.
void fail(httplib::Response& res, int status, const std::string& message) {
    res.status = status;
    res.set_content(message, kText);
}

// Reply 는 휴대폰 요청 하나에 대한 엔진·저장 adapter 의 답입니다(CommandReply·ConfigSaved 공통).
struct Reply {
    bool ok = false;
    std::string error;
};

class Panel final : public MobilePanel {
public:
    Panel(bus::Bus& bus, const fs::path& root, const fs::path& config_dir, MobileConfig config)
        : bus_(bus),
          config_(std::move(config)),
          mobile_dir_(fs::absolute(root / "mobile")),
          notifier_(bus, config_, mobile_dir_, fs::absolute(config_dir)) {
        if (!fs::exists(mobile_dir_ / "index.html"))
            throw std::runtime_error((mobile_dir_ / "index.html").string() + " 이 없습니다.");
        routes();
        if (!server_.bind_to_port(config_.bind, config_.port))
            throw std::runtime_error(config_.bind + ":" + std::to_string(config_.port) +
                                     " 포트를 열지 못했습니다. 이미 실행 중인 Pi 앱이 있는지 확인하세요.");
        // 여기부터는 실패하지 않는다. 버스 handler 는 이 객체를 가리키므로, 생성이 실패할 수 있는 단계보다 뒤에서 등록한다.
        subscribe();
        server_thread_ = std::thread([this] { server_.listen_after_bind(); });
        bus_.publish(msg::LogLine{"휴대폰 패널 시작 · " + config_.address(host_name()), "mobile"});
        publish_status("");
    }

    ~Panel() override {
        shutdown();
        if (server_thread_.joinable()) server_thread_.join();
    }

private:
    // ---------------------------------------------------------------- 버스(엔진 스레드)

    // subscribe 는 패널이 들고 있을 값(화면·상태·버튼 목록·배정)과 요청의 답을 버스에서 받습니다.
    void subscribe() {
        bus_.subscribe<msg::UiView>([this](const msg::UiView& v) {
            std::lock_guard lock(mutex_);
            has_view_ = true;
            manual_ = v.mobile_manual;
            hunting_ = v.hunting;
            hunting_paused_ = v.hunting_paused;
            const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
            history_.update(now, v.hunting && !v.hunting_paused);
            busy_ = v.input_running;
            stage_ = v.stage;
            feed_ = v.feed_status;
        });
        bus_.subscribe<msg::FrameReceived>([this](const msg::FrameReceived& f) {
            std::lock_guard lock(mutex_);
            jpeg_ = f.jpeg;  // 바탕화면(DNON)도 휴대폰에서 볼 수 있다.
            frame_time_ = Clock::now();
            ++frame_;
            wake_.notify_all();
        });
        bus_.subscribe<msg::ConfigLoaded>([this](const msg::ConfigLoaded& loaded) { apply_config(loaded); });
        bus_.subscribe<msg::CommandReply>([this](const msg::CommandReply& reply) {
            answer(reply.request_id, Reply{reply.ok, reply.error});
        });
        bus_.subscribe<msg::ConfigSaved>([this](const msg::ConfigSaved& saved) {
            if (saved.name == msg::ConfigName::MobileSlots) answer(saved.request_id, Reply{saved.ok, saved.error});
        });
        bus_.subscribe<msg::PanelLog>([this](const msg::PanelLog& event) {
            std::lock_guard lock(mutex_);
            history_.add_alert(event.text);
        });
        bus_.subscribe<msg::NoticeClassified>([this](const msg::NoticeClassified& event) {
            std::lock_guard lock(mutex_);
            for (auto& alert : history_.alerts) {
                if (alert["text"] == "14번 공지 수신") {
                    alert["text"] = event.shuffle ? "14번 파티 공지 · 셔플" : "14번 길드 공지";
                    break;
                }
            }
        });
        bus_.subscribe<msg::BattleCounted>([this](const msg::BattleCounted& event) {
            std::lock_guard lock(mutex_);
            history_.record(event);
        });
        bus_.subscribe<msg::RejectionAlarm>([this](const msg::RejectionAlarm& alarm) {
            {
                std::lock_guard lock(mutex_);
                last_alert_ = alarm.text;
                last_alert_time_ = clock_text();
            }
            notifier_.enqueue(alarm.text);
        });
        bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { shutdown(); });
    }

    // apply_config 는 시퀀스 버튼 목록과 휴대폰 배정을 받아 둡니다(시작 때, 그리고 Pi·휴대폰이 저장할 때마다).
    // 파일이 틀리면 버튼을 비우고 이유를 기억해, 휴대폰 화면이 '왜 비었는지' 를 보이게 한다.
    void apply_config(const msg::ConfigLoaded& loaded) {
        std::lock_guard lock(mutex_);
        if (loaded.name == msg::ConfigName::SequenceButtons) {
            buttons_.clear();
            buttons_error_ = loaded.error;
            if (!loaded.error.empty() || !loaded.exists) return;
            try {
                buttons_ = common::parse_sequence_buttons(loaded.data);
            } catch (const std::exception& error) {
                buttons_error_ = error.what();
            }
        } else if (loaded.name == msg::ConfigName::MobileSlots) {
            slots_.reset();
            if (!loaded.error.empty() || !loaded.exists) return;
            try {
                slots_ = common::MobileSlots::from_json(loaded.data);
            } catch (const std::exception&) {
                // 틀린 배정 파일은 없는 것처럼(앞 5개) 보인다. 이유는 Pi 휴대폰 탭이 보이고, 다시 저장하면 고쳐진다.
            }
        }
    }

    // answer 는 기다리는 요청이 있으면 답을 넣고 깨웁니다(다른 출처의 답은 무시한다).
    void answer(std::uint64_t id, Reply reply) {
        std::lock_guard lock(mutex_);
        auto it = replies_.find(id);
        if (it == replies_.end()) return;
        it->second = std::move(reply);
        wake_.notify_all();
    }

    // shutdown 은 기다리는 요청을 깨우고 HTTP 서버와 알림을 멈춥니다(여러 번 불러도 된다).
    void shutdown() {
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
        }
        wake_.notify_all();
        server_.stop();
        notifier_.stop();
    }

    // publish_status 는 Pi 화면 휴대폰 탭의 연결 정보를 보냅니다.
    void publish_status(const std::string& last_access) {
        msg::MobilePanelStatus status;
        status.running = true;
        status.address = config_.address(host_name());
        status.access_key = config_.token;
        status.notify = config_.notify_text();
        status.last_access = last_access;
        bus_.publish(std::move(status));
    }

    // ---------------------------------------------------------------- HTTP(httplib 스레드)

    // authorized 는 접속 키를 확인하고, 맞으면 '최근 휴대폰 접속' 을 갱신합니다. 틀리면 401 로 응답한다.
    bool authorized(const httplib::Request& req, httplib::Response& res) {
        if (!same_secret(req.get_header_value("Authorization"), "Bearer " + config_.token)) {
            fail(res, 401, "접속 키가 맞지 않습니다. Pi 앱 '휴대폰' 탭에서 키를 확인하세요.");
            return false;
        }
        bool announce = false;
        {
            std::lock_guard lock(mutex_);
            if (Clock::now() >= next_status_) {
                next_status_ = Clock::now() + kStatusInterval;
                announce = true;
            }
        }
        if (announce) publish_status(clock_text());
        return true;
    }

    // ask 는 request_id 를 붙인 메시지를 보내고 답을 기다립니다(시간 초과나 종료면 nullopt).
    // send 는 받은 id 로 메시지를 만들어 publish 한다. 답보다 먼저 자리를 만들어 두어 빠른 답을 놓치지 않는다.
    template <class Send>
    std::optional<Reply> ask(Send send) {
        std::unique_lock lock(mutex_);
        if (closing_) return std::nullopt;
        const auto id = ++request_id_;
        auto it = replies_.try_emplace(id).first;
        send(id);
        wake_.wait_for(lock, kReplyTimeout, [&] { return closing_ || it->second.has_value(); });
        auto reply = std::move(it->second);
        replies_.erase(it);
        return reply;
    }

    // respond 는 ask 의 결과를 HTTP 응답으로 바꿉니다(성공 204, 거절 409, 시간 초과 503).
    static void respond(httplib::Response& res, const std::optional<Reply>& reply) {
        if (!reply) return fail(res, 503, "Pi 응답 시간 초과 · 잠시 뒤 다시 시도하세요.");
        if (!reply->ok) return fail(res, 409, reply->error);
        res.status = 204;
    }

    void routes() {
        server_.set_payload_max_length(kPayloadLimit);
        server_.set_write_timeout(3, 0);
        server_.set_default_headers({{"Cache-Control", "no-store"},
                                     {"Referrer-Policy", "no-referrer"},
                                     {"X-Frame-Options", "DENY"},
                                     {"X-Content-Type-Options", "nosniff"}});
        for (const auto& [name, mime] : kStaticFiles) {
            const std::string path = name == "index.html" ? "/" : "/" + name;
            server_.Get(path, [this, name = name, mime = mime](const httplib::Request&, httplib::Response& res) {
                // 요청마다 읽어, mobile/ 파일을 고친 뒤 앱을 다시 빌드하지 않아도 휴대폰에서 새로 고치면 바로 보이게 한다.
                std::ifstream in(mobile_dir_ / name, std::ios::binary);
                if (!in) return fail(res, 404, name + " 이 없습니다.");
                res.set_content(std::string(std::istreambuf_iterator<char>(in), {}), mime);
            });
        }
        server_.Get("/state", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            res.set_content(state_json().dump(), "application/json");
        });
        server_.Get("/frame", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            serve_frame(req, res);
        });
        server_.Post(R"(/control/(begin|end|hunt-on|hunt-off|reconnect|[1-5]))", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            control(req.matches[1].str(), res);
        });
        server_.Post("/input", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            if (req.body.size() > 16384) return fail(res, 413, "입력이 너무 깁니다.");
            Json steps = Json::array();
            try {
                const auto input = Json::parse(req.body);
                const auto kind = input.at("kind").get<std::string>();
                if (kind == "move" || kind == "left" || kind == "right") {
                    steps.push_back({{"goto", {{"x", input.at("x")}, {"y", input.at("y")}}}});
                    if (kind != "move") {
                        steps.push_back({{"wait", 30}});
                        steps.push_back({{"click", kind == "right" ? 1 : 2}});
                    }
                } else if (kind == "text") {
                    steps.push_back({{"keyboard_string", {{"text", input.at("text")}, {"layout", "ko_2set"}, {"interval_ms", 30}}}});
                } else if (kind == "esc" || kind == "enter" || kind == "tab" || kind == "ctrl" ||
                           kind == "alt" || kind == "space") {
                    steps.push_back({{"keyboard", kind}});
                } else return fail(res, 400, "알 수 없는 입력입니다.");
            } catch (const Json::exception&) {
                return fail(res, 400, "입력 형식이 올바르지 않습니다.");
            }
            respond(res, ask([&](std::uint64_t id) {
                bus_.publish(msg::MobileCommand{id, msg::MobileCommand::Action::Sequence, std::move(steps)});
            }));
        });
        server_.Post("/slots", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            save_slots(req.body, res);
        });
        server_.Post(R"(/push/(subscribe|unsubscribe|test))", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            push(req.matches[1].str(), req.body, res);
        });
    }

    // state_json 은 /state 응답입니다. 휴대폰 화면 전체가 이 값 하나로 그려진다.
    /*
     * (앱으로서 설명) 예:
     *   {"ready": true, "stage": "전투 가능", "manual": true, "hunting": false, "busy": false, "feed": "…",
     *    "alert": "0x30DE 전투 거부", "alertAt": "14:03:22",
     *    "slots": [{"name": "거상 실행", "ready": true}, {"name": "", "ready": false}, …],
     *    "slotsCustom": true, "buttons": ["거상 실행", "포만감"], "buttonsError": "",
     *    "notify": "webpush", "pushKey": "…"}
     *   ready 는 엔진이 첫 UiView 를 보냈는지(시작 직후 false), slots[].ready 는 그 칸을 눌러 실행할 시퀀스가 있는지다.
     */
    Json state_json() {
        std::lock_guard lock(mutex_);
        Json slots = Json::array();
        for (const auto& view : common::resolve_mobile_slots(slots_, buttons_))
            slots.push_back(Json{{"name", view.name}, {"ready", view.index.has_value()}});
        Json names = Json::array();
        for (const auto& button : buttons_) names.push_back(button.name);
        return Json{{"ready", has_view_},
                    {"stage", stage_},
                    {"manual", manual_},
                    {"hunting", hunting_},
                    {"huntingPaused", hunting_paused_},
                    {"busy", busy_},
                    {"feed", feed_},
                    {"alert", last_alert_},
                    {"alertAt", last_alert_time_},
                    {"alerts", history_.alerts},
                    {"hours", history_.recent_hours(std::time(nullptr))},
                    {"slots", std::move(slots)},
                    {"slotsCustom", slots_.has_value()},
                    {"buttons", std::move(names)},
                    {"buttonsError", buttons_error_},
                    {"notify", config_.web_push() ? "webpush" : config_.ntfy() ? "ntfy" : "none"},
                    {"pushKey", config_.webpush_key}};
    }

    // serve_frame 은 휴대폰이 아직 받지 않은 새 화면을 kFrameWait 까지 기다려 JPEG 로 줍니다(없으면 204).
    // ETag(화면 번호)로 이미 받은 화면을 다시 보내지 않는다.
    void serve_frame(const httplib::Request& req, httplib::Response& res) {
        std::unique_lock lock(mutex_);
        if (Clock::now() >= next_lease_) {
            next_lease_ = Clock::now() + kViewingLease;
            bus_.publish(msg::MobileViewing{});
        }
        const auto seen = req.get_header_value("If-None-Match");
        auto fresh = [&] { return jpeg_ && Clock::now() - frame_time_ < kFrameMaxAge && seen != std::to_string(frame_); };
        wake_.wait_for(lock, kFrameWait, [&] { return closing_ || fresh(); });
        if (closing_ || !fresh()) {
            res.status = 204;
            return;
        }
        auto image = jpeg_;
        const auto version = std::to_string(frame_);
        lock.unlock();
        res.set_header("ETag", version);
        res.set_content(reinterpret_cast<const char*>(image->data()), image->size(), "image/jpeg");
    }

    // control 은 버튼 입력 시작·종료와 1~5번 칸 실행입니다. 실행할 시퀀스는 누르는 시점의 배정에서 찾는다.
    // 비었거나 없는 칸은 엔진에 보내기 전에 이유와 할 일을 알려 준다.
    void control(const std::string& button, httplib::Response& res) {
        using Action = msg::MobileCommand::Action;
        auto action = Action::Sequence;
        Json steps;
        if (button == "begin") {
            action = Action::Begin;
        } else if (button == "end") {
            action = Action::End;
        } else if (button == "hunt-on") {
            action = Action::HuntOn;
        } else if (button == "hunt-off") {
            action = Action::HuntOff;
        } else if (button == "reconnect") {
            action = Action::Reconnect;
        } else {
            const auto slot = static_cast<std::size_t>(button[0] - '1');
            std::lock_guard lock(mutex_);
            if (!buttons_error_.empty())
                return fail(res, 409, "Pi 의 시퀀스 버튼 파일을 읽지 못했습니다 · " + buttons_error_);
            const auto view = common::resolve_mobile_slots(slots_, buttons_)[slot];
            if (view.name.empty())
                return fail(res, 409, button + "번 칸이 비어 있습니다. '버튼 설정' 에서 시퀀스를 고르세요.");
            if (!view.index)
                return fail(res, 409, "'" + view.name + "' 시퀀스가 Pi 에 없습니다. '버튼 설정' 에서 다시 고르세요.");
            steps = buttons_[*view.index].steps;
        }
        respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::MobileCommand{id, action, std::move(steps)}); }));
    }

    // save_slots 는 휴대폰 '버튼 설정' 의 저장입니다. Pi 휴대폰 탭과 같은 파일(mobile_slots.json)에 저장 adapter 가 쓴다.
    // 이름이 시퀀스 목록에 있는지 먼저 확인해, 누를 수 없는 칸이 저장되지 않게 한다.
    void save_slots(const std::string& body, httplib::Response& res) {
        common::MobileSlots slots;
        try {
            slots = common::MobileSlots::from_json(Json::parse(body));
            std::lock_guard lock(mutex_);
            if (!buttons_error_.empty())
                return fail(res, 409, "Pi 의 시퀀스 버튼 파일을 읽지 못했습니다 · " + buttons_error_);
            slots.validate(buttons_);
        } catch (const std::exception& error) {
            return fail(res, 400, error.what());
        }
        respond(res, ask([&](std::uint64_t id) {
            bus_.publish(msg::SaveConfig{msg::ConfigName::MobileSlots, slots.to_json(), id});
        }));
    }

    // push 는 이 기기의 Web Push 구독 등록·해지·테스트입니다(web_push.py 가 처리).
    void push(const std::string& action, const std::string& body, httplib::Response& res) {
        if (!config_.web_push())
            return fail(res, 503, "이 Pi 는 같은 Wi-Fi 방식이라 앱 푸시를 쓰지 않습니다. 외부 접속으로 설치하세요(sh mobile/install.sh).");
        switch (notifier_.web_push(action, body)) {
            case PushResult::Ok: res.status = 204; return;
            case PushResult::BadSubscription: return fail(res, 400, "구독 정보 오류 · Android Chrome 에서 다시 시도하세요.");
            case PushResult::Expired: return fail(res, 410, "구독이 만료됐습니다 · 이 기기의 알림을 다시 켜세요.");
            case PushResult::Failed: break;
        }
        fail(res, 503, "푸시 전송 실패 · Pi 의 인터넷 연결과 푸시 설정을 확인하세요.");
    }

    bus::Bus& bus_;
    MobileConfig config_;
    fs::path mobile_dir_;
    MobileNotifier notifier_;
    httplib::Server server_;
    std::thread server_thread_;

    // 아래는 mutex_ 로 보호한다(엔진 스레드와 HTTP 스레드가 함께 쓴다).
    std::mutex mutex_;
    std::condition_variable wake_;
    bool closing_ = false;
    bool has_view_ = false, manual_ = false, hunting_ = false, busy_ = false;
    bool hunting_paused_ = false;
    PanelHistory history_;
    std::string stage_, feed_, last_alert_, last_alert_time_;
    std::vector<common::SequenceButton> buttons_;
    std::string buttons_error_;
    std::optional<common::MobileSlots> slots_;
    msg::Bytes jpeg_;
    Clock::time_point frame_time_{}, next_lease_{}, next_status_{};
    std::uint64_t frame_ = 0, request_id_ = kRequestIdBase;
    std::map<std::uint64_t, std::optional<Reply>> replies_;
};

}  // namespace
#endif

std::unique_ptr<MobilePanel> MobilePanel::open(bus::Bus& bus, const std::string& root, const std::string& config_dir) {
    const fs::path path = fs::path(config_dir) / kMobileConfigFile;
    if (!fs::exists(path)) {
        publish_off(bus, std::string("휴대폰 패널이 꺼져 있습니다. ") + kMobileSetupHint);
        return {};
    }
#ifdef PI_MOBILE_HTTP
    try {
        std::ifstream file(path);
        auto config = MobileConfig::from_json(nlohmann::json::parse(file));
        return std::make_unique<Panel>(bus, root, config_dir, std::move(config));
    } catch (const std::exception& error) {
        bus.publish(msg::LogLine{std::string("휴대폰 패널 시작 실패 · ") + error.what(), "mobile"});
        publish_off(bus, std::string("휴대폰 패널 시작 실패 · ") + error.what());
        return {};
    }
#else
    const std::string problem =
        "mobile.json 은 있지만 휴대폰 패널 라이브러리(cpp-httplib·libcurl) 없이 빌드됐습니다. "
        "sh mobile/install.sh 로 라이브러리를 설치하면 다음 start_pi.sh 가 다시 빌드합니다.";
    bus.publish(msg::LogLine{"휴대폰 패널 시작 실패 · " + problem, "mobile"});
    publish_off(bus, problem);
    return {};
#endif
}

}  // namespace pi::app
