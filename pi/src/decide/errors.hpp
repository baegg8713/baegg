// 판단 계층의 사용자 오류 예외입니다.
// Python 판이 ValueError 문구로 UI 오류 창·로그를 띄우던 것을 같은 문구로 옮기려고, 판단 계층 안에서만 쓰는 예외 타입을 둡니다.
// 계층 경계를 넘기지 않는다: DecisionEngine 이 잡아 CommandReply(ok=false) 나 LogLine 으로 바꾼다.
#pragma once

#include <stdexcept>
#include <string>

namespace pi::decide {

// DecisionError 는 Python ValueError 에 해당하는 판단 오류입니다(what() 이 사용자에게 보일 문구).
// 일반 예외와 구분해, 문구를 그대로 보여 줘도 되는 오류만 이 타입으로 던진다.
struct DecisionError : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

}  // namespace pi::decide
