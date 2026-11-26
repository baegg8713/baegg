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

}  // namespace detail

// py_dumps 는 value 를 Python json.dumps(value, ensure_ascii=False[, indent=indent]) 와 같은 문자열로 만듭니다.
// nlohmann 의 기본 dump 와 구분자가 달라, Python 판 파일과 바이트 단위로 비교하려면 이 함수를 쓴다.
// 키 순서는 J 의 순서를 따른다(ordered_json 이면 넣은 순서, json 이면 이름순). NaN·Infinity 는 null 로 쓴다(Python 과 다르다).
template <class J>
std::string py_dumps(const J& value, int indent = -1) {
    std::string out;
    detail::py_dump_to(out, value, indent, 0);
    return out;
}

}  // namespace pi::common
