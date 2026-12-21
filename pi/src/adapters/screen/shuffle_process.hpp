#pragma once

#include "messages/common.hpp"
#include <opencv2/core.hpp>
#include <string>
#include <optional>
#include <sys/types.h>

namespace pi::adapters {

// Owned by the screen connection thread, one child per shuffle round.
class ShuffleProcess {
public:
    ShuffleProcess() = default;
    ShuffleProcess(const ShuffleProcess&) = delete;
    ShuffleProcess& operator=(const ShuffleProcess&) = delete;
    ~ShuffleProcess();
    void start(const std::string& script);
    void stop();
    bool running() const { return pid_ > 0; }
    std::optional<int> poll_result(std::string& error);
    void offer(const msg::Bytes& jpeg);
private:
    pid_t pid_ = -1;
    int socket_ = -1;
    cv::Mat pending_;
    std::size_t written_ = 0;
};

}  // namespace pi::adapters
