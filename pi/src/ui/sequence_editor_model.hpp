// 시퀀스 편집기의 화면 모델입니다(Python sequence_editor.SequenceEditor 의 ImGui 없는 부분).
// 명령·인자 입력을 시퀀스 단계 JSON 으로 바꾸는 규칙과 목록 조작을 그리기 코드와 떼어, ImGui 없이 테스트하려고 둡니다.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace pi::ui {

// SequenceCheck 는 시퀀스 전체를 검사하는 함수입니다. 통과하지 못하면 예외(std::exception)를 던진다.
// 전투 입력처럼 시퀀스가 더 큰 설정의 일부인 경우 결합 후 검사를 하도록 호출자가 바꿔 끼운다(Python check 인자).
using SequenceCheck = std::function<void(const nlohmann::json&)>;

// default_sequence_check 는 기본 검사(common::validate_sequence, 1920×1080, 동작 사이 wait 필수)입니다.
// Python SequenceEditor 의 기본 check(validate_sequence(steps, 1920, 1080)) 와 같다.
void default_sequence_check(const nlohmann::json& steps);

// kSequenceCommands 는 명령 선택 목록입니다(Python commands 튜플과 같은 순서).
// 이 목록 밖의 명령은 편집기로 만들 수 없게 해 오타를 막는다.
inline constexpr std::array<const char*, 10> kSequenceCommands = {
    "goto", "wait", "click", "keyboard", "keydown", "keyup", "mousedown", "mouseup", "keyboard_string", "release"};

// kKeyboardLayouts 는 keyboard_string 배열 선택 목록입니다(us 또는 두벌식 ko_2set).
inline constexpr std::array<const char*, 2> kKeyboardLayouts = {"us", "ko_2set"};

// kKeyboardStringIntervalMs 는 keyboard_string 의 글자 간격(ms)입니다.
// Python 편집기가 80ms 로 고정해 넣고 화면에서 바꿀 수 없게 했던 값을 그대로 쓴다.
inline constexpr int kKeyboardStringIntervalMs = 80;

// make_step 은 명령 이름과 인자 문자열을 단계 JSON 하나({명령: 값})로 바꿉니다.
// JSON 을 손으로 쓰면 형식 오류가 잦아, 명령별로 알맞은 JSON 값으로 바꿔 준다(Python SequenceEditor.add 의 변환 부분).
// goto 는 "x,y"(named_points 안의 이름이면 문자열 그대로), wait·click·mousedown·mouseup 은 정수,
// keyboard_string 은 {text, interval_ms:80, layout}, release 는 null, 나머지는 문자열. 변환 실패는 InputError.
nlohmann::json make_step(const std::string& command, const std::string& argument, const std::string& layout,
                         const std::vector<std::string>& named_points);

// SequenceEditorModel 은 편집 중인 시퀀스와 입력칸 상태입니다(Python SequenceEditor 의 상태).
// 그리기 코드는 이 값을 보여 주고 버튼마다 메서드를 부르기만 한다. 오류는 예외로 알리고, 오류 창은 호출자가 띄운다.
class SequenceEditorModel {
public:
    // 생성자는 검사 함수와 goto 에 좌표 대신 쓸 수 있는 이름 목록을 받습니다.
    // check 가 비어 있으면 default_sequence_check 를 쓴다. 이름을 쓰면 기본 검사로는 통과하지 않으므로 check 를 함께 준다.
    explicit SequenceEditorModel(SequenceCheck check = {}, std::vector<std::string> named_points = {});

    // id 는 편집기마다 다른 번호입니다.
    // 파일 읽기·쓰기 결과가 버스로 늦게 오므로, 결과가 어느 편집기 것인지 짝짓는 데 쓴다.
    std::uint64_t id() const { return id_; }

    // goto_help 는 도움말 첫 부분('x,y' 또는 'x,y 또는 inward')입니다.
    // 이름 있는 지점을 쓸 수 있는 편집기(전투 시작)에서만 그 이름을 알려 준다.
    std::string goto_help() const;

    // help_text 는 편집기 아래 도움말 두 줄입니다(Python 과 같은 문구).
    // 명령별 인자 형식과 동작 사이 wait 규칙을 편집하는 자리에서 바로 보게 한다.
    std::string help_text() const;

    // lines 는 목록에 보일 줄들("번호. JSON")입니다.
    // 저장될 형태를 그대로 확인하게 Python json.dumps(ensure_ascii=False) 와 같은 모양으로 보인다.
    std::vector<std::string> lines() const;

    // select 는 index 번째 단계를 고르고 그 값을 명령·인자 입력칸에 채웁니다.
    // '선택 수정' 이 고른 단계를 고쳐 쓰는 방식이라 현재 값을 입력 형식(goto 는 "x,y")으로 되돌려 보여 준다.
    void select(int index);

    // add 는 입력칸 값을 단계로 바꿔 끝에 덧붙이거나(replace=false) 선택 단계를 바꿉니다(replace=true).
    // replace 인데 선택이 없으면 아무 일도 없다. 덧붙이면 선택이 풀린다(Python Listbox 를 다시 그리는 것과 같다).
    // 변환 실패는 InputError 로 던지고 steps 는 바뀌지 않는다.
    void add(bool replace = false);

    // remove 는 선택한 단계를 지웁니다. 선택이 없으면 아무 일도 없다(실수로 마지막 단계를 지우지 않게).
    // 지운 뒤에는 선택이 풀린다(Python Listbox 를 다시 그리는 것과 같다).
    void remove();

    // move 는 선택한 단계를 delta(-1 위, +1 아래)만큼 옮기고 옮긴 자리를 다시 고릅니다. 범위 밖이면 무시한다.
    // 선택을 따라 옮겨 연달아 눌러 여러 칸 옮길 수 있게 한다.
    void move(int delta);

    // checked 는 steps 를 검사하고 통과하면 그대로 돌려줍니다. 실패하면 검사 함수의 예외가 그대로 나간다.
    // 저장·실행 전에 같은 검사를 거치게 하는 공용 진입점이다.
    const nlohmann::json& checked() const;

    // replace_steps 는 파일에서 읽은 단계를 검사한 뒤 편집 중인 단계와 바꿉니다.
    // 검사를 먼저 해, 잘못된 파일을 열어도 지금 편집 중인 단계가 사라지지 않게 한다. 실패하면 예외.
    void replace_steps(const nlohmann::json& steps);

    // set_steps 는 검사 없이 단계를 바꿉니다(편집 창을 열 때 저장된 값을 채우는 용도). 선택은 풀린다.
    // 저장된 값은 이미 검사를 거쳤고, 열 때 실패하면 사용자가 고칠 기회도 없어서 검사하지 않는다.
    void set_steps(nlohmann::json steps);

    // steps·selected·named_points 는 편집 중인 단계, 고른 줄 번호(-1 이면 없음), goto 이름 목록입니다.
    // 단계는 메서드로만 바꾸게 해 선택 번호가 단계 수와 어긋나지 않게 한다.
    const nlohmann::json& steps() const { return steps_; }
    int selected() const { return selected_; }
    const std::vector<std::string>& named_points() const { return named_points_; }

    // command·argument·layout·path 는 입력칸입니다(그리기 코드가 직접 읽고 쓴다).
    // ImGui 입력 위젯이 문자열을 바로 고치므로 공개 필드로 둔다.
    std::string command = "goto";
    std::string argument = "960,540";   // 1920×1080 화면의 가운데
    std::string layout = "us";
    std::string path;                   // 열기·저장 경로(파일 대화상자 대신)

private:
    std::uint64_t id_;
    SequenceCheck check_;
    std::vector<std::string> named_points_;
    nlohmann::json steps_ = nlohmann::json::array();
    int selected_ = -1;
};

}  // namespace pi::ui
