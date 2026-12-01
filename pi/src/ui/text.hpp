/*
 * [파일 개요] ui/text.hpp
 * (앱으로서 설명) 입력칸에 사용자가 적은 문자열을 숫자로 바꾸고, 오류 문구·로그 문구를 옛 Python 판과 '똑같이' 만드는 함수들.
 *   예: 시퀀스 편집기에서 wait 값에 'a' 를 넣으면 오류 창에 "invalid literal for int() with base 10: 'a'" 가 뜬다.
 * (개발지식을 위한 설명) 포팅(Python → C++) 프로젝트에서 '관찰 가능한 동작'을 바꾸지 않으려는 호환 계층이다.
 *   tests/ui/test_text_and_editor.cpp 가 이 규칙을 테스트한다.
 */
// 화면이 쓰는 문자열 도구입니다(Python 의 int()·float()·json.dumps·'%+g' 와 같은 결과를 내는 함수).
// 입력칸 변환과 목록 표시 문구가 Python 판과 같아야 사용자가 보던 그대로 쓰고 읽을 수 있어 한곳에 모읍니다.
#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace pi::ui {

// InputError 는 입력칸 값을 변환하지 못했을 때의 예외입니다.
// 메시지는 Python 예외 문구(예: "invalid literal for int() with base 10: 'a'")와 같게 두어, 오류 창에 보이는 문장이 바뀌지 않게 합니다.
/*
 * (언어/문법 설명) 표준 예외 std::invalid_argument 를 상속한 사용자 예외. ': 부모' 는 public 상속(struct 기본).
 *   'using std::invalid_argument::invalid_argument;' 는 상속 생성자: 부모 생성자(문자열 받는 것)를 그대로 쓰겠다는 선언.
 *   catch (const InputError& e) 로 이것만 골라 잡고 e.what() 으로 문구를 얻는다.
 */
struct InputError : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

// python_strip 은 앞뒤 공백(스페이스·탭·줄바꿈 등 ASCII 공백)을 뗀 문자열입니다.
// Python str.strip() 대신 쓴다. 유니코드 공백(전각 공백 등)은 떼지 않는다는 점이 Python 과 다르다.
std::string python_strip(const std::string& text);

// python_int 는 Python int(text) 처럼 앞뒤 공백·부호·숫자 사이 '_' 를 허용해 정수로 바꿉니다.
// 시퀀스 인자·전투 거리 입력이 Python 판에서 통과하던 값을 그대로 받게 하려고 같은 규칙을 쓴다.
// 실패하면 InputError("invalid literal for int() with base 10: '<원문>'"). int64 를 넘으면 같은 오류로 본다.
std::int64_t python_int(const std::string& text);  // (언어/문법 설명) std::int64_t: 정확히 64비트 부호 있는 정수(<cstdint>).

// python_float 는 Python float(text) 처럼 앞뒤 공백을 허용해 실수로 바꿉니다('nan'·'inf' 포함).
// 우클릭 Y 보정 입력을 Python 판과 같은 규칙으로 읽기 위해서다. 실패하면 InputError("could not convert string to float: '<원문>'").
double python_float(const std::string& text);

// format_g 는 실수를 '%.10g' 로 쓴 문자열입니다(3600 → "3600", 1.5 → "1.5").
// 설정 값을 입력칸에 채울 때 3600.000000 처럼 불필요한 소수점이 보이지 않게 한다.
std::string format_g(double value);

// format_plus_g 는 Python f'{value:+g}' 와 같은 문자열입니다(부호 항상, 유효숫자 6자리).
// 우클릭 Y 보정 저장 로그 문구를 Python 판과 같게 남기기 위해서다.
std::string format_plus_g(double value);

// python_repr_str 은 Python repr(str) 처럼 작은따옴표로 감싼 문자열입니다(작은따옴표가 있고 큰따옴표가 없으면 큰따옴표).
// KeyError·변환 오류 문구가 Python 과 같은 모양이 되게 한다.
std::string python_repr_str(const std::string& text);

// local_clock_text 는 지금 지역 시각의 "HH:MM:SS" 입니다.
// 로그 창 한 줄 앞에 붙는 시각이다(Python time.strftime("%H:%M:%S")). 화면 표시용이라 시계를 직접 읽는다.
std::string local_clock_text();

}  // namespace pi::ui
