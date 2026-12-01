// 휴대폰 알림 구현입니다(mobile_notifier.hpp 설명 참고).
// cpp-httplib·libcurl 이 있는 빌드(PI_MOBILE_HTTP)에서만 컴파일된다. 없으면 휴대폰 패널 전체가 꺼진다.
#ifdef PI_MOBILE_HTTP
#include "app/mobile_notifier.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <utility>

#include <curl/curl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "messages/storage.hpp"

namespace pi::app {

namespace fs = std::filesystem;

namespace {

// discard 는 ntfy 응답 본문을 버리는 curl 쓰기 콜백입니다.
// 본문을 받지 않으면 curl 이 표준 출력에 찍어 앱 로그를 어지럽힌다.
size_t discard(char*, size_t size, size_t count, void*) {
    return size * count;
}

}  // namespace

MobileNotifier::MobileNotifier(bus::Bus& bus, MobileConfig config, fs::path mobile_dir, fs::path config_dir)
    : bus_(bus), config_(std::move(config)), mobile_dir_(std::move(mobile_dir)), config_dir_(std::move(config_dir)) {
    if (config_.web_push() || config_.ntfy()) thread_ = std::thread([this] { loop(); });
}

MobileNotifier::~MobileNotifier() {
    stop();
}

void MobileNotifier::stop() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        queue_.clear();
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void MobileNotifier::enqueue(std::string text) {
    if (!thread_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        if (closing_ || queue_.size() >= kAlertQueueLimit) return;
        queue_.push_back(std::move(text));
    }
    wake_.notify_all();
}

PushResult MobileNotifier::web_push(const std::string& action, const std::string& body) const {
    // 이름 없는 임시 파일을 표준 입력으로 넘긴다. 파이프와 달리 자식이 늦게 읽어도 부모가 쓰기에서 막히지 않는다.
    auto close_file = [](FILE* file) noexcept { std::fclose(file); };
    std::unique_ptr<FILE, decltype(close_file)> input(std::tmpfile(), close_file);
    if (!input || std::fwrite(body.data(), 1, body.size(), input.get()) != body.size() ||
        std::fseek(input.get(), 0, SEEK_SET) != 0)
        return PushResult::Failed;
    std::string python = (config_dir_ / "webpush-env/bin/python").string();
    std::string helper = (mobile_dir_ / "web_push.py").string();
    std::string dir = config_dir_.string();
    std::string operation = action;
    char* args[] = {python.data(), helper.data(), dir.data(), operation.data(), nullptr};
    posix_spawn_file_actions_t files;
    if (posix_spawn_file_actions_init(&files)) return PushResult::Failed;
    pid_t child{};
    int error = posix_spawn_file_actions_adddup2(&files, fileno(input.get()), STDIN_FILENO);
    if (!error) error = posix_spawn(&child, python.c_str(), &files, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&files);
    if (error) return PushResult::Failed;
    int status = 0;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return PushResult::Failed;
    if (!WIFEXITED(status)) return PushResult::Failed;
    switch (WEXITSTATUS(status)) {
        case 0: return PushResult::Ok;
        case 2: return PushResult::BadSubscription;
        case 3: return PushResult::Expired;
        default: return PushResult::Failed;
    }
}

bool MobileNotifier::send_ntfy(const std::string& text) const {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) return false;
    const std::string url = "https://ntfy.sh/" + config_.ntfy_topic;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, &discard);
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, text.c_str());
    return curl_easy_perform(curl.get()) == CURLE_OK;
}

void MobileNotifier::loop() {
    for (;;) {
        std::string text;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closing_ || !queue_.empty(); });
            if (closing_) return;
            text = std::move(queue_.front());
            queue_.pop_front();
        }
        if (config_.web_push()) {
            if (web_push("send", text) != PushResult::Ok)
                bus_.publish(msg::LogLine{"휴대폰 앱 푸시 전송 실패 · Pi 인터넷 연결을 확인하세요.", "mobile"});
        } else if (!send_ntfy(text)) {
            bus_.publish(msg::LogLine{"휴대폰 알림 전송 실패 · 인터넷 연결과 ntfy 설정을 확인하세요.", "mobile"});
        }
    }
}

}  // namespace pi::app
#endif
