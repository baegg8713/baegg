/*
 * [파일 개요] src/common/py_json.hpp — Python json.dumps 와 똑같은 모양의 JSON 문자열 만들기
 *
 * (앱으로서 설명)
 *   이 앱은 원래 Python 으로 만들어졌다가 C++ 로 옮겨졌다(legacy/ 가 옛 Python 판). 진단 기록(trace.jsonl 등)과 설정 파일을
 *   예전 파일과 같은 형식으로 써야 기존 분석 스크립트와 diff 비교가 그대로 동작한다. 그래서 구분자 ", " / ": " 를 Python 과 맞춘다.
 *
 * (개발지식을 위한 설명)
 *   - 언어 이전(migration) 시 "바이트 단위 호환" 을 지키면 골든 데이터(Python 이 만든 기대값)로 C++ 결과를 자동 비교할 수 있다.
 *   - 재귀 하강(recursive descent)으로 JSON 트리를 순회하며 문자열을 이어 붙인다.
 *
 * (언어/문법 설명)
 *   - 함수 템플릿 template <class J>: nlohmann::json 과 nlohmann::ordered_json 둘 다 받으려고 타입을 매개변수로 둔다.
 *   - namespace detail: "내부 구현이니 직접 쓰지 마라" 는 관례적 이름.
 *   - 람다 [&]: 바깥 변수(out, indent)를 참조로 캡처한다.
 */
// Python json.dumps 와 같은 모양으로 JSON 을 문자열로 만드는 순수 함수입니다.
// Python 판이 남긴 JSONL(trace.jsonl·frames.jsonl·packets_*.jsonl)·설정 파일과 같은 형식으로 써야
// 기존 분석 스크립트·사람이 diff 로 비교할 때 차이가 줄어서 둡니다(nlohmann 의 dump 는 구분자 뒤 공백이 없다).
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace pi::common {

namespace detail {

// py_dump_to 는 value 를 out 뒤에 Python json.dumps(ensure_ascii=False) 모양으로 덧붙입니다.
// indent<0 이면 한 줄(", "·": " 구분자), 0 이상이면 Python indent=N 과 같은 여러 줄(",\n"·": ")이다.
template <class J>
void py_dump_to(std::string& out, const J& value, int indent, int level) {
    auto newline = [&](int depth) {
        out += '\n';
        out.append(static_cast<std::size_t>(indent * depth), ' ');
    };
    if (value.is_object()) {
        if (value.empty()) {
            out += "{}";
            return;
        }
        out += '{';
        bool first = true;
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!first) out += indent < 0 ? ", " : ",";
            first = false;
            if (indent >= 0) newline(level + 1);
            out += J(it.key()).dump(-1, ' ', false, J::error_handler_t::replace);
            out += ": ";
            py_dump_to(out, it.value(), indent, level + 1);
        }
        if (indent >= 0) newline(level);
        out += '}';
    } else if (value.is_array()) {
        if (value.empty()) {
            out += "[]";
            return;
        }
        out += '[';
        bool first = true;
        for (const auto& item : value) {
            if (!first) out += indent < 0 ? ", " : ",";
                // (언어/문법 설명) newline 은 지역 람다. [&] 로 out·indent 를 참조 캡처해 함수 안의 작은 도우미처럼 쓴다.
            first = false;
            if (indent >= 0) newline(level + 1);
            py_dump_to(out, item, indent, level + 1);
        }
        if (indent >= 0) newline(level);
        out += ']';
    } else {
        // 문자열 escape(\n, \", \u001f …)와 실수 표기(최단 왕복 표기, 1.0)는 Python 과 같다.
        out += value.dump(-1, ' ', false, J::error_handler_t::replace);
    }
}
            // (언어/문법 설명) 반복자 it 로 객체를 돈다. it.key() 는 키 문자열, it.value() 는 값. 범위 for 로는 키를 얻기 불편해 반복자를 쓴다.

}  // namespace detail

// py_dumps 는 value 를 Python json.dumps(value, ensure_ascii=False[, indent=indent]) 와 같은 문자열로 만듭니다.
            // (언어/문법 설명) J(it.key()).dump(...) : 키 문자열을 JSON 문자열로 만들어 따옴표·escape 를 붙인다. error_handler_t::replace 는 깨진 UTF-8 을 대체 문자로 바꿔 예외를 막는다.
// nlohmann 의 기본 dump 와 구분자가 달라, Python 판 파일과 바이트 단위로 비교하려면 이 함수를 쓴다.
// 키 순서는 J 의 순서를 따른다(ordered_json 이면 넣은 순서, json 이면 이름순). NaN·Infinity 는 null 로 쓴다(Python 과 다르다).
            // (개발지식을 위한 설명) 재귀 호출: 값이 객체·배열이면 같은 함수가 한 단계 깊게(level + 1) 다시 처리한다.
template <class J>
std::string py_dumps(const J& value, int indent = -1) {
    std::string out;
    detail::py_dump_to(out, value, indent, 0);
    return out;
}

}  // namespace pi::common
