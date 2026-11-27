/*
 * [파일 개요] tools/decode_pcap.cpp
 *
 * (앱으로서 설명)
 *   pi_app 본체와 따로 빌드되는 "오프라인 패킷 해석 도구"다. 실행 중인 앱은 libpcap 으로 실시간 패킷을 받아
 *   interpret/packet 계층(MonitorDecoder)에 넣지만, 이 도구는 이미 저장된 .pcapng 파일을 읽어 같은 디코더에 넣고
 *   레코드를 한 줄에 하나씩 JSON(JSONL)으로 표준 출력에 찍는다. 즉 "앱이 이 패킷을 어떻게 해석했을까?" 를
 *   게임·Pi·블루투스 없이 PC 에서 바로 확인하는 도구다. 새 opcode 를 분석하거나 해석 버그를 재현할 때 쓴다.
 *   빌드: cmake --build build --target decode_pcap   실행: build/decode_pcap tests/data/packet/capture.pcapng
 *
 * (개발지식을 위한 설명)
 *   "운영 코드와 같은 부품을 재사용하는 도구" 의 좋은 예다. 해석 로직을 도구용으로 따로 짜지 않고
 *   pi_interpret 라이브러리를 그대로 링크(CMakeLists.txt 의 tools 루프)하므로, 도구 결과 = 앱의 해석 결과가 보장된다.
 *   출력이 JSONL(줄마다 독립 JSON)이라 grep, jq, 파이썬 등으로 줄 단위 후처리가 쉽다.
 *   종료 코드 관례: 0 = 성공, 1 = 실행 중 오류, 2 = 사용법(인자) 오류. 셸 스크립트가 결과를 구분할 수 있다.
 *
 * (언어/문법 설명)
 *   main(int argc, char** argv) 는 C/C++ 프로그램의 진입점이다. argc 는 인자 개수(프로그램 이름 포함),
 *   argv 는 C 문자열(char*) 배열이다. argv[0] 은 실행 파일 이름이므로 인자 처리는 i = 1 부터 시작한다.
 */
// decode_pcap 은 PCAPNG 캡처 파일을 해석해 레코드를 JSONL 로 출력하는 오프라인 도구입니다.
// Python 의 read_pcapng + MonitorDecoder(live=False) 와 같은 레코드(gersang.monitor/1)를 내므로, 노트북에서 저장한 캡처를
// Python 없이 같은 형식으로 볼 수 있다. 출력의 키 순서는 이름순이다(값은 Python 과 같다).
//
// 사용: decode_pcap <capture.pcapng> [--server IPv4] [--lookup gersang_lookup.json] [--live]
//   --server 를 주지 않으면 포트(8000·4011)만으로 방향을 가른다.
//   --lookup 기본값은 실행 파일 기준이 아니라 현재 디렉터리의 gersang_lookup.json 이다.
#include <cstdio>       // (언어/문법 설명) <cstdio> 는 C 의 stdio.h 를 std 네임스페이스로 가져온 C++ 판 헤더다.
#include <exception>    // (언어/문법 설명) std::exception: 모든 표준 예외의 기반 클래스. 아래 catch 에서 쓴다.
#include <filesystem>   // (언어/문법 설명) C++17 std::filesystem: 경로 조작·파일 검사. 여기서는 파일 이름(stem)만 뽑는다.
#include <iostream>     // (언어/문법 설명) std::cout(표준 출력)·std::cerr(표준 오류) 스트림.
#include <string>

// (언어/문법 설명) "" 로 감싼 include 는 프로젝트 헤더다. CMake 가 src/ 를 include 경로에 넣었으므로 src/ 기준 경로로 쓴다.
// (개발지식을 위한 설명) tools/ 는 계층 규칙 검사(check_layers.cmake) 대상이 아니라서 interpret 계층 헤더를 직접 include 해도 된다.
#include "interpret/packet/game_lookup.hpp"      // (앱으로서 설명) 맵·아이템 번호 → 이름 표(gersang_lookup.json)
#include "interpret/packet/monitor_decoder.hpp"  // (앱으로서 설명) TCP 재조립 + 메시지 해석기. 앱과 같은 것을 쓴다
#include "interpret/packet/pcapng.hpp"           // (앱으로서 설명) .pcapng 파일 → Packet 목록

// (언어/문법 설명) 이름 없는 namespace 안의 함수는 이 .cpp 파일 안에서만 보인다(내부 링크). C 의 static 함수와 같은 효과로,
//   다른 파일의 같은 이름 함수와 링크 충돌이 나지 않는다.
namespace {

// usage 는 사용법을 표준 오류로 알리고 종료 코드 2 를 돌려줍니다.
// 인자가 틀렸을 때 무엇을 넣어야 하는지 바로 보이게 하려고 둡니다.
// (개발지식을 위한 설명) 사용법·오류는 stdout 이 아니라 stderr 로 낸다. stdout 은 JSONL 결과 전용이라
//   `decode_pcap x.pcapng > out.jsonl` 처럼 파일로 돌려도 결과에 안내문이 섞이지 않는다.
int usage() {
    std::cerr << "사용: decode_pcap <capture.pcapng> [--server IPv4] [--lookup gersang_lookup.json] [--live]\n";
    return 2;
}

}  // namespace

/*
 * (앱으로서 설명)
 *   흐름: 1) 인자 해석 → 2) 이름표 읽기 → 3) pcapng 전체를 Packet 목록으로 읽기 → 4) MonitorDecoder 에 하나씩 feed
 *   → 5) 디코더가 레코드를 만들 때마다 콜백이 JSON 한 줄을 출력 → 6) finish() 로 버퍼에 남은 조각까지 흘려보낸다.
 *   --live 를 주면 실시간 모드처럼 SYN 을 못 본 연결은 해석하지 않는다(앱의 실제 동작 재현용).
 *
 * (개발지식을 위한 설명)
 *   MonitorDecoder 는 "레코드가 나오면 이 함수를 불러라" 라는 콜백(sink)을 생성자에서 받는다. 디코더는 출력 방식을
 *   모르고(앱에서는 버스로 publish, 여기서는 stdout 에 출력), 그래서 같은 디코더를 두 곳에서 재사용할 수 있다.
 *   이것이 의존성 주입(DI)의 가장 단순한 형태다.
 *
 * (언어/문법 설명)
 *   try { ... } catch (const std::exception& error) 는 블록 안에서 던져진 표준 예외를 잡는다. const 참조로 받아
 *   복사를 피하고 파생 클래스 정보(what() 문구)를 잃지 않는다(객체 슬라이싱 방지).
 */
int main(int argc, char** argv) {
    std::string path;
    std::string server;
    std::string lookup_path = "gersang_lookup.json";
    bool live = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];  // (언어/문법 설명) char* 를 std::string 으로 바꿔야 == 로 내용 비교가 된다(char* 끼리 == 는 주소 비교).
        if (arg == "--server" && i + 1 < argc) {
            server = argv[++i];  // (언어/문법 설명) ++i 는 먼저 i 를 올리고 그 값을 쓴다: 옵션 바로 다음 인자를 값으로 소비한다.
        } else if (arg == "--lookup" && i + 1 < argc) {
            lookup_path = argv[++i];
        } else if (arg == "--live") {
            live = true;
        } else if (!arg.empty() && arg[0] != '-' && path.empty()) {
            path = arg;  // (앱으로서 설명) '-' 로 시작하지 않는 첫 인자가 캡처 파일 경로다.
        } else {
            return usage();
        }
    }
    if (path.empty()) {
        return usage();
    }
    using namespace pi::interpret::packet;  // (언어/문법 설명) 이 함수 블록 안에서만 네임스페이스 접두어 없이 GameLookup 등을 쓴다(범위를 좁혀 이름 충돌 위험을 줄인다).
    try {
        GameLookup lookup = GameLookup::load(lookup_path);  // (언어/문법 설명) static 멤버 함수 호출: 객체 없이 클래스 이름으로 부르는 생성 함수(팩터리).
        if (lookup.empty()) {
            // (앱으로서 설명) 이름표가 없어도 해석은 계속한다. 맵·아이템 이름 칸만 비고 숫자 값은 그대로 나온다.
            std::cerr << "이름표를 읽지 못해 이름 없이 해석합니다: " << lookup_path << "\n";
        }
        std::vector<Packet> packets = read_pcapng_file(path);  // (개발지식을 위한 설명) 파일 전체를 메모리로 읽는다. 오프라인 도구라 단순함을 택했다.
        std::string source = std::filesystem::path(path).stem().string();  // (언어/문법 설명) stem(): "a/b/cap.pcapng" → "cap". 레코드의 source 칸에 들어간다.
        MonitorDecoder decoder(
            server, source,
            // (언어/문법 설명) [](Record record) {...} 는 람다(이름 없는 함수 객체)다. [] 가 비어 있으므로 바깥 변수를 캡처하지 않는다.
            //   디코더가 레코드를 하나 만들 때마다 이 람다가 불린다.
            [](Record record) {
                // (언어/문법 설명) nlohmann::json::dump(indent=-1 → 한 줄, ' ', ensure_ascii=false → 한글을 \u 이스케이프하지 않음,
                //   error_handler_t::replace → 깨진 UTF-8 바이트를 U+FFFD 로 바꿔 예외 대신 계속 출력).
                std::cout << record_to_json(record).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
                          << '\n';
            },
            lookup, live);
        for (const Packet& packet : packets) {  // (언어/문법 설명) 범위 기반 for + const 참조: 복사 없이 읽기만 한다.
            decoder.feed(packet);
        }
        decoder.finish();  // (앱으로서 설명) 파일이 끝났으니 재조립 버퍼에 남은 바이트를 조각 레코드로 내보낸다.
    } catch (const std::exception& error) {
        std::cerr << "decode_pcap: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
