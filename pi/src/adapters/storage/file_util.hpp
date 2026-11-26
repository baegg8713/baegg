// 저장 adapter 가 쓰는 파일·시각·해시 도구입니다.
// 원자적 저장과 Python 과 같은 시각 문자열을 한 곳에 두어, 설정·진단·사진 저장이 같은 규칙을 쓰게 합니다.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pi::adapters::storage_detail {

// read_file 은 파일 전체를 읽습니다. 실패하면 Python OSError 모양의 문구로 runtime_error 를 던집니다.
// 설정이 깨졌을 때 사용자에게 Python 판과 같은 원인 문구를 보이려는 것이다.
std::string read_file(const std::string& path);

// write_atomic 은 path 의 확장자를 .tmp 로 바꾼 임시 파일에 다 쓴 뒤 rename 으로 바꿉니다(Python with_suffix('.tmp') → replace).
// 쓰는 도중 전원이 끊겨도 반쯤 쓴 파일이 남아 다음 기동의 읽기가 실패하지 않게 한다. 부모 디렉터리는 만든다.
void write_atomic(const std::string& path, const std::string& data);

// write_file 은 파일을 통째로 씁니다(덮어쓰기, 원자적이 아님).
// 진단 JPEG 처럼 한 번 쓰고 다시 쓰지 않는 파일에 쓴다.
void write_file(const std::string& path, const std::string& data);

// append_file 은 파일 끝에 data 를 덧붙입니다.
// trace.jsonl·frames.jsonl 처럼 한 줄씩 늘어나는 기록에 쓴다(Python open('a')).
void append_file(const std::string& path, const std::string& data);

// make_directories 는 디렉터리를 부모까지 만듭니다(Python mkdir(parents=True, exist_ok=True)).
// 실패 문구를 Python OSError 모양으로 맞추려고 std::filesystem 예외를 감싼다.
void make_directories(const std::string& path);

// sha256_hex 는 바이트열의 SHA-256 을 소문자 16진 문자열로 돌려줍니다(Python hashlib.sha256().hexdigest()).
// 수신 JPEG 를 노트북 쪽 기록과 대조하는 데 쓴다. 외부 암호 라이브러리를 링크하지 않으려고 직접 구현했다.
std::string sha256_hex(const std::uint8_t* data, std::size_t size);

// iso_local_now 는 지금 로컬 시각의 '%Y-%m-%dT%H:%M:%S.mmm' 입니다(Python datetime.now().isoformat(timespec='milliseconds')).
// trace.jsonl 의 time 필드를 Python 판과 같은 형식으로 쓴다.
std::string iso_local_now();

// stamp_local_now 는 지금 로컬 시각의 '%Y%m%d_%H%M%S_%f' 입니다.
// 진단 폴더 이름을 이름순 = 시간순으로 만들고 연달아 만들어도 겹치지 않게 마이크로초까지 넣는다.
std::string stamp_local_now();

// clock_local_now 는 지금 로컬 시각의 '%H:%M:%S' 입니다(Python time.strftime("%H:%M:%S")).
// application.log 한 줄 앞에 붙인다.
std::string clock_local_now();

// steady_now 는 지금의 steady_clock 초입니다(Python time.monotonic()).
// 진단 기록의 monotonic 값이 다른 계층의 *_mono 와 같은 시계여야 비교할 수 있다.
double steady_now();

}  // namespace pi::adapters::storage_detail
