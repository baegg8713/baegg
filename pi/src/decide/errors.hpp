/*
 * [파일 개요] src/decide/errors.hpp
 * (앱으로서 설명) 이 파일은 판단(decide) 계층이 "사용자에게 그대로 보여 줄 오류"를 표현하는 예외 하나만 정의한다.
 *   예: 자동 우클릭이 켜져 있는데 수동 시퀀스를 누르면 "자동 우클릭을 먼저 끄세요." 가 UI 오류 창에 뜬다.
 *   DecisionEngine 이 이 예외를 잡아 CommandReply(ok=false, 문구) 또는 LogLine 으로 바꿔 UI 에 보낸다.
 * (개발지식을 위한 설명) "사용자 오류"와 "버그/시스템 오류"를 타입으로 구분하는 패턴이다.
 *   DecisionError 면 what() 문구를 안심하고 화면에 보이고, 그 밖의 std::exception 은 내부 오류로 로그만 남긴다.
 *   예외가 계층 경계(버스)를 넘지 않게 하는 것도 설계 규칙이다(ARCHITECTURE.md §3).
 */
// 판단 계층의 사용자 오류 예외입니다.
// Python 판이 ValueError 문구로 UI 오류 창·로그를 띄우던 것을 같은 문구로 옮기려고, 판단 계층 안에서만 쓰는 예외 타입을 둡니다.
// 계층 경계를 넘기지 않는다: DecisionEngine 이 잡아 CommandReply(ok=false) 나 LogLine 으로 바꾼다.
#pragma once  // (언어/문법 설명) #pragma once: 같은 헤더가 한 번역 단위에 두 번 포함돼도 한 번만 읽게 하는 비표준이지만 널리 지원되는 include guard.

#include <stdexcept>
#include <string>

namespace pi::decide {  // (언어/문법 설명) C++17 중첩 네임스페이스 문법. namespace pi { namespace decide { ... } } 와 같다.

// DecisionError 는 Python ValueError 에 해당하는 판단 오류입니다(what() 이 사용자에게 보일 문구).
// 일반 예외와 구분해, 문구를 그대로 보여 줘도 되는 오류만 이 타입으로 던진다.
/*
 * (언어/문법 설명) struct 는 기본 접근 지정이 public 인 class 다. 여기서는 std::invalid_argument 를 public 상속한다.
 *   std::invalid_argument 는 std::logic_error 의 자식이라, catch (const std::exception&) 로도 잡힌다.
 */
struct DecisionError : std::invalid_argument {
    using std::invalid_argument::invalid_argument;  // (언어/문법 설명) 상속 생성자(inheriting constructor): 부모의 생성자(const std::string&, const char*)를 그대로 쓰게 한다.
};

}  // namespace pi::decide
