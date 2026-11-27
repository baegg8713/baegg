/*
 * [파일 개요] ui/sequence_editor_model.cpp
 * (앱으로서 설명) 편집기 입력을 시퀀스 단계 JSON 으로 바꾸는 규칙(make_step)과 목록 조작(select/add/remove/move) 구현.
 *   예: 명령 goto, 인자 "960,540" → {"goto": {"x": 960, "y": 540}} / 명령 wait, 인자 "100" → {"wait": 100}.
 * (개발지식을 위한 설명) 오류 문구까지 옛 Python 편집기와 같게 하려고 python_int 등 호환 함수를 쓴다(text.hpp).
 */
#include "ui/sequence_editor_model.hpp"

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <utility>

#include "common/py_json.hpp"
#include "common/sequence.hpp"
#include "ui/text.hpp"

namespace pi::ui {

namespace {

// next_editor_id 는 편집기 번호를 나눠 주는 카운터입니다.
// 편집 창을 닫고 새로 열어도 번호가 겹치지 않아, 닫힌 창의 늦은 파일 결과가 새 창에 들어가지 않는다.
// (언어/문법 설명) std::atomic: 여러 스레드가 동시에 ++ 해도 값이 깨지지 않는 원자적 변수. 전역이라 프로그램 전체에서 번호가 겹치지 않는다.
std::atomic<std::uint64_t> next_editor_id{1};

// split_comma 는 Python str.split(',') 과 같이 쉼표로 나눕니다(빈 조각 포함).
std::vector<std::string> split_comma(const std::string& text) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        std::size_t comma = text.find(',', start);
        if (comma == std::string::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, comma - start));
        start = comma + 1;
    }
}

}  // namespace

void default_sequence_check(const nlohmann::json& steps) {
    common::validate_sequence(steps, common::kDesktopWidth, common::kDesktopHeight);
}

/*
 * (앱으로서 설명) 명령별 인자 해석: goto 는 "x,y" 또는 이름(inward), wait/click/mousedown/mouseup 은 정수(click 1=오른쪽, 2=왼쪽),
 *   keyboard_string 은 글자 입력 객체(간격 80ms, 배열 us/ko_2set), release 는 null(모두 떼기), 나머지(keyboard 등)는 키 이름 문자열.
 * (언어/문법 설명) std::find(시작, 끝, 값) 은 범위에서 값을 찾아 반복자를 돌려준다. 끝(end())과 같으면 못 찾은 것.
 *   'value = nullptr;' 은 nlohmann::json 에서 JSON null 을 뜻한다.
 */
nlohmann::json make_step(const std::string& command, const std::string& argument, const std::string& layout,
                         const std::vector<std::string>& named_points) {
    nlohmann::json value;
    bool named = std::find(named_points.begin(), named_points.end(), argument) != named_points.end();
    if (command == "goto" && !named) {
        // Python: x,y = map(int, arg.split(',')) — 조각 수가 2가 아니면 unpack 오류.
        // map 은 게으르게 변환하므로 앞 조각의 int 변환 오류가 개수(unpack) 오류보다 먼저 난다.
        auto parts = split_comma(argument);
        std::int64_t x = python_int(parts[0]);
        if (parts.size() < 2) throw InputError("not enough values to unpack (expected 2, got 1)");
        std::int64_t y = python_int(parts[1]);
        if (parts.size() > 2) {
            python_int(parts[2]);
            throw InputError("too many values to unpack (expected 2)");
        }
        value = {{"x", x}, {"y", y}};
    } else if (command == "wait" || command == "click" || command == "mousedown" || command == "mouseup") {
        value = python_int(argument);
    } else if (command == "keyboard_string") {
        value = {{"text", argument}, {"interval_ms", kKeyboardStringIntervalMs}, {"layout", layout}};
    } else if (command == "release") {
        value = nullptr;
    } else {
        value = argument;
    }
    return nlohmann::json{{command, value}};
}

// (언어/문법 설명) next_editor_id++ 는 후위 증가: 현재 값을 쓰고 1 올린다(원자적). 'check ? a : b' 에서 std::function 은 bool 로 비었는지 판정된다.
SequenceEditorModel::SequenceEditorModel(SequenceCheck check, std::vector<std::string> named_points)
    : id_(next_editor_id++),
      check_(check ? std::move(check) : SequenceCheck(default_sequence_check)),
      named_points_(std::move(named_points)) {}

std::string SequenceEditorModel::goto_help() const {
    std::string help = "x,y";
    if (!named_points_.empty()) {
        help += " 또는 ";
        for (std::size_t i = 0; i < named_points_.size(); i++) {
            if (i) help += ", ";
            help += named_points_[i];
        }
    }
    return help;
}

std::string SequenceEditorModel::help_text() const {
    return "goto: " + goto_help() +
           " | wait: ms | click: 1 우 / 2 좌 | keyboard: 키 이름\n"
           "동작 사이 wait를 넣으세요. 유지 시간은 keydown → wait → keyup으로 지정합니다.";
}

std::vector<std::string> SequenceEditorModel::lines() const {
    std::vector<std::string> out;
    int index = 1;
    for (const auto& step : steps_) out.push_back(std::to_string(index++) + ". " + common::py_dumps(step));
    return out;
}

// (언어/문법 설명) step.begin() 은 JSON 객체의 첫 (키, 값) 반복자. it.key()/it.value() 로 꺼낸다. value.value("layout", 기본값) 은 키가 없으면 기본값.
void SequenceEditorModel::select(int index) {
    if (index < 0 || index >= static_cast<int>(steps_.size())) return;
    selected_ = index;
    const auto& step = steps_[static_cast<std::size_t>(index)];
    // 단계가 {명령: 값} 이 아니면(파일을 손으로 고친 경우) 입력칸을 건드리지 않는다. Python 은 여기서 예외가 났다.
    if (!step.is_object() || step.empty()) return;
    auto it = step.begin();
    std::string name = it.key();
    const auto& value = it.value();
    std::string text;
    if (name == "goto" && value.is_object() && value.contains("x") && value.contains("y")) {
        text = common::py_dumps(value["x"]) + "," + common::py_dumps(value["y"]);
    } else if (name == "keyboard_string" && value.is_object()) {
        layout = value.value("layout", std::string("us"));
        text = value.contains("text") && value["text"].is_string() ? value["text"].get<std::string>()
                                                                  : common::py_dumps(value.value("text", nlohmann::json()));
    } else if (value.is_null()) {
        text = "";
    } else if (value.is_string()) {
        text = value.get<std::string>();
    } else {
        text = common::py_dumps(value);
    }
    command = name;
    argument = text;
}

void SequenceEditorModel::add(bool replace) {
    if (replace && selected_ < 0) return;
    nlohmann::json step = make_step(command, argument, layout, named_points_);
    if (replace) {
        steps_[static_cast<std::size_t>(selected_)] = std::move(step);
    } else {
        steps_.push_back(std::move(step));
        selected_ = -1;
    }
}

void SequenceEditorModel::remove() {
    if (selected_ < 0 || selected_ >= static_cast<int>(steps_.size())) return;
    steps_.erase(steps_.begin() + selected_);
    selected_ = -1;
}

// (언어/문법 설명) std::swap 은 두 값을 맞바꾼다. JSON 원소는 내부적으로 포인터를 바꾸므로 싸다.
void SequenceEditorModel::move(int delta) {
    if (selected_ < 0) return;
    int target = selected_ + delta;
    if (target < 0 || target >= static_cast<int>(steps_.size())) return;
    std::swap(steps_[static_cast<std::size_t>(selected_)], steps_[static_cast<std::size_t>(target)]);
    selected_ = target;
}

// (개발지식을 위한 설명) '검사 통과 시에만 값을 돌려줌'을 한 함수로 묶어, 저장·실행 경로가 검사를 빠뜨릴 수 없게 한다.
const nlohmann::json& SequenceEditorModel::checked() const {
    check_(steps_);
    return steps_;
}

void SequenceEditorModel::replace_steps(const nlohmann::json& steps) {
    check_(steps);
    set_steps(steps);
}

void SequenceEditorModel::set_steps(nlohmann::json steps) {
    steps_ = steps.is_array() ? std::move(steps) : nlohmann::json::array();
    selected_ = -1;
}

}  // namespace pi::ui
