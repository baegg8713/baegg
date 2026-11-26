#include "adapters/storage/trace_writer.hpp"

#include <cstdio>
#include <filesystem>

#include "adapters/storage/file_util.hpp"
#include "common/py_json.hpp"

namespace pi::adapters::storage_detail {

TraceWriter::TraceWriter(std::string manifest, std::size_t capacity, std::function<void(const std::string&)> log,
                         std::function<void(std::uint64_t)> on_drop)
    : manifest_(std::move(manifest)), capacity_(capacity), log_(std::move(log)), on_drop_(std::move(on_drop)) {
    thread_ = std::thread([this] { run(); });
}

TraceWriter::~TraceWriter() { join(); }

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
        if (on_drop_) on_drop_(dropped);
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
            std::lock_guard lock(mutex_);
            closed_ = true;
            queue_.clear();
            return;
        }
    }
}

}  // namespace pi::adapters::storage_detail
