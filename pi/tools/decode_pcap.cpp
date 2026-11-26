// decode_pcap 은 PCAPNG 캡처 파일을 해석해 레코드를 JSONL 로 출력하는 오프라인 도구입니다.
// Python 의 read_pcapng + MonitorDecoder(live=False) 와 같은 레코드(gersang.monitor/1)를 내므로, 노트북에서 저장한 캡처를
// Python 없이 같은 형식으로 볼 수 있다. 출력의 키 순서는 이름순이다(값은 Python 과 같다).
//
// 사용: decode_pcap <capture.pcapng> [--server IPv4] [--lookup gersang_lookup.json] [--live]
//   --server 를 주지 않으면 포트(8000·4011)만으로 방향을 가른다.
//   --lookup 기본값은 실행 파일 기준이 아니라 현재 디렉터리의 gersang_lookup.json 이다.
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>

#include "interpret/packet/game_lookup.hpp"
#include "interpret/packet/monitor_decoder.hpp"
#include "interpret/packet/pcapng.hpp"

namespace {

// usage 는 사용법을 표준 오류로 알리고 종료 코드 2 를 돌려줍니다.
// 인자가 틀렸을 때 무엇을 넣어야 하는지 바로 보이게 하려고 둡니다.
int usage() {
    std::cerr << "사용: decode_pcap <capture.pcapng> [--server IPv4] [--lookup gersang_lookup.json] [--live]\n";
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::string path;
    std::string server;
    std::string lookup_path = "gersang_lookup.json";
    bool live = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--server" && i + 1 < argc) {
            server = argv[++i];
        } else if (arg == "--lookup" && i + 1 < argc) {
            lookup_path = argv[++i];
        } else if (arg == "--live") {
            live = true;
        } else if (!arg.empty() && arg[0] != '-' && path.empty()) {
            path = arg;
        } else {
            return usage();
        }
    }
    if (path.empty()) {
        return usage();
    }
    using namespace pi::interpret::packet;
    try {
        GameLookup lookup = GameLookup::load(lookup_path);
        if (lookup.empty()) {
            std::cerr << "이름표를 읽지 못해 이름 없이 해석합니다: " << lookup_path << "\n";
        }
        std::vector<Packet> packets = read_pcapng_file(path);
        std::string source = std::filesystem::path(path).stem().string();
        MonitorDecoder decoder(
            server, source,
            [](Record record) {
                std::cout << record_to_json(record).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
                          << '\n';
            },
            lookup, live);
        for (const Packet& packet : packets) {
            decoder.feed(packet);
        }
        decoder.finish();
    } catch (const std::exception& error) {
        std::cerr << "decode_pcap: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
