// 저장 adapter 가 쓰는 파일·시각·해시 도구입니다.
// 원자적 저장과 Python 과 같은 시각 문자열을 한 곳에 두어, 설정·진단·사진 저장이 같은 규칙을 쓰게 합니다.
/*
 * [파일 개요] adapters/storage/file_util.hpp
 *
 * (앱으로서 설명)
 *   저장 adapter(StorageAdapter)와 진단 기록기(TraceWriter)가 공통으로 쓰는 작은 도구 함수 모음.
 *   설정 파일(mapping.json 등) 저장, 진단 trace.jsonl 덧붙이기, 수신 JPEG 의 sha256 계산, 로그 시각 문자열 등.
 *
 * (개발지식을 위한 설명)
 *   - 쓰기 방식 3가지를 구분해 둔다: 원자적 교체(write_atomic, 설정), 덮어쓰기(write_file, JPEG), 덧붙이기(append_file, 로그).
 *     "이 파일이 깨지면 무엇이 문제인가" 에 따라 쓰기 방식을 고르는 것이 파일 I/O 설계의 핵심이다.
 *   - 오류는 C++ 예외(std::runtime_error)로 던진다. 문구는 Python OSError 와 같은 "[Errno N] 설명: '경로'".
 *
 * (언어/문법 설명)
 *   const std::string& 매개변수: 문자열을 복사하지 않고 읽기 전용 참조로 받는 가장 흔한 C++ 관용구.
 */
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
/*
 * (앱으로서 설명) 좌표 보정(mapping.json)·전투 입력(battle_inputs.json)·시퀀스 버튼 등 "깨지면 앱 동작이 바뀌는" 설정에 쓴다.
 * (개발지식을 위한 설명) 원자적 쓰기(atomic write) 패턴:
 *   1) 같은 디렉터리의 임시 파일에 전부 쓴다  2) fsync 로 디스크까지 내린다  3) rename 으로 원래 이름을 덮는다.
 *   POSIX rename 은 같은 파일시스템 안에서 원자적이라, 언제 전원이 꺼져도 "옛 파일" 또는 "새 파일" 둘 중 하나만 남는다.
 *   Pi 는 SD 카드 + 갑작스러운 전원 차단이 흔해 특히 중요하다.
 */
void write_atomic(const std::string& path, const std::string& data);

// write_file 은 파일을 통째로 씁니다(덮어쓰기, 원자적이 아님).
// 진단 JPEG 처럼 한 번 쓰고 다시 쓰지 않는 파일에 쓴다.
void write_file(const std::string& path, const std::string& data);

// append_file 은 파일 끝에 data 를 덧붙입니다.
// trace.jsonl·frames.jsonl 처럼 한 줄씩 늘어나는 기록에 쓴다(Python open('a')).
// (개발지식을 위한 설명) O_APPEND 로 열면 매 write 가 커널 안에서 원자적으로 "현재 끝" 에 붙는다.
void append_file(const std::string& path, const std::string& data);

// make_directories 는 디렉터리를 부모까지 만듭니다(Python mkdir(parents=True, exist_ok=True)).
// 실패 문구를 Python OSError 모양으로 맞추려고 std::filesystem 예외를 감싼다.
void make_directories(const std::string& path);

// sha256_hex 는 바이트열의 SHA-256 을 소문자 16진 문자열로 돌려줍니다(Python hashlib.sha256().hexdigest()).
// 수신 JPEG 를 노트북 쪽 기록과 대조하는 데 쓴다. 외부 암호 라이브러리를 링크하지 않으려고 직접 구현했다.
// (앱으로서 설명) 전투 불가 영상 기록 때 Pi 와 노트북이 같은 프레임을 저장하는데, 해시로 "같은 사진인가" 를 비교한다.
// (개발지식을 위한 설명) 해시 함수: 임의 길이 입력 → 고정 길이(256비트) 지문. 1비트만 달라도 결과가 완전히 달라진다.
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
