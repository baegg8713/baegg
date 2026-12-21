/*
 * [파일 개요] adapters/storage/trace_writer.cpp
 *
 * (앱으로서 설명)
 *   TraceWriter 구현. push(엔진 스레드) → 큐 → run(쓰기 스레드)이 JPEG 와 JSONL 한 줄을 디스크에 쓴다.
 *
 * (개발지식을 위한 설명)
 *   생산자-소비자(producer-consumer) 패턴의 교과서적 구현이다: mutex 로 큐 보호, condition_variable 로 깨우기,
 *   종료 표시(closed_)를 본 소비자는 남은 일을 다 한 뒤 끝난다(graceful shutdown).
 *
 * (언어/문법 설명)
 *   콜백(std::function) 호출은 락 밖에서 한다: 콜백이 무엇을 할지 모르므로 락을 쥔 채 부르면 교착 위험이 있다.
 */
#include "adapters/storage/trace_writer.hpp"

#include <cstdio>
#include <filesystem>

#include "adapters/storage/aim_overlay.hpp"
#include "adapters/storage/file_util.hpp"
#include "common/py_json.hpp"

namespace pi::adapters::storage_detail {

// (언어/문법 설명) 생성자 초기화 리스트에서 값으로 받은 인자를 std::move 로 멤버에 옮기는 "값으로 받고 이동" 관용구.
TraceWriter::TraceWriter(std::string manifest, std::size_t capacity, std::function<void(const std::string&)> log,
                         std::function<void(std::uint64_t)> on_drop)
    : manifest_(std::move(manifest)), capacity_(capacity), log_(std::move(log)), on_drop_(std::move(on_drop)) {
    thread_ = std::thread([this] { run(); });
}

TraceWriter::~TraceWriter() { join(); }

// (개발지식을 위한 설명) 비차단(non-blocking) 넣기: 가득 차면 기다리지 않고 버린다. 버린 개수 알림은 락을 푼 뒤 한다.
// (언어/문법 설명) dropped = ++dropped_; atomic 의 전위 증가는 원자적으로 1 올리고 새 값을 돌려준다.
void TraceWriter::push(Item item) {
    std::uint64_t dropped = 0;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        if (queue_.size() >= capacity_) {
            dropped = ++dropped_;
        } else {
            queue_.push_back(std::move(item));
        }
    }
    if (dropped) {
        if (on_drop_) on_drop_(dropped);  // (언어/문법 설명) 빈 std::function 을 호출하면 예외라 먼저 비었는지 확인한다
        return;
    }
    wake_.notify_one();
}

void TraceWriter::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    wake_.notify_all();
}

void TraceWriter::join() {
    close();
    if (thread_.joinable()) thread_.join();
}

// run 은 쓰기 스레드 본체로, 큐에서 꺼낸 항목의 이미지와 JSON 한 줄을 디렉터리에 씁니다(Python BattleTrace.run).
// 닫혀도 큐에 남은 것은 다 쓰고 끝난다. 디스크 오류면 같은 실패를 되풀이하지 않게 한 번 알리고 영구히 멈춘다.
/*
 * (앱으로서 설명) 이미지 파일 이름: 이름을 준 경우(영상 기록 "<sequence>_<sender_ns>.jpg") 그대로 쓰고 sha256 을 남긴다.
 *   이름이 없으면(전투 진단) "<monotonic 6자리>_<event>.jpg". 폴더당 240장이 넘으면 이미지는 버리고 image_limit_reached 표시.
 * (언어/문법 설명)
 *   - entry["monotonic"].get<double>() 은 nlohmann::json 값을 원하는 C++ 타입으로 꺼내는 템플릿 멤버 함수다.
 *   - const auto& bytes = *item.image; shared_ptr 를 역참조해 벡터 참조를 얻는다.
 *   - std::string(bytes.begin(), bytes.end()) 로 바이트 벡터를 string 으로 복사(write_file 이 string 을 받는다).
 */
void TraceWriter::run() {
    std::string path;
    int images = 0;
    for (;;) {
        Item item;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return closed_ || !queue_.empty(); });
            if (queue_.empty()) return;
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        try {
            make_directories(item.directory);
            // 디렉터리가 바뀌면(새 전투) 이미지 개수 제한을 다시 센다.
            if (item.directory != path) {
                path = item.directory;
                images = 0;
            }
            auto& entry = item.entry;
            // 조준 진단(overlay)이 있으면 이 기록 스레드에서 이미지 위에 그린다(엔진 스레드에서 디코드·인코드하지 않게).
            if (item.image && entry.contains("overlay")) item.image = draw_aim_overlay(item.image, entry["overlay"]);
            if (item.image && (!item.image_name.empty() || images < kTraceImageLimit)) {
                ++images;
                std::string name = item.image_name;
                if (name.empty()) {
                    char stamp[64];
                    std::snprintf(stamp, sizeof stamp, "%.6f", entry["monotonic"].get<double>());
                    name = std::string(stamp) + "_" + entry["event"].get<std::string>() + ".jpg";
                }
                const auto& bytes = *item.image;
                write_file((std::filesystem::path(item.directory) / name).string(),
                           std::string(bytes.begin(), bytes.end()));
                entry["image"] = name;
                if (!item.image_name.empty()) {
                    entry["sha256"] = sha256_hex(bytes.data(), bytes.size());
                    entry["dropped"] = dropped_.load();
                }
            } else if (item.image) {
                entry["image_limit_reached"] = true;
            }
            append_file((std::filesystem::path(item.directory) / manifest_).string(), common::py_dumps(entry) + "\n");
        } catch (const std::exception& error) {
            if (log_) log_(std::string("전투 진단 저장 실패 · ") + error.what());
            std::lock_guard lock(mutex_);  // (언어/문법 설명) 이 lock_guard 는 return 으로 함수를 나갈 때 자동으로 풀린다
            closed_ = true;
            queue_.clear();
            return;
        }
    }
}

}  // namespace pi::adapters::storage_detail
