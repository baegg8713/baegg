#include "adapters/screen/shuffle_process.hpp"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <spawn.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace pi::adapters {

ShuffleProcess::~ShuffleProcess() { stop(); }

void ShuffleProcess::start(const std::string& script) {
    if (::access(script.c_str(), R_OK) != 0) {
        const int code = errno;
        throw std::runtime_error(std::string(code == ENOENT ? "스크립트 없음 · " : "스크립트 읽기 실패 · ") +
                                 script + " · " + std::strerror(code));
    }
    int sockets[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0)
        throw std::runtime_error(std::strerror(errno));
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc == 0) {
        rc = posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO);
        if (rc == 0) rc = posix_spawn_file_actions_adddup2(&actions, sockets[1], STDOUT_FILENO);
        char python[] = "/usr/bin/python3", source[] = "--source", input[] = "-";
        char* argv[] = {python, const_cast<char*>(script.c_str()), source, input, nullptr};
        pid_t child;
        if (rc == 0) rc = posix_spawn(&child, python, &actions, nullptr, argv, environ);
        if (rc == 0) pid_ = child;
        posix_spawn_file_actions_destroy(&actions);
    }
    ::close(sockets[1]);
    if (rc != 0) {
        ::close(sockets[0]);
        throw std::runtime_error(std::string("/usr/bin/python3 실행 실패 · ") + std::strerror(rc));
    }
    // Keep room for one 418x317 BGR frame while Python is processing the previous one.
    int buffer = 418 * 317 * 3;
    ::setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &buffer, sizeof buffer);
    socket_ = sockets[0];
}

void ShuffleProcess::stop() {
    if (socket_ >= 0) ::close(socket_);
    socket_ = -1;
    if (pid_ > 0) {
        ::kill(pid_, SIGKILL);
        while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
    pid_ = -1;
    pending_.release();
    written_ = 0;
}

std::optional<int> ShuffleProcess::poll_result(std::string& error) {
    if (!running()) return {};
    int status;
    auto child = ::waitpid(pid_, &status, WNOHANG);
    if (child == 0 || (child < 0 && errno == EINTR)) return {};
    if (child < 0) error = std::string("프로세스 확인 실패 · ") + std::strerror(errno);
    else if (WIFSIGNALED(status)) error = "Python 강제 종료 · 신호 " + std::to_string(WTERMSIG(status));
    else if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
        error = "Python 비정상 종료 · 종료 코드 " + std::to_string(WEXITSTATUS(status));
    pid_ = -1;
    char output[3]{};
    // stdout carries the normal one-line CLI result.
    auto count = ::recv(socket_, output, sizeof output, MSG_DONTWAIT);
    stop();
    if (child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
        count == 2 && output[1] == '\n' && output[0] >= '1' && output[0] <= '5')
        return output[0] - '0';
    if (error.empty()) error = "결과 형식 오류 · 1~5번 응답 없음";
    return 0;
}

void ShuffleProcess::offer(const msg::Bytes& jpeg) {
    if (pending_.empty()) {
        cv::Mat frame = cv::imdecode(*jpeg, cv::IMREAD_COLOR);
        if (frame.empty()) throw std::runtime_error("JPEG 화면 디코딩 실패");
        if (frame.size() != cv::Size(1280, 720))
            throw std::runtime_error("화면 크기 오류 · 수신 " + std::to_string(frame.cols) + "×" +
                                     std::to_string(frame.rows) + " · 1280×720 전체 화면이 필요합니다");
        cv::resize(frame(cv::Rect(430, 218, 418, 327)), pending_, {418, 317}, 0, 0, cv::INTER_AREA);
    }
    const auto size = pending_.total() * pending_.elemSize();
    auto n = ::send(socket_, pending_.data + written_, size - written_, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n > 0) written_ += static_cast<std::size_t>(n);
    // Keep partial frames intact. If the socket accepted nothing, try a fresh frame next time.
    if (written_ == size || written_ == 0) {
        pending_.release();
        written_ = 0;
    }
}

}  // namespace pi::adapters
