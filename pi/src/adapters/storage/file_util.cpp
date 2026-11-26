#include "adapters/storage/file_util.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <stdexcept>

namespace pi::adapters::storage_detail {

namespace {

// os_error 는 Python OSError 의 str 과 같은 "[Errno N] 설명: '경로'" 문구입니다.
// 오류 창·로그에 Python 판과 같은 모양의 원인을 남긴다.
std::runtime_error os_error(int error, const std::string& path) {
    return std::runtime_error("[Errno " + std::to_string(error) + "] " + std::strerror(error) + ": '" + path + "'");
}

// write_fd 는 열린 fd 에 data 를 모두 씁니다.
// write 는 일부만 쓸 수 있어 끝까지 반복한다. 실패하면 errno 를 돌려준다(0 이면 성공).
int write_fd(int fd, const std::string& data) {
    std::size_t written = 0;
    while (written < data.size()) {
        ssize_t n = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        written += static_cast<std::size_t>(n);
    }
    return 0;
}

// write_with_flags 는 flags 로 연 파일에 data 를 쓰고 닫습니다.
// 덮어쓰기·덧붙이기·임시 파일 쓰기가 같은 오류 처리를 쓰게 한다.
void write_with_flags(const std::string& path, const std::string& data, int flags, bool sync) {
    int fd = ::open(path.c_str(), flags | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) throw os_error(errno, path);
    int error = write_fd(fd, data);
    if (!error && sync && ::fsync(fd) != 0) error = errno;
    if (::close(fd) != 0 && !error) error = errno;
    if (error) throw os_error(error, path);
}

// local_tm 은 지금 로컬 시각과 마이크로초입니다.
// 여러 시각 문자열이 같은 방식(마이크로초 버림)으로 만들어지게 한다.
std::tm local_tm(long& micros) {
    auto now = std::chrono::system_clock::now();
    auto total = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    std::time_t seconds = static_cast<std::time_t>(total / 1000000);
    micros = static_cast<long>(total % 1000000);
    std::tm tm{};
    localtime_r(&seconds, &tm);
    return tm;
}

// kSha256K 는 SHA-256 라운드 상수입니다(FIPS 180-4).
// 표준 값이라 바꾸면 해시가 달라진다.
constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

// rotr 는 32비트 오른쪽 회전입니다.
// SHA-256 압축 함수의 기본 연산이다.
constexpr std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

}  // namespace

std::string read_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw os_error(errno, path);
    std::string data;
    char buffer[65536];
    for (;;) {
        ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) continue;
            int error = errno;
            ::close(fd);
            throw os_error(error, path);
        }
        if (n == 0) break;
        data.append(buffer, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return data;
}

void make_directories(const std::string& path) {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    if (error) throw os_error(error.value(), path);
}

void write_atomic(const std::string& path, const std::string& data) {
    std::filesystem::path target(path);
    if (target.has_parent_path()) make_directories(target.parent_path().string());
    std::string temporary = std::filesystem::path(target).replace_extension(".tmp").string();
    try {
        write_with_flags(temporary, data, O_CREAT | O_TRUNC, true);
        if (::rename(temporary.c_str(), path.c_str()) != 0) throw os_error(errno, path);
    } catch (...) {
        ::unlink(temporary.c_str());
        throw;
    }
}

void write_file(const std::string& path, const std::string& data) { write_with_flags(path, data, O_CREAT | O_TRUNC, false); }

void append_file(const std::string& path, const std::string& data) { write_with_flags(path, data, O_CREAT | O_APPEND, false); }

std::string sha256_hex(const std::uint8_t* data, std::size_t size) {
    std::array<std::uint32_t, 8> h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::vector<std::uint8_t> message(data, data + size);
    std::uint64_t bits = static_cast<std::uint64_t>(size) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0);
    for (int shift = 56; shift >= 0; shift -= 8) message.push_back(static_cast<std::uint8_t>(bits >> shift));
    std::array<std::uint32_t, 64> w{};
    for (std::size_t block = 0; block < message.size(); block += 64) {
        for (int i = 0; i < 16; ++i) {
            const std::uint8_t* p = message.data() + block + i * 4;
            w[i] = (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
        }
        for (int i = 16; i < 64; ++i) {
            std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, hh] = h;
        for (int i = 0; i < 64; ++i) {
            std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            std::uint32_t ch = (e & f) ^ (~e & g);
            std::uint32_t t1 = hh + s1 + ch + kSha256K[i] + w[i];
            std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            std::uint32_t t2 = s0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }
    std::string out;
    char piece[9];
    for (auto v : h) {
        std::snprintf(piece, sizeof piece, "%08x", v);
        out += piece;
    }
    return out;
}

std::string iso_local_now() {
    long micros = 0;
    std::tm tm = local_tm(micros);
    char head[32];
    std::strftime(head, sizeof head, "%Y-%m-%dT%H:%M:%S", &tm);
    char out[48];
    std::snprintf(out, sizeof out, "%s.%03ld", head, micros / 1000);
    return out;
}

std::string stamp_local_now() {
    long micros = 0;
    std::tm tm = local_tm(micros);
    char head[32];
    std::strftime(head, sizeof head, "%Y%m%d_%H%M%S", &tm);
    char out[48];
    std::snprintf(out, sizeof out, "%s_%06ld", head, micros);
    return out;
}

std::string clock_local_now() {
    long micros = 0;
    std::tm tm = local_tm(micros);
    char out[16];
    std::strftime(out, sizeof out, "%H:%M:%S", &tm);
    return out;
}

double steady_now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace pi::adapters::storage_detail
