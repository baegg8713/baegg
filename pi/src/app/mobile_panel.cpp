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
#include <cmath>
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
#include "common/battle_color.hpp"
#include "common/input_settings.hpp"
#include "common/sequence.hpp"
#include "common/sequence_buttons.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/state.hpp"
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
// 가장 큰 본문은 문자열 입력(keyboard_string 상한 2000자, 한글 한 글자 3바이트)이다. 큰 본문으로 메모리를 쓰게 하는 요청을 막는다.
constexpr std::size_t kPayloadLimit = 16384;
// kTypingIntervalMs 는 휴대폰 문자열 입력의 글자 사이 간격(ms)입니다.
// 게임 채팅 입력창이 빠른 연속 키를 놓치지 않을 만큼 두되 긴 문장도 몇 초 안에 끝나게 한다.
constexpr int kTypingIntervalMs = 30;
// kKeyGapMs 는 가상 키보드에서 연달아 누른 키 사이 간격(ms)입니다(시퀀스는 동작 사이 wait 가 필요하다).
constexpr int kKeyGapMs = 35;
// kBusyRetry 는 다른 입력이 실행 중이라 거절된 휴대폰 입력을 다시 보내는 최대 시간입니다.
// 가상 키보드 한 번(누름 100ms + 간격)과 커서 이동은 이 안에 끝나므로 연달아 누른 입력이 버려지지 않는다.
constexpr auto kBusyRetry = 3s;
// kRequestIdBase 는 패널이 붙이는 request_id 의 시작 값입니다.
// UI(0x5549…)와 다른 범위에서 시작해, 같은 CommandReply·ConfigSaved 를 받는 UI 와 번호가 겹치지 않게 한다.
constexpr std::uint64_t kRequestIdBase = 1ULL << 62;
constexpr const char* kText = "text/plain; charset=utf-8";
// kBattleNumbers 는 휴대폰 설정에서 고칠 수 있는 전투 입력 설정의 최상위 숫자 키입니다(대상별 값은 targets 로 따로 받는다).
// 시퀀스 같은 다른 키를 휴대폰이 덮어쓰지 못하게 받을 키를 이 목록으로 제한한다.
constexpr const char* kBattleNumbers[] = {"hp_offset_px", "viewport_scale_x", "viewport_scale_y", "view_margin_pct",
                                          "ally_center_px", "retreat_gap_ms"};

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
            click_offset_ = v.click_offset;
            min_satiety_ = v.min_satiety;
            dead_ = v.dead;
            whisper_ = v.checking_whisper;
        });
        // 설정 화면이 지금 값을 보이고, 저장할 때 휴대폰이 보낸 값만 바꿔 넣을 원본으로 쓴다(시퀀스는 휴대폰에서 고치지 않는다).
        bus_.subscribe<msg::BattleInputsView>([this](const msg::BattleInputsView& v) {
            std::lock_guard lock(mutex_);
            battle_data_ = v.data;
        });
        bus_.subscribe<msg::ReconnectSettingsView>([this](const msg::ReconnectSettingsView& v) {
            std::lock_guard lock(mutex_);
            reconnect_data_ = v.settings;
        });
        bus_.subscribe<msg::InputSettingsView>([this](const msg::InputSettingsView& v) {
            std::lock_guard lock(mutex_);
            input_data_ = v.settings;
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
        server_.Post(R"(/control/(begin|end|hunt-on|hunt-off|reconnect|dead|whisper|[1-5]))", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            control(req.matches[1].str(), req.body, res);
        });
        server_.Post("/input", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            input(req.body, res);
        });
        server_.Get("/settings", [this](const httplib::Request& req, httplib::Response& res) {
            if (!authorized(req, res)) return;
            res.set_content(settings_json().dump(), "application/json");
        });
        server_.Post(R"(/settings/(battle|reconnect|priorities|click-offset|reset-mapping))",
                     [this](const httplib::Request& req, httplib::Response& res) {
                         if (!authorized(req, res)) return;
                         save_settings(req.matches[1].str(), req.body, res);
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
                    {"pushKey", config_.webpush_key},
                    {"ime", ime_korean_ ? "ko" : "en"},
                    {"dead", dead_},
                    {"whisper", whisper_}};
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
    void control(const std::string& button, const std::string& body, httplib::Response& res) {
        using Action = msg::MobileCommand::Action;
        auto action = Action::Sequence;
        Json steps;
        if (button == "dead" || button == "whisper") {
            // 사람이 표시하는 상태(본캐 사망·귓속말 확인)는 답 없이 상태 계층이 뒤집는다(Pi 전투 탭 버튼과 같다).
            msg::SetManualFlag flag;
            flag.flag = button == "dead" ? msg::SetManualFlag::Flag::Dead : msg::SetManualFlag::Flag::CheckingWhisper;
            bus_.publish(flag);
            res.status = 204;
            return;
        }
        if (button == "hunt-on" && !body.empty()) {
            // 최소 포만감을 함께 보내면 Pi 전투 탭의 '자동 우클릭 켜기' 와 같이 그 값으로 켠다.
            int satiety = 0;
            try {
                const auto value = Json::parse(body).at("minSatiety");
                if (!value.is_number_integer() || value.get<int>() < 0 || value.get<int>() > 100) throw std::invalid_argument("");
                satiety = value.get<int>();
            } catch (const std::exception&) {
                return fail(res, 400, "최소 포만감은 0~100 사이 정수여야 합니다.");
            }
            return respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::StartHunting{id, satiety}); }));
        }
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

    /*
     * (앱으로서 설명) 휴대폰 직접 입력. 본문 {"kind": …} 종류:
     *   move/left/right {x, y}                         : 커서 이동·클릭(조이스틱·화면 탭)
 *   drag {from: {x, y}, to: {x, y}, button}        : 누른 채 끌기. HID 는 시퀀스가 끝날 때 버튼을 떼므로 누름·이동·뗌을 한 시퀀스로 보낸다
     *   keys {keys: [{key, mods: [...]}, …]}          : 가상 키보드에서 누른 키들(연달아 누른 것을 한 번에 보낸다)
     *   text {text}                                    : 문자열. 노트북 입력 모드 추정값에 맞춰 한/영을 끼운다(typing_steps)
     *   ime {korean}                                   : 입력 모드 추정값만 고친다(HID 입력 없음)
     *   esc·enter·tab·ctrl·alt·space                   : 예전 휴대폰 화면의 키 버튼
     *   응답은 {"ime": "ko"|"en"}(지금 추정값)이다.
     * (개발지식을 위한 설명) HID 키보드는 글자가 아니라 키 위치를 보내 노트북 IME 가 한글이면 g 가 ㅎ 이 된다. Pi 는 IME 상태를 읽을 수 없어
     *   한/영 키를 보낼 때마다 뒤집는 추정값을 두고, 사람이 화면을 보고 틀렸으면 ime 로 바로잡는다.
     */
    void input(const std::string& body, httplib::Response& res) {
        Json steps = Json::array();
        bool korean = false;
        {
            std::lock_guard lock(mutex_);
            korean = ime_korean_;
        }
        try {
            const auto input = Json::parse(body);
            const auto kind = input.at("kind").get<std::string>();
            if (kind == "ime") {
                const bool next = input.at("korean").get<bool>();
                {
                    std::lock_guard lock(mutex_);
                    ime_korean_ = next;
                }
                return ime_reply(res);  // ime_reply 가 다시 잠그므로 잠금을 푼 뒤 부른다
            }
            if (kind == "move" || kind == "left" || kind == "right") {
                steps.push_back({{"goto", {{"x", input.at("x")}, {"y", input.at("y")}}}});
                if (kind != "move") {
                    steps.push_back({{"wait", 30}});
                    steps.push_back({{"click", kind == "right" ? 1 : 2}});
                }
            } else if (kind == "drag") {
                const auto& from = input.at("from");
                const auto& to = input.at("to");
                const int button = input.value("button", std::string("left")) == "right" ? 1 : 2;
                const double x0 = from.at("x").get<double>(), y0 = from.at("y").get<double>();
                const double x1 = to.at("x").get<double>(), y1 = to.at("y").get<double>();
                steps = Json::array({{{"goto", {{"x", from.at("x")}, {"y", from.at("y")}}}}, {{"wait", 30}},
                                     {{"mousedown", button}}, {{"wait", 80}}});
                // 게임이 끌기로 알아보도록 한 번에 건너뛰지 않고 8단계로 나눠 옮긴다.
                for (int i = 1; i <= 8; ++i) {
                    steps.push_back({{"goto", {{"x", static_cast<int>(std::lround(x0 + (x1 - x0) * i / 8))},
                                               {"y", static_cast<int>(std::lround(y0 + (y1 - y0) * i / 8))}}}});
                    steps.push_back({{"wait", 25}});
                }
                steps.push_back({{"wait", 60}});
                steps.push_back({{"mouseup", button}});
            } else if (kind == "keys") {
                const auto& keys = input.at("keys");
                if (!keys.is_array() || keys.empty() || keys.size() > 64) return fail(res, 400, "키는 1~64개여야 합니다.");
                for (const auto& item : keys) {
                    std::string combo;
                    for (const auto& mod : item.value("mods", Json::array())) combo += mod.get<std::string>() + "+";
                    const std::string key = item.at("key").get<std::string>();
                    combo += key;
                    if (!steps.empty()) steps.push_back({{"wait", kKeyGapMs}});
                    steps.push_back({{"keyboard", combo}});
                    // 한/영 키는 노트북 입력 모드를 뒤집는다(성공했을 때만 추정값에 반영).
                    if (key == "hangul") korean = !korean;
                }
            } else if (kind == "text") {
                auto plan = common::typing_steps(input.at("text").get<std::string>(), korean, kTypingIntervalMs);
                steps = std::move(plan.steps);
                korean = plan.korean;
            } else if (kind == "esc" || kind == "enter" || kind == "tab" || kind == "ctrl" ||
                       kind == "alt" || kind == "space") {
                steps.push_back({{"keyboard", kind}});
            } else {
                return fail(res, 400, "알 수 없는 입력입니다.");
            }
        } catch (const common::SequenceError& error) {
            return fail(res, 400, error.what());
        } catch (const Json::exception&) {
            return fail(res, 400, "입력 형식이 올바르지 않습니다.");
        }
        // 앞 입력이 아직 HID 를 쓰고 있으면 엔진이 거절한다. 휴대폰의 연속 입력이 버려지지 않게 그 거절만 잠시 뒤 다시 보낸다.
        const bool quiet = steps.size() == 1 && steps[0].contains("goto");
        const auto deadline = Clock::now() + kBusyRetry;
        std::optional<Reply> reply;
        for (;;) {
            reply = ask([&](std::uint64_t id) {
                bus_.publish(msg::MobileCommand{id, msg::MobileCommand::Action::Sequence, steps, quiet});
            });
            if (!reply || reply->ok || reply->error != msg::kInputBusyError || Clock::now() >= deadline) break;
            std::this_thread::sleep_for(30ms);
        }
        if (!reply || !reply->ok) return respond(res, reply);
        {
            std::lock_guard lock(mutex_);
            ime_korean_ = korean;
        }
        ime_reply(res);
    }

    // ime_reply 는 지금 입력 모드 추정값을 JSON 으로 응답합니다(휴대폰이 한/영 표시를 바로 바꾸게).
    void ime_reply(httplib::Response& res) {
        std::lock_guard lock(mutex_);
        res.set_content(Json{{"ime", ime_korean_ ? "ko" : "en"}}.dump(), "application/json");
    }

    /*
     * (앱으로서 설명) 휴대폰 '설정' 화면이 보일 값. Pi 화면의 전투·보정·입력 설정·재접속 탭의 숫자·체크 값이다(시퀀스 내용은 Pi 에서 고친다).
     *   battle: 전투 좌표·대상별 앞쪽 거리·속도 측정 화살표·퇴각 간격·전투 모드·색상 식별 설정(colorFields 가 칸 목록), priorities: 입력 종류별 우선순위(퇴각은 고정),
     *   reconnect: 재접속 설정 전체, clickOffset: 우클릭 Y 보정, minSatiety: 자동 우클릭 최소 포만감.
     *   값을 아직 받지 못한 항목은 null 이다(휴대폰은 그 칸을 숨긴다).
     */
    Json settings_json() {
        std::lock_guard lock(mutex_);
        Json battle;
        if (battle_data_.is_object()) {
            battle = Json::object();
            for (const char* key : kBattleNumbers)
                if (battle_data_.contains(key)) battle[key] = battle_data_[key];
            // 전투 모드와 색상 식별 설정(칸 목록은 아래 colorFields 로 함께 보내 휴대폰이 Pi 와 같은 칸을 그린다).
            battle["battle_mode"] = common::is_color_mode(battle_data_) ? common::kBattleModeColor : common::kBattleModeHp;
            battle["color"] = battle_data_.contains("color") ? battle_data_["color"] : common::default_color_json();
            battle["targets"] = Json::array();
            if (battle_data_.contains("targets"))
                for (const auto& target : battle_data_["targets"])
                    battle["targets"].push_back(Json{{"lead_px", target.value("lead_px", Json())},
                                                     {"pan_ms", target.value("pan_ms", Json())}});
        }
        Json priorities;
        if (input_data_.is_object()) {
            priorities = Json::array();
            const auto& values = input_data_.value("priorities", Json::object());
            for (const auto& info : common::kInputKinds)
                priorities.push_back(Json{{"key", info.key},
                                          {"label", info.label},
                                          {"value", values.value(info.key, info.default_priority)},
                                          {"fixed", info.kind == common::InputKind::Retreat}});
        }
        Json color_fields = Json::array();
        for (const auto& field : common::kColorFields)
            color_fields.push_back(Json{{"key", field.key},
                                        {"label", field.label},
                                        {"unit", field.unit},
                                        {"section", field.section},
                                        {"kind", field.kind == common::ColorFieldKind::Toggle    ? "toggle"
                                                 : field.kind == common::ColorFieldKind::Integer ? "integer"
                                                                                                 : "number"},
                                        {"min", field.minimum},
                                        {"max", field.maximum}});
        return Json{{"battle", battle},
                    {"colorFields", color_fields},
                    {"priorities", priorities},
                    {"priorityRange", {common::kMinInputPriority, common::kMaxInputPriority}},
                    {"reconnect", reconnect_data_.is_object() ? reconnect_data_ : Json()},
                    {"clickOffset", has_view_ ? Json(click_offset_) : Json()},
                    {"minSatiety", has_view_ ? Json(min_satiety_) : Json()}};
    }

    /*
     * (앱으로서 설명) 휴대폰 설정 저장. 휴대폰은 바꾼 숫자만 보내고, 패널이 가진 현재 설정 원본에 덮어써 Pi 화면과 같은 명령으로 엔진에 넘긴다.
     *   검증·저장·즉시 적용은 엔진이 Pi 화면 저장 때와 똑같이 한다(틀린 값이면 그 문구로 409).
     */
    void save_settings(const std::string& what, const std::string& body, httplib::Response& res) {
        Json given;
        try {
            given = body.empty() ? Json::object() : Json::parse(body);
            if (!given.is_object()) throw std::invalid_argument("");
        } catch (const std::exception&) {
            return fail(res, 400, "설정 형식이 올바르지 않습니다.");
        }
        if (what == "reset-mapping")
            return respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::ResetMapping{id}); }));
        if (what == "click-offset") {
            if (!given.contains("offset") || !given["offset"].is_number()) return fail(res, 400, "Y 보정은 숫자여야 합니다.");
            const double offset = given["offset"].get<double>();
            return respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::SetClickOffset{id, offset}); }));
        }
        Json data;
        {
            std::lock_guard lock(mutex_);
            data = what == "battle" ? battle_data_ : what == "reconnect" ? reconnect_data_ : input_data_;
        }
        if (!data.is_object()) return fail(res, 409, "Pi 가 아직 이 설정을 읽지 못했습니다. 잠시 뒤 다시 시도하세요.");
        if (what == "battle") {
            for (const char* key : kBattleNumbers)
                if (given.contains(key)) data[key] = given[key];
            if (given.contains("battle_mode")) data["battle_mode"] = given["battle_mode"];
            // 색상 식별 설정은 표에 있는 칸만 받는다(시퀀스 같은 다른 키를 휴대폰이 덮어쓰지 못하게).
            if (given.contains("color") && given["color"].is_object()) {
                if (!data.contains("color") || !data["color"].is_object()) data["color"] = common::default_color_json();
                for (const auto& field : common::kColorFields)
                    if (given["color"].contains(field.key)) data["color"][field.key] = given["color"][field.key];
            }
            if (given.contains("targets") && given["targets"].is_array() && data["targets"].is_array()) {
                for (std::size_t i = 0; i < given["targets"].size() && i < data["targets"].size(); ++i)
                    for (const char* key : {"lead_px", "pan_ms"})
                        if (given["targets"][i].contains(key)) data["targets"][i][key] = given["targets"][i][key];
            }
            return respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::SaveBattleInputs{id, data}); }));
        }
        if (what == "reconnect") {
            for (const char* key : {"enabled", "interval_seconds", "sequence_1", "sequence_2", "command",
                                    "photo_delay_seconds", "login_delay_seconds"})
                if (given.contains(key)) data[key] = given[key];
            return respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::SaveReconnectSettings{id, data}); }));
        }
        if (given.contains("priorities") && given["priorities"].is_object())
            for (const auto& [key, value] : given["priorities"].items()) data["priorities"][key] = value;
        return respond(res, ask([&](std::uint64_t id) { bus_.publish(msg::SaveInputSettings{id, data, Json()}); }));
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
    bool dead_ = false, whisper_ = false;
    bool ime_korean_ = false;  // 노트북 입력 모드(한글/영문) 추정값. 한/영 키를 보낼 때마다 뒤집고 휴대폰에서 바로잡는다
    double click_offset_ = 0;
    int min_satiety_ = 0;
    Json battle_data_, reconnect_data_, input_data_;  // 설정 화면의 원본(BattleInputsView·ReconnectSettingsView·InputSettingsView)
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
