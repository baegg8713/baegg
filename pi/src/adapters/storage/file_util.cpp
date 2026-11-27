/*
 * [파일 개요] adapters/storage/file_util.cpp
 *
 * (앱으로서 설명)
 *   file_util.hpp 의 구현. 파일 읽기/쓰기, 시각 문자열, SHA-256 을 외부 라이브러리 없이 POSIX 와 표준 C++ 로 만든다.
 *
 * (개발지식을 위한 설명)
 *   - POSIX 파일 I/O(open/read/write/fsync/close/rename/unlink)는 C++ iostream 보다 저수준이지만,
 *     오류 번호(errno)를 정확히 얻고 fsync·O_EXCL 같은 세부 동작을 제어할 수 있다.
 *   - SHA-256 은 FIPS 180-4 표준 알고리즘을 그대로 구현했다(패딩 → 64바이트 블록마다 메시지 확장 → 64라운드 압축).
 *
 * (언어/문법 설명)
 *   std::array(고정 크기 배열), 구조적 바인딩 auto [a, b, ...] = h; (C++17), catch (...) + throw; 정리 후 재던지기,
 *   std::error_code 를 받는 "예외 없는" filesystem 오버로드 등이 나온다.
 */
#include "adapters/storage/file_util.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>  // (언어/문법 설명) std::array<T, N>: 크기가 컴파일 시점에 정해진 배열(C 배열 + 컨테이너 인터페이스)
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
// (언어/문법 설명) 예외 객체를 만들어 "돌려주는" 함수다. 호출하는 쪽이 throw os_error(...) 로 던진다.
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
/*
 * (개발지식을 위한 설명)
 *   - fsync(fd): 커널 페이지 캐시에 머문 데이터를 실제 저장 장치까지 내려 쓰게 한다. 원자적 저장에서는 rename 전에 필수다
 *     (안 하면 rename 은 디스크에 반영됐는데 내용은 아직 캐시에만 있어 전원 차단 시 빈 파일이 될 수 있다).
 *   - close 도 실패할 수 있다(지연된 쓰기 오류). 첫 오류만 남기고 끝에서 한 번 던진다.
 */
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
// (언어/문법 설명) long& micros 는 출력용 참조 매개변수: 함수가 호출자의 변수에 직접 값을 쓴다.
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
// (개발지식을 위한 설명) 처음 64개 소수의 세제곱근 소수부 32비트. "숨긴 뒷문이 없다" 를 보이려고 누구나 계산할 수 있는 값을 쓴다.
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
// (언어/문법 설명) constexpr 함수: 컴파일 시점에도 계산될 수 있는 함수. 오른쪽으로 민 비트와 왼쪽으로 민 비트를 OR 해 회전을 만든다.
constexpr std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

}  // namespace

// (개발지식을 위한 설명) 64KB 버퍼로 read 를 반복해 끝(read 가 0)까지 모은다. 파일 크기를 미리 몰라도 된다.
std::string read_file(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw os_error(errno, path);
    std::string data;  // (언어/문법 설명) std::string 은 문자뿐 아니라 임의 바이트(0 포함)도 담을 수 있다
    char buffer[65536];
    for (;;) {
        ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) continue;
            int error = errno;
            ::close(fd);
            throw os_error(error, path);
        }
        if (n == 0) break;  // (개발지식을 위한 설명) EOF(파일 끝)
        data.append(buffer, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return data;
}

// (언어/문법 설명) create_directories(path, error_code&) 오버로드는 예외 대신 error 에 결과를 담는다. if (error) 로 실패를 본다.
void make_directories(const std::string& path) {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    if (error) throw os_error(error.value(), path);
}

/*
 * (개발지식을 위한 설명) 원자적 저장 구현: 부모 디렉터리 생성 → "이름.tmp" 에 O_TRUNC 로 쓰고 fsync → rename.
 *   어떤 단계에서 실패해도 임시 파일을 지워 찌꺼기를 남기지 않는다.
 * (언어/문법 설명) catch (...) 는 모든 종류의 예외를 잡는다. 정리(unlink)만 하고 throw; 로 같은 예외를 다시 던져
 *   호출자가 원래 오류를 받게 한다(정리 후 재전파 관용구).
 *   replace_extension(".tmp") 는 "a/mapping.json" → "a/mapping.tmp".
 */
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

// (개발지식을 위한 설명) O_TRUNC: 이미 있으면 길이를 0 으로 잘라 덮어쓴다.
void write_file(const std::string& path, const std::string& data) { write_with_flags(path, data, O_CREAT | O_TRUNC, false); }

// (개발지식을 위한 설명) O_APPEND: 항상 파일 끝에 쓴다.
void append_file(const std::string& path, const std::string& data) { write_with_flags(path, data, O_CREAT | O_APPEND, false); }

/*
 * (개발지식을 위한 설명) SHA-256 알고리즘:
 *   1) 초기 해시값 h[0..7](처음 8개 소수의 제곱근 소수부).
 *   2) 패딩: 메시지 뒤에 0x80, 길이가 64로 나눈 나머지 56 이 될 때까지 0, 마지막 8바이트에 원래 비트 길이(big-endian).
 *   3) 64바이트 블록마다: 16워드 → 64워드로 확장(w), 8개 작업 변수(a..h)로 64라운드 섞기, 결과를 h 에 더한다.
 *   4) h 8개를 8자리 16진수로 이어 64글자 문자열.
 *   보안 목적이 아니라 "같은 파일인지 대조" 용이라 외부 라이브러리(OpenSSL) 의존을 늘리지 않으려고 직접 구현했다.
 * (언어/문법 설명)
 *   - auto [a, b, c, d, e, f, g, hh] = h; 는 구조적 바인딩(C++17). std::array 8개 원소를 8개 변수에 복사해 받는다.
 *     (h 와 이름이 겹치지 않게 여덟째를 hh 로 했다.)
 *   - std::uint32_t 덧셈은 2^32 로 나눈 나머지로 자연히 넘친다(부호 없는 정수 오버플로는 정의된 동작). SHA 가 이를 이용한다.
 *   - ~e 는 비트 반전, ^ 는 XOR.
 */
std::string sha256_hex(const std::uint8_t* data, std::size_t size) {
    std::array<std::uint32_t, 8> h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::vector<std::uint8_t> message(data, data + size);  // (언어/문법 설명) 포인터 구간으로 벡터 생성(복사)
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
    char piece[9];  // (언어/문법 설명) 8글자 + 문자열 끝 '\0' 한 칸
    for (auto v : h) {
        std::snprintf(piece, sizeof piece, "%08x", v);  // (언어/문법 설명) %08x: 소문자 16진수, 8자리, 앞을 0 으로 채움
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
