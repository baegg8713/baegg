/*
 * [파일 개요] cp949.hpp — 게임 문자열(cp949)을 UTF-8 로 바꾸는 함수 선언
 *
 * (앱으로서 설명) 거상은 한국 게임이라 캐릭터 이름·맵 이름·공지·귓속말 같은 문자열을 cp949(=확장 완성형, MS 의 EUC-KR 확장)
 *   바이트로 보낸다. 이 앱의 UI(ImGui)·로그·JSON 은 모두 UTF-8 이므로, decode.cpp 가 이름 칸을 읽을 때마다 여기 함수로 바꾼다.
 *
 * (개발지식을 위한 설명) 문자 인코딩: 같은 글자 '가' 가 cp949 에서는 0xB0 0xA1(2바이트), UTF-8 에서는 0xEA 0xB0 0x80(3바이트)다.
 *   cp949 는 0x80 미만이면 ASCII 한 바이트, 그 이상이면 "첫 바이트(lead) + 둘째 바이트(trail)" 두 바이트가 한 글자다.
 *   strict(엄격) 디코딩은 잘못된 바이트에서 예외를 던지고, replace(관대) 디코딩은 U+FFFD(�)로 바꾸고 계속한다.
 *   실시간 해석은 strict 를 써서 "구조 추정이 틀렸음"을 오류로 드러내고, 오프라인 진단은 replace 를 써서 멈추지 않는다.
 *
 * (언어/문법 설명) 여기에는 선언만 있고 본문은 cp949.cpp 에 있다. 헤더(선언)/소스(정의) 분리는 C++ 의 기본 구조로,
 *   본문이 바뀌어도 이 헤더를 include 한 파일들은 다시 컴파일하지 않아도 된다.
 */
// cp949 바이트열을 UTF-8 로 바꾸는 함수입니다(Python bytes.decode("cp949") 대응).
// 게임 이름·공지가 cp949 이고, 실시간 해석은 깨진 바이트를 오류로 드러내야(strict_text) 해서 Python 과 같은 판정·오류 문구가 필요합니다.
#pragma once

#include <optional>
#include <string>

#include "bytes.hpp"  // (언어/문법 설명) "따옴표" include 는 이 파일과 같은 디렉터리부터 찾는다. <꺾쇠> 는 시스템·표준 헤더 경로에서 찾는다.

namespace pi::interpret::packet {

// cp949_strict 는 raw 전체를 cp949 로 엄격하게 디코딩해 UTF-8 로 돌려줍니다.
// 실패하면 Python UnicodeDecodeError 와 같은 문구의 DecodeError 를 던진다(decode_error 레코드의 error 가 같아야 하므로).
// 예: "'cp949' codec can't decode byte 0x80 in position 0: illegal multibyte sequence".
std::string cp949_strict(ByteView raw);

// cp949_replace 는 깨진 바이트를 U+FFFD 로 바꿔 디코딩합니다(errors="replace").
// 오프라인 해석기 c949 와 0x0645 라벨처럼 실패해도 멈추지 않아야 하는 곳에 씁니다.
std::string cp949_replace(ByteView raw);

// strict_text 는 NUL 앞까지의 바이트를 cp949 로 엄격하게 디코딩합니다(Python strict_text).
// 구조 추정이 틀린 메시지를 대체 문자로 넘기지 않고 해석 오류(DecodeError)로 드러냅니다.
std::string strict_text(ByteView raw);

// c949 는 NUL 앞까지를 관대하게(replace) 디코딩합니다(오프라인 해석기 c949).
// decode_message 가 이름 칸을 읽을 때 한 메시지가 깨져도 멈추지 않게 합니다.
std::string c949(ByteView raw);

}  // namespace pi::interpret::packet
