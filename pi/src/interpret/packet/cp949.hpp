// cp949 바이트열을 UTF-8 로 바꾸는 함수입니다(Python bytes.decode("cp949") 대응).
// 게임 이름·공지가 cp949 이고, 실시간 해석은 깨진 바이트를 오류로 드러내야(strict_text) 해서 Python 과 같은 판정·오류 문구가 필요합니다.
#pragma once

#include <optional>
#include <string>

#include "bytes.hpp"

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
