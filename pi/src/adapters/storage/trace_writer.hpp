// 진단 기록(JSONL + JPEG)을 자기 스레드에서 파일로 쓰는 기록기입니다(Python battle_trace.BattleTrace).
// 엔진 스레드가 디스크 쓰기로 멈추면 10 FPS 판단이 밀리므로 쓰기를 분리하고, 큐가 차면 버리고 센다.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "messages/common.hpp"

namespace pi::adapters::storage_detail {

// kTraceImageLimit 은 이름 없는 진단 이미지를 폴더당 저장하는 최대 장수입니다.
// 전투가 길어져도 디스크를 채우지 않게 한다(Python 240). 이름을 준 영상 기록 이미지는 대조에 빠짐이 없어야 해 제한하지 않는다.
inline constexpr int kTraceImageLimit = 240;

// TraceWriter 는 진단 항목을 큐로 받아 스레드 하나가 디렉터리별 매니페스트에 덧붙이는 기록기입니다.
// 큐 크기는 전투 진단 64, 영상 기록 128(Python 과 같다). 디스크 오류가 나면 한 번 알리고 기록을 영구히 멈춘다.
class TraceWriter {
public:
    // Item 은 기록 한 건입니다: 쓸 디렉터리, JSON 한 줄(키 순서 유지), 선택 JPEG 와 그 파일 이름.
    // image_name 이 있으면 그 이름으로 저장하고 sha256·dropped 를 붙인다(영상 대조용).
    struct Item {
        std::string directory;
        nlohmann::ordered_json entry;
        msg::Bytes image;
        std::string image_name;
    };

    // TraceWriter 는 매니페스트 파일 이름·큐 크기·알림 함수를 받아 쓰기 스레드를 띄웁니다.
    // log 는 쓰기 실패 문구, on_drop 은 버린 개수가 늘 때마다 새 개수로 불린다(어느 스레드에서나 불릴 수 있다).
    TraceWriter(std::string manifest, std::size_t capacity, std::function<void(const std::string&)> log,
                std::function<void(std::uint64_t)> on_drop);
    ~TraceWriter();
    TraceWriter(const TraceWriter&) = delete;
    TraceWriter& operator=(const TraceWriter&) = delete;

    // push 는 항목을 큐에 넣고 바로 돌아옵니다. 닫혔으면 버리고(세지 않음), 가득 차면 버리고 dropped 를 센다.
    // 호출 스레드(엔진)를 디스크 때문에 막지 않으려는 것이다(Python put_nowait).
    void push(Item item);

    // close 는 새 기록을 막고, 쓰기 스레드가 남은 큐를 다 쓰고 끝나게 합니다(join 하지 않는다).
    // msg::Shutdown 처리처럼 엔진 스레드에서 부를 수 있게 기다리지 않는다.
    void close();

    // join 은 close 한 뒤 쓰기 스레드가 끝날 때까지 기다립니다.
    // adapter 의 stop() 이 스레드를 남기지 않게 한다.
    void join();

    // dropped 는 지금까지 버린 항목 수입니다.
    // 'end' 진단 기록과 frames.jsonl 의 dropped 필드에 쓴다.
    std::uint64_t dropped() const { return dropped_.load(); }

private:
    void run();

    std::string manifest_;
    std::size_t capacity_;
    std::function<void(const std::string&)> log_;
    std::function<void(std::uint64_t)> on_drop_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Item> queue_;
    bool closed_ = false;
    std::atomic<std::uint64_t> dropped_{0};
    std::thread thread_;
};

}  // namespace pi::adapters::storage_detail
