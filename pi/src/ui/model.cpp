/*
 * [파일 개요] ui/model.cpp
 * (앱으로서 설명) UiModel 구현. 크게 네 덩어리:
 *   1) 받은 메시지 반영(apply): 엔진이 보낸 화면 요약·로그·명령 응답·미리보기·HID 상태·설정을 표시 값에 반영.
 *   2) 버튼 동작: 탭별 버튼이 명령 메시지(StartCapture, StartHunting, Corner*, SaveBattleInputs, RunSequence ...)를 버스로 보낸다.
 *   3) 편집 창 세션: 시퀀스 버튼 편집·전투 시퀀스 편집 창의 열기/저장/닫기.
 *   4) 표시 문구(*_text): 상단 상태 줄, 캡처·BLE 상태 문구 등.
 * (개발지식을 위한 설명) 비동기 명령의 기본 흐름(send):
 *   버튼 → request_id 발급 → pending_ 에 {오류 제목, 성공 콜백} 기억 → publish → (엔진 스레드에서 처리 계층이 실행)
 *   → CommandReply{request_id, ok, error, message} → Inbox → apply(CommandReply) → 짝을 찾아 오류 창 또는 콜백.
 *   UI 는 '보냈다'와 '성공했다'를 구분해, 성공 답을 받은 뒤에만 화면 목록을 바꾸거나 안내 로그를 남긴다.
 */
#include "ui/model.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "common/battle_color.hpp"
#include "common/py_json.hpp"
#include "common/sequence.hpp"
#include "ui/battle_inputs_check.hpp"
#include "ui/text.hpp"

namespace pi::ui {

namespace {

using Json = nlohmann::json;

// kRequestIdBase 는 UI 가 붙이는 request_id 의 시작값입니다.
// 다른 부품이 같은 CommandReply 로 자기 명령의 답을 받더라도 번호가 겹쳐 UI 가 남의 답을 제 것으로 오인하지 않게 큰 값에서 시작한다.
// (언어/문법 설명) 0x...ULL 은 16진수 unsigned long long 리터럴. 0x55='U', 0x49='I' 라서 디버깅 때 UI 가 보낸 id 임을 알아보기 쉽다.
constexpr std::uint64_t kRequestIdBase = 0x5549000000000000ULL;   // 'UI'

// python_bool 은 Python str(bool) 문구('True'·'False')입니다(BLE 상태 줄이 Python 과 같게).
const char* python_bool(bool value) {
    return value ? "True" : "False";
}

// python_float_text 는 Python str(float) 과 비슷한 문구입니다(정수 값이면 '-80.0').
// 우클릭 Y 보정 입력칸 초기값이 Python 판처럼 보이게 한다.
// (언어/문법 설명) "%.*g" 의 * 는 정밀도를 인자(precision)로 받는다는 printf 문법. strtod 로 되읽어 같은 값이 되는 가장 짧은 표현을 찾는다(왕복 정밀도).
std::string python_float_text(double value) {
    if (std::isfinite(value) && value == std::floor(value) && std::fabs(value) < 1e16) {
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%.1f", value);
        return buffer;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.17g", value);
    // 짧은 표현이 같은 값을 나타내면 짧은 쪽을 쓴다(Python repr 은 가장 짧은 왕복 표현).
    for (int precision = 1; precision <= 17; precision++) {
        char shorter[64];
        std::snprintf(shorter, sizeof(shorter), "%.*g", precision, value);
        if (std::strtod(shorter, nullptr) == value) return shorter;
    }
    return buffer;
}

// to_int 는 입력칸 정수를 int 범위로 읽습니다(넘치면 Python int 변환 실패와 같은 문구).
// (언어/문법 설명) std::numeric_limits<int>::min()/max(): 타입의 표현 범위. int64 로 읽은 뒤 int 로 좁히기 전에 범위를 확인한다.
int to_int(const std::string& text) {
    std::int64_t value = python_int(text);
    if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max())
        throw InputError("invalid literal for int() with base 10: " + python_repr_str(text));
    return static_cast<int>(value);
}

}  // namespace

// (앱으로서 설명) 자유 편집기의 경로 입력칸을 pi/ 폴더로 시작하게 한다(예: "/home/pi/pi/" 뒤에 파일 이름만 적으면 된다).
UiModel::UiModel(bus::Bus& bus, std::string sequence_dir_value, ClockText clock)
    : sequence_dir(std::move(sequence_dir_value)), bus_(bus), clock_(clock ? std::move(clock) : ClockText(local_clock_text)) {
    std::string base = sequence_dir;
    if (!base.empty() && base.back() != '/') base += '/';
    free_editor.path = base;
}

// ---------------------------------------------------------------- 공통 도구

std::uint64_t UiModel::next_request_id() {
    return kRequestIdBase + next_request_++;
}

// (개발지식을 위한 설명) 답이 영영 오지 않는 명령(처리 계층이 없는 조립)도 있으므로 상한을 넘으면 가장 오래된 id(map 의 begin)를 버린다. 메모리 누수 방지.
void UiModel::remember(std::map<std::uint64_t, Pending>::value_type entry) {
    pending_.insert(std::move(entry));
    while (pending_.size() > kPendingLimit) pending_.erase(pending_.begin());
}

/*
 * (앱으로서 설명) 버튼 메서드 대부분이 이 send 하나로 명령을 보낸다. error_title 은 실패 시 오류 창 제목, on_ok 는 성공 시 할 일(안내 로그 등).
 * (언어/문법 설명) 'message.request_id = id;' 는 M 이 request_id 필드를 가져야 컴파일된다(템플릿의 덕 타이핑 — 필요한 멤버만 있으면 된다).
 *   remember({id, Pending{...}}) 의 중괄호는 map 의 value_type(pair)을 바로 만드는 목록 초기화.
 *   std::move 로 문자열·함수 객체·메시지를 복사 없이 넘긴다.
 */
template <class M>
std::uint64_t UiModel::send(M message, std::string error_title, std::function<void(const msg::CommandReply&)> on_ok) {
    std::uint64_t id = next_request_id();
    message.request_id = id;
    remember({id, Pending{std::move(error_title), std::move(on_ok)}});
    bus_.publish(std::move(message));
    return id;
}

void UiModel::log(const std::string& text) {
    bus_.publish(msg::LogLine{text, "ui"});
}

void UiModel::popup(std::string title, std::string text, bool error) {
    popups.push_back(Popup{std::move(title), std::move(text), error});
}

/*
 * (개발지식을 위한 설명) 입력 검증 실패를 예외로 던지고 한곳에서 잡아 '오류' 창 + 로그로 바꾸는 헬퍼. 버튼마다 try/catch 를 반복하지 않는다.
 * (언어/문법 설명) 'guarded([&] { ... });' 처럼 람다를 넘긴다. [&] 는 바깥 변수 모두를 참조로 캡처. error.what() 은 예외 문구.
 */
void UiModel::guarded(const std::function<void()>& action) {
    try {
        action();
    } catch (const std::exception& error) {
        log(error.what());
        popup("오류", error.what());
    }
}

// (언어/문법 설명) std::filesystem::path 의 operator/ 는 경로 이어 붙이기(구분자 자동), += 는 문자열 덧붙이기(확장자).
std::string UiModel::resolve_path(const std::string& input) const {
    std::string trimmed = python_strip(input);
    if (trimmed.empty()) return "";
    std::filesystem::path path(trimmed);
    if (path.is_relative() && !sequence_dir.empty()) path = std::filesystem::path(sequence_dir) / path;
    // 폴더만 적혀 있으면(끝이 '/') 고를 파일이 없는 것으로 본다(대화상자 취소와 같다).
    if (!path.has_filename()) return "";
    if (!path.has_extension()) path += ".json";
    return path.string();
}

// (언어/문법 설명) 원시 포인터 반환: 소유권 없이 '있으면 가리키고 없으면 nullptr' 을 표현한다. button_session-> 는 optional 안의 값에 접근.
SequenceEditorModel* UiModel::find_editor(std::uint64_t id) {
    if (free_editor.id() == id) return &free_editor;
    if (button_session && button_session->editor.id() == id) return &button_session->editor;
    if (battle_session && battle_session->editor.id() == id) return &battle_session->editor;
    if (input_session && input_session->editor.id() == id) return &input_session->editor;
    return nullptr;
}

// ---------------------------------------------------------------- 받은 메시지

/*
 * (언어/문법 설명) std::visit(함수, variant): variant 에 실제로 든 타입으로 함수를 부른다.
 *   람다 인자 'const auto& message' 는 제네릭 람다(C++14): 각 타입마다 따로 인스턴스화되고, 안의 apply(message) 는
 *   오버로드 해석으로 해당 타입의 apply 를 고른다. variant 에 타입을 추가했는데 apply 가 없으면 컴파일 오류가 나서 누락을 막는다.
 */
void UiModel::apply(const InboxItem& item) {
    std::visit([this](const auto& message) { apply(message); }, item);
}

/*
 * (앱으로서 설명) 판단 계층이 10Hz 로 보내는 화면 요약을 받아 둔다. 상단 안내 문구(reason_text) 우선순위:
 *   거절 14 로 자동 입력이 멈춤(서버가 전투를 거절 — 사용자가 직접 확인해야 함) > 자동 사냥 사유.
 *   선택해 둔 객체·보정 기록이 새 목록에 없으면 선택을 푼다(사라진 대상으로 미리보기하지 않게).
 * (언어/문법 설명) std::any_of(시작, 끝, 조건): 하나라도 조건을 만족하면 true. 조건은 [&] 캡처 람다.
 */
void UiModel::apply(const msg::UiView& next) {
    bool first = !has_view;
    view = next;
    has_view = true;
    if (first || !offset_initialized) {
        offset_text = python_float_text(view.click_offset);
        offset_initialized = true;
    }
    if (feed_text.empty()) feed_text = view.feed_status;
    // 단계가 바뀔 때의 '캐릭터 상태 →' 로그(Python refresh)는 판단 계층이 Tick 마다 확인해 남긴다(화면 없이 돌 때도 남게).
    // 여기서도 남기면 같은 줄이 두 번 쌓인다.
    // 안내 문구: 거절 14 정지가 가장 우선, 그다음 자동 사냥 사유. 자동 사냥이 스스로 꺼질 때의 사유도 한 번 보여 준다.
    if (view.rejection_paused) {
        reason_text = "전투 거절 14 · 게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.";
    } else if (view.hunting || (last_hunting_ && !view.hunting && !view.hunting_reason.empty())) {
        reason_text = view.hunting_reason;
    }
    last_hunting_ = view.hunting;
    if (selected_entity) {
        bool found = std::any_of(view.entities.begin(), view.entities.end(),
                                 [&](const msg::EntityRow& row) { return row.id == *selected_entity; });
        if (!found) selected_entity.reset();
    }
    if (selected_corner_record >= static_cast<int>(view.corner_records.size())) selected_corner_record = -1;
}

// (앱으로서 설명) 모든 계층의 로그가 아래 로그 창에 'HH:MM:SS 문구'로 쌓인다. 600줄을 넘으면 앞 99줄을 지운다. log_serial 은 자동 스크롤 판단용.
void UiModel::apply(const msg::LogLine& line) {
    log_lines.push_back(clock_() + " " + line.text);
    if (log_lines.size() > kLogLimit) log_lines.erase(log_lines.begin(), log_lines.begin() + kLogTrim);
    log_serial++;
}

// (앱으로서 설명) 캡처 adapter 가 libpcap 으로 찾은 네트워크 인터페이스 목록. 노트북과 연결된 유선(eth0)을 기본 선택한다.
void UiModel::apply(const msg::InterfacesListed& listed) {
    if (!listed.error.empty()) log("어댑터 목록 오류 · " + listed.error);
    interfaces.clear();
    for (std::size_t i = 0; i < listed.names.size(); i++) {
        std::string label = listed.names[i];
        if (i < listed.descriptions.size() && !listed.descriptions[i].empty()) label += " (" + listed.descriptions[i] + ")";
        interfaces.push_back(InterfaceChoice{listed.names[i], label});
    }
    // 선택이 없거나 목록에 없으면 노트북 연결용 eth0 을 우선 고른다.
    bool present = std::any_of(interfaces.begin(), interfaces.end(),
                               [&](const InterfaceChoice& choice) { return choice.name == selected_interface; });
    if (!interfaces.empty() && !present) {
        auto eth0 = std::find_if(interfaces.begin(), interfaces.end(), [](const InterfaceChoice& choice) {  // (언어/문법 설명) find_if: 조건을 처음 만족하는 원소의 반복자(없으면 end()).
            return choice.label.find("eth0") != std::string::npos;
        });
        selected_interface = eth0 != interfaces.end() ? eth0->name : interfaces.front().name;
    }
}

/*
 * (개발지식을 위한 설명) 요청-응답 짝짓기의 받는 쪽. request_id 로 pending_ 에서 찾아 지운 뒤 처리한다.
 *   모르는 id(다른 부품의 명령이거나 상한으로 잊은 것)는 무시한다. 콜백을 부르기 전에 pending_ 에서 먼저 지우는 이유는,
 *   콜백 안에서 다시 send 해 pending_ 이 바뀌어도 반복자가 무효화되지 않게 하기 위해서다.
 */
void UiModel::apply(const msg::CommandReply& reply) {
    auto it = pending_.find(reply.request_id);
    if (it == pending_.end()) return;
    Pending pending = std::move(it->second);
    pending_.erase(it);
    if (!reply.ok) {
        log(reply.error);
        popup(pending.error_title, reply.error);
        return;
    }
    if (!reply.message.empty()) log(reply.message);
    if (pending.on_ok) pending.on_ok(reply);
}

void UiModel::apply(const msg::FeedStatus& feed) {
    feed_text = feed.text;
}

void UiModel::apply(const msg::HidStatus& status) {
    hid_status = status;
}

void UiModel::apply(const msg::BattleInputsView& next) {
    battle_data = next.data;
    refresh_battle_fields();
}

// (앱으로서 설명) 판단 계층이 보낸 패턴별 이동 시간 표. 로드·학습·저장 때 오며, 고른 칸의 입력칸도 새 값으로 다시 채운다.
void UiModel::apply(const msg::CameraProfilesView& next) {
    camera_profiles = next.data.is_object() ? next.data : Json{{"profiles", Json::array()}};
    load_profile_fields();
}

// (앱으로서 설명) 판단 계층이 보낸 재접속 설정. 로드·저장 때만 오므로 입력칸을 받은 값으로 다시 채운다.
void UiModel::apply(const msg::ReconnectSettingsView& next) {
    try {
        auto settings = common::ReconnectSettings::from_json(next.settings);
        reconnect_enabled = settings.enabled;
        reconnect_interval_text = format_g(settings.interval_seconds);
        reconnect_sequence_1 = settings.sequence_1;
        reconnect_sequence_2 = settings.sequence_2;
        reconnect_command_text.clear();
        for (const auto& part : settings.command) reconnect_command_text += part + "\n";
        reconnect_photo_delay_text = format_g(settings.photo_delay_seconds);
        reconnect_login_delay_text = format_g(settings.login_delay_seconds);
        reconnect_settings = std::move(settings);
    } catch (const std::exception& error) {
        log(std::string("재접속 설정 표시 실패 · ") + error.what());
    }
}

// (앱으로서 설명) 판단 계층이 보낸 입력 설정. 포만감.json 이 밖에서 바뀌어도 다시 오므로, 화면에서 고치던 우선순위가 있으면 덮어쓰지 않는다.
void UiModel::apply(const msg::InputSettingsView& next) {
    try {
        auto settings = common::InputSettings::from_json(next.settings);
        const bool edited = input_settings && input_priority_edits != input_settings->priorities;
        if (!edited) input_priority_edits = settings.priorities;
        input_settings = std::move(settings);
    } catch (const std::exception& error) {
        log(std::string("입력 설정 표시 실패 · ") + error.what());
    }
    input_satiety = next.satiety;
    input_reconnect_paths = next.reconnect_paths;
}

/*
 * (앱으로서 설명) 저장 adapter 가 ~/.config/pi-packet/sequence_buttons.json 을 읽어 보낸 시퀀스 버튼 목록.
 *   파일 없음 → 빈 목록, 형식 오류 → 목록을 비우고 오류 표시(이때는 '버튼 추가'를 막아 원본 파일을 덮어쓰지 않게 함).
 * (개발지식을 위한 설명) 전부 검사한 뒤에만 buttons 를 교체한다(all-or-nothing). 임시 vector 에 모으고 성공하면 move 로 바꾼다.
 */
void UiModel::apply(const msg::ConfigLoaded& loaded) {
    if (loaded.name == msg::ConfigName::SequenceButtons) apply_buttons(loaded);
    if (loaded.name == msg::ConfigName::MobileSlots) apply_mobile_slots(loaded);
    // 배정 파일이 없을 때의 기본 배정(앞 5개)은 버튼 목록에 따라 바뀌므로 둘 중 무엇이 와도 맞춘다.
    sync_mobile_slot_edits();
}

void UiModel::apply_buttons(const msg::ConfigLoaded& loaded) {
    buttons_loaded = true;
    if (!loaded.error.empty()) {
        buttons_load_error = true;
        buttons_error = loaded.error;
        buttons.clear();
        return;
    }
    if (!loaded.exists) {
        buttons_load_error = false;
        buttons_error.clear();
        buttons.clear();
        return;
    }
    // 하나라도 틀리면 전체를 거절한다(일부만 보이면 저장 때 나머지가 사라진다).
    try {
        buttons = common::parse_sequence_buttons(loaded.data);
        buttons_load_error = false;
        buttons_error.clear();
    } catch (const std::exception& error) {
        buttons_load_error = true;
        buttons_error = error.what();
        buttons.clear();
    }
}

// (앱으로서 설명) mobile_slots.json(휴대폰 1~5번 배정). 파일이 없으면 nullopt 로 두어 버튼 목록 앞 5개가 올라간다.
//   읽기에 실패하면 휴대폰 패널도 같은 이유로 빈 칸을 보이므로, 휴대폰 탭에 오류를 보이고 다시 저장해 고치게 한다.
void UiModel::apply_mobile_slots(const msg::ConfigLoaded& loaded) {
    mobile_slots_loaded = true;
    mobile_slots_error = loaded.error;
    if (!loaded.error.empty() || !loaded.exists) {
        mobile_slots.reset();
        return;
    }
    try {
        mobile_slots = common::MobileSlots::from_json(loaded.data);
    } catch (const std::exception& error) {
        mobile_slots.reset();
        mobile_slots_error = error.what();
    }
}

// (앱으로서 설명) 편집기의 '열기' 결과. 요청 때 기억한 편집기 id 로 대상 편집기를 찾고, 그 사이 창이 닫혔으면 버린다.
void UiModel::apply(const msg::JsonFileRead& read) {
    auto it = pending_files_.find(read.request_id);
    if (it == pending_files_.end()) return;
    std::uint64_t editor_id = it->second.editor_id;
    pending_files_.erase(it);
    SequenceEditorModel* editor = find_editor(editor_id);
    if (!editor) return;
    if (!read.ok) {
        popup("읽기 오류", read.error);
        return;
    }
    try {
        editor->replace_steps(read.data);
    } catch (const std::exception& error) {
        popup("읽기 오류", error.what());
    }
}

void UiModel::apply(const msg::JsonFileWritten& written) {
    auto it = pending_files_.find(written.request_id);
    if (it == pending_files_.end()) return;
    const std::uint64_t editor_id = it->second.editor_id;
    pending_files_.erase(it);
    if (!written.ok) {
        popup("저장 오류", written.error);
        return;
    }
    // 입력 설정 탭에서 연 재접속 시퀀스 파일이면 저장이 확인된 뒤 편집 창을 닫는다(재접속은 실행할 때 파일을 다시 읽는다).
    if (input_session && input_session->editor.id() == editor_id) {
        log("입력 시퀀스 저장 · " + input_session->title);
        input_session.reset();
    }
}

// (개발지식을 위한 설명) 파일 저장 성공이 확인된 뒤에만 화면 목록을 바꾸는 '확인 후 반영'. 실패하면 편집 창이 열린 채 남아 다시 시도할 수 있다.
void UiModel::apply(const msg::ConfigSaved& saved) {
    if (saved.request_id == 0) return;
    if (saved.name == msg::ConfigName::MobileSlots) {
        if (saved.request_id != mobile_slots_save_request) return;
        mobile_slots_save_request = 0;
        if (!saved.ok) {
            popup("휴대폰 버튼 저장 오류", saved.error);
            return;
        }
        // 화면 배정은 저장 adapter 가 이어서 보내는 ConfigLoaded 로 바뀐다. 여기서는 '고치는 중' 만 끝낸다.
        mobile_slots_dirty = false;
        log("휴대폰 버튼 배정 저장");
        return;
    }
    if (saved.name != msg::ConfigName::SequenceButtons) return;
    if (!button_session || button_session->save_request != saved.request_id) return;
    if (!saved.ok) {
        button_session->save_request = 0;
        popup("버튼 저장 오류", saved.error);
        return;
    }
    // 파일 저장이 성공한 뒤에만 화면 목록을 바꾼다.
    buttons = std::move(button_session->pending_items);
    const std::string old_name = button_session->renamed_from;
    const std::string new_name = buttons[static_cast<std::size_t>(button_session->index)].name;
    button_session.reset();
    // 휴대폰 배정은 이름으로 버튼을 가리킨다. 이름을 바꾼 버튼이 배정돼 있으면 배정도 새 이름으로 옮겨 저장한다.
    if (old_name.empty() || !mobile_slots) return;
    common::MobileSlots moved = *mobile_slots;
    bool changed = false;
    for (auto& name : moved.names) {
        if (name != old_name) continue;
        name = new_name;
        changed = true;
    }
    if (!changed) return;
    for (auto& name : mobile_slot_edits.names)
        if (name == old_name) name = new_name;
    msg::SaveConfig command{msg::ConfigName::MobileSlots, moved.to_json(), next_request_id()};
    mobile_slots_save_request = command.request_id;
    bus_.publish(std::move(command));
}

void UiModel::apply(const msg::MobilePanelStatus& status) {
    mobile_status = status;
}

void UiModel::apply(const msg::Shutdown&) {  // (언어/문법 설명) 쓰지 않는 인자는 이름을 생략해 unused 경고를 피한다.
    shutdown_received_ = true;
}

// ---------------------------------------------------------------- 시작·종료

void UiModel::start() {
    list_interfaces();
}

// (앱으로서 설명) 창 닫기 → Shutdown 메시지 → 엔진·adapter 들이 키 해제·캡처 중지·로그 저장 후 종료(ARCHITECTURE §7.4).
void UiModel::request_close() {
    if (close_requested_) return;
    close_requested_ = true;
    bus_.publish(msg::Shutdown{});
}

// ---------------------------------------------------------------- 상단

// (앱으로서 설명) 켜기 시 '최소 포만감' 입력칸 값을 정수로 읽어 함께 보낸다. 캡처·BLE·보정이 준비되지 않았으면 판단 계층이 실패 답을 보내 오류 창이 뜬다.
void UiModel::toggle_hunt() {
    if (has_view && view.hunting) {
        stop_inputs();
        return;
    }
    guarded([&] {
        msg::StartHunting command;
        command.min_satiety = to_int(satiety_text);
        send(command, "오류", [this](const msg::CommandReply&) { log("자동 우클릭 켜짐 · 전투 종료 후에도 유지"); });
    });
}

void UiModel::toggle_shuffle() { bus_.publish(msg::ToggleShuffle{}); }

void UiModel::test_rejection14() { send(msg::TestRejection14{}); }

void UiModel::stop_inputs() {
    send(msg::StopInputs{});
    reason_text = "입력 중단";
}

// ---------------------------------------------------------------- 연결 탭

void UiModel::list_interfaces() {
    send(msg::ListInterfaces{});
}

// (앱으로서 설명) 선택한 인터페이스에서 게임 패킷(TCP 8000/4011) 캡처를 시작한다. 게임에 이미 접속해 있으면 연결 시작(SYN)을 못 봐서 재접속이 필요하다.
void UiModel::start_capture() {
    guarded([&] {
        if (selected_interface.empty()) throw std::invalid_argument("어댑터를 선택하세요.");
        msg::StartCapture command;
        command.interface_name = selected_interface;
        send(command, "오류", [this](const msg::CommandReply&) {
            log("실시간 캡처 시작. 이미 접속 중이면 재접속하여 TCP 시작과 캐릭터 상태를 수집하세요.");
        });
    });
}

void UiModel::stop_capture() {
    // 캡처가 멈추면 상태가 더 갱신되지 않아 자동 입력이 낡은 좌표를 쓰게 되므로 보정 기록·입력부터 멈춘다(Python 과 같은 순서).
    corner_cancel();
    stop_inputs();
    send(msg::StopCapture{});
}

void UiModel::save_recent_packets() {
    send(msg::SaveRecentPackets{});
}

// (앱으로서 설명) Pi 를 블루투스 키보드+마우스(BLE HID, 이름 Pi5-ABS-HID)로 광고·등록한다. 노트북이 이 장치를 페어링하면 Pi 가 입력을 보낼 수 있다. 답이 없는 명령이라 send 대신 publish.
void UiModel::ble_start() {
    bus_.publish(msg::HidControl{msg::HidControl::Action::Start});
}

void UiModel::ble_disconnect() {
    stop_inputs();
    bus_.publish(msg::HidControl{msg::HidControl::Action::Stop});
}

// (앱으로서 설명) 화면 중앙으로 커서만 옮기는 한 단계 시퀀스를 실행해 BLE 절대좌표 마우스가 동작하는지 확인한다.
void UiModel::test_mouse() {
    msg::RunSequence command;
    command.steps = Json::array({Json{{"goto", {{"x", 960}, {"y", 540}}}}});
    send(command, "오류", [this](const msg::CommandReply&) {
        log("마우스 테스트 전송: 노트북 포인터가 (960,540)으로 이동했는지 확인하세요. 클릭은 보내지 않습니다.");
    });
}

// ---------------------------------------------------------------- 보정 탭

// (앱으로서 설명) 보정 기록 1회 = 시작 → (사용자가 게임 좌상단 (240,0) 을 우클릭해 캐릭터 이동) → 도착 후 종료. 여러 회 기록 후 '적용'으로 변환 계수를 구한다.
void UiModel::corner_begin() {
    send(msg::CornerBegin{}, "오류", [this](const msg::CommandReply&) {
        log("1회 기록 시작 · 게임 좌상단 (240,0)을 우클릭하고 실제 도착 후 이동 종료를 누르세요.");
    });
}

void UiModel::corner_finish() {
    // 저장한 기록 문구(내 ID·출발→도착·개수)는 판단 계층이 CommandReply.message 로 준다. 없으면 짧게 남긴다.
    send(msg::CornerFinish{}, "오류", [this](const msg::CommandReply& reply) {
        if (reply.message.empty()) log("이동 종료");
    });
}

void UiModel::corner_apply() {
    send(msg::CornerApply{}, "오류",
         [this](const msg::CommandReply&) { log("좌상단 보정 적용 완료 (도착 위치 기반 추정값)"); });
}

void UiModel::corner_cancel() {
    send(msg::CornerCancel{});
}

void UiModel::corner_delete_selected() {
    if (selected_corner_record < 0 || selected_corner_record >= static_cast<int>(view.corner_records.size())) return;
    msg::CornerDeleteRecord command;
    command.index = selected_corner_record;
    send(command);
    selected_corner_record = -1;
}

void UiModel::corner_clear() {
    corner_cancel();
    send(msg::CornerClearRecords{});
    selected_corner_record = -1;
}

// (앱으로서 설명) 우클릭 Y 보정: 몬스터 좌표(발밑) 대신 몸통을 클릭하도록 화면 Y 를 위로 올리는 값(기본 -80px).
void UiModel::save_click_offset() {
    guarded([&] {
        double offset = python_float(offset_text);
        // NaN·무한대가 저장되면 이후 모든 클릭 좌표 계산이 깨지므로 저장 전에 거부한다.
        if (!std::isfinite(offset)) throw std::invalid_argument("Y 보정은 유한한 숫자여야 합니다.");
        msg::SetClickOffset command;
        command.offset = offset;
        send(command, "오류", [this, offset](const msg::CommandReply&) {
            log("우클릭 출력 Y 보정 " + format_plus_g(offset) + "픽셀 저장 · 매핑 계수는 변경하지 않음");
        });
    });
}

void UiModel::reset_mapping() {
    send(msg::ResetMapping{});
    // -80 은 판단 계층 매핑의 y_offset 기본값과 같아야 한다.
    offset_text = "-80";
}

// (앱으로서 설명) 고른 몬스터 위치로 커서만 옮겨, 보정이 맞는지(커서가 몬스터 위에 가는지) 눈으로 확인한다.
void UiModel::preview_selected() {
    guarded([&] {
        if (!selected_entity) throw std::invalid_argument("객체를 먼저 선택하세요.");
        msg::PreviewTarget command;
        command.entity_id = *selected_entity;
        send(command);
    });
}

// ---------------------------------------------------------------- 전투 탭

// (언어/문법 설명) (*battle_data)["targets"] : optional 을 * 로 풀어 JSON 에 접근. target.value("키", 기본) 은 없으면 기본값.
void UiModel::refresh_battle_fields() {
    battle_targets.clear();
    retreat_gap_text.clear();
    if (!battle_data || !battle_data->is_object()) return;
    auto text_of = [](const Json& value) { return value.is_string() ? value.get<std::string>() : common::py_dumps(value); };
    if (battle_data->contains("targets") && (*battle_data)["targets"].is_array()) {
        const Json& targets = (*battle_data)["targets"];
        for (std::size_t i = 0; i < targets.size() && i < static_cast<std::size_t>(kBattleTargetsShown); i++) {
            const Json& target = targets[i];
            BattleTargetFields fields;
            if (target.is_object()) {
                fields.lead_px = text_of(target.value("lead_px", Json()));
                fields.pan_ms = text_of(target.value("pan_ms", Json()));
            }
            battle_targets.push_back(fields);
        }
    }
    hp_offset_text = text_of(battle_data->value("hp_offset_px", Json(100)));
    scale_x_text = text_of(battle_data->value("viewport_scale_x", Json(15.5)));
    scale_y_text = text_of(battle_data->value("viewport_scale_y", Json(16.0)));
    view_margin_text = text_of(battle_data->value("view_margin_pct", Json(15)));
    ally_center_text = text_of(battle_data->value("ally_center_px", Json(0)));
    if (battle_data->contains("retreat_gap_ms")) retreat_gap_text = text_of((*battle_data)["retreat_gap_ms"]);
    battle_color_mode = common::is_color_mode(*battle_data);
    const Json color = battle_data->contains("color") ? (*battle_data)["color"] : common::default_color_json();
    const Json defaults = common::default_color_json();
    for (const auto& field : common::kColorFields) {
        const Json& value = color.contains(field.key) ? color[field.key] : defaults[field.key];
        if (field.kind == common::ColorFieldKind::Toggle) color_toggles[field.key] = value.is_boolean() && value.get<bool>();
        else color_texts[field.key] = text_of(value);
    }
}

// (언어/문법 설명) data[pointer] = steps : JSON Pointer 로 깊은 위치를 바로 덮어쓴다. data 는 사본이라 원본 battle_data 는 그대로다.
Json UiModel::battle_updated(const Json::json_pointer& pointer, const Json& steps) const {
    Json data = battle_data ? *battle_data : Json::object();
    data[pointer] = steps;
    return data;
}

void UiModel::save_battle_numbers() {
    if (!battle_data) return;
    try {
        Json data = *battle_data;
        Json& targets = data["targets"];
        for (std::size_t i = 0; i < battle_targets.size() && targets.is_array() && i < targets.size(); i++) {
            targets[i]["lead_px"] = python_int(battle_targets[i].lead_px);
            targets[i]["pan_ms"] = python_int(battle_targets[i].pan_ms);
        }
        data["hp_offset_px"] = python_int(hp_offset_text);
        data["viewport_scale_x"] = python_float(scale_x_text);
        data["viewport_scale_y"] = python_float(scale_y_text);
        data["view_margin_pct"] = python_int(view_margin_text);
        data["ally_center_px"] = python_int(ally_center_text);
        data["retreat_gap_ms"] = python_int(retreat_gap_text);
        validate_battle_inputs(data);
        msg::SaveBattleInputs command;
        command.data = std::move(data);
        send(command, "전투 설정 저장", [this](const msg::CommandReply&) { log("전투 거리·시간 저장"); });
    } catch (const std::exception& error) {
        popup("전투 설정 저장", error.what());
    }
}

namespace {

// kProfileDirections 는 이동 시간 표 콤보의 방향 목록(3·6·9·12시)입니다.
// 콤보 번호와 방향 값을 한 표로 바꿔, 화면과 저장 명령이 같은 순서를 쓰게 한다.
constexpr int kProfileDirections[] = {3, 6, 9, 12};

// find_profile 은 표 JSON 에서 (아군·대상·순번) 칸을 찾습니다(없으면 nullptr).
// 화면은 판단 계층이 보낸 JSON 을 그대로 들고 있어 구조체로 바꾸지 않고 찾는다.
const Json* find_profile(const Json& table, int me, int target, int order) {
    if (!table.contains("profiles") || !table["profiles"].is_array()) return nullptr;
    for (const auto& item : table["profiles"])
        if (item.value("me", 0) == me && item.value("target", 0) == target && item.value("order", -1) == order) return &item;
    return nullptr;
}

}  // namespace

void UiModel::set_battle_mode(bool color) {
    if (!battle_data) return;
    try {
        Json data = *battle_data;
        data["battle_mode"] = color ? common::kBattleModeColor : common::kBattleModeHp;
        validate_battle_inputs(data);
        msg::SaveBattleInputs command;
        command.data = std::move(data);
        send(command, "전투 모드 저장", [this, color](const msg::CommandReply&) {
            log(color ? "전투 모드 · 2번 색상 식별(다음 전투부터)" : "전투 모드 · 1번 HP바 식별(다음 전투부터)");
        });
    } catch (const std::exception& error) {
        popup("전투 모드 저장", error.what());
    }
}

void UiModel::save_color_settings() {
    if (!battle_data) return;
    try {
        Json data = *battle_data;
        Json color = Json::object();
        for (const auto& field : common::kColorFields) {
            if (field.kind == common::ColorFieldKind::Toggle) {
                color[field.key] = color_toggles[field.key];
                continue;
            }
            try {
                if (field.kind == common::ColorFieldKind::Integer) color[field.key] = python_int(color_texts[field.key]);
                else color[field.key] = python_float(color_texts[field.key]);
            } catch (const std::exception&) {
                throw std::invalid_argument(std::string(field.label) + "은 " +
                                            (field.kind == common::ColorFieldKind::Integer ? "정수" : "숫자") + "여야 합니다.");
            }
        }
        data["color"] = color;
        validate_battle_inputs(data);
        msg::SaveBattleInputs command;
        command.data = std::move(data);
        send(command, "색상 설정 저장", [this](const msg::CommandReply&) { log("색상 식별 설정 저장"); });
    } catch (const std::exception& error) {
        popup("색상 설정 저장", error.what());
    }
}

void UiModel::reset_color_fields() {
    const Json defaults = common::default_color_json();
    auto text_of = [](const Json& value) { return value.is_string() ? value.get<std::string>() : common::py_dumps(value); };
    for (const auto& field : common::kColorFields) {
        if (field.kind == common::ColorFieldKind::Toggle) color_toggles[field.key] = defaults[field.key].get<bool>();
        else color_texts[field.key] = text_of(defaults[field.key]);
    }
}

void UiModel::load_profile_fields() {
    const Json* item = find_profile(camera_profiles, kProfileDirections[profile_me], kProfileDirections[profile_target], profile_order);
    const std::string h_arrow = item ? item->value("h_arrow", std::string()) : "";
    const std::string v_arrow = item ? item->value("v_arrow", std::string()) : "";
    profile_h_arrow = h_arrow == "left" ? 1 : h_arrow == "right" ? 2 : 0;
    profile_v_arrow = v_arrow == "up" ? 1 : v_arrow == "down" ? 2 : 0;
    profile_h_ms_text = std::to_string(item ? item->value("h_ms", 0LL) : 0LL);
    profile_v_ms_text = std::to_string(item ? item->value("v_ms", 0LL) : 0LL);
}

void UiModel::save_camera_profile() {
    try {
        msg::SaveCameraProfile command;
        command.me = kProfileDirections[profile_me];
        command.target = kProfileDirections[profile_target];
        command.order = profile_order;
        command.h_arrow = profile_h_arrow == 1 ? "left" : profile_h_arrow == 2 ? "right" : "";
        command.v_arrow = profile_v_arrow == 1 ? "up" : profile_v_arrow == 2 ? "down" : "";
        command.h_ms = command.h_arrow.empty() ? 0 : python_int(profile_h_ms_text);
        command.v_ms = command.v_arrow.empty() ? 0 : python_int(profile_v_ms_text);
        send(command, "이동 시간 저장", [this](const msg::CommandReply&) { log("이동 시간 표 저장"); });
    } catch (const std::exception& error) {
        popup("이동 시간 저장", error.what());
    }
}

void UiModel::reset_camera_profiles(bool all) {
    msg::ResetCameraProfiles command;
    command.all = all;
    command.me = kProfileDirections[profile_me];
    command.target = kProfileDirections[profile_target];
    command.order = profile_order;
    send(command, "이동 시간 초기화", [](const msg::CommandReply&) {});
}

std::string UiModel::profile_stats_text() const {
    const Json* item = find_profile(camera_profiles, kProfileDirections[profile_me], kProfileDirections[profile_target], profile_order);
    if (!item) return "학습 기록 없음 · 이 배치는 미니맵 기준으로 첫 이동";
    const int samples = item->value("samples", 0), success = item->value("success", 0), failure = item->value("failure", 0);
    const int extra = item->value("extra_moves", 0);
    char buffer[200];
    const int used = success + failure;
    std::snprintf(buffer, sizeof buffer, "학습 표본 %d회 · 검출 성공 %d회 · 실패 %d회 · 성공률 %s · 평균 추가 이동 %s", samples,
                  success, failure, used ? (std::to_string(100.0 * success / used).substr(0, 5) + "%").c_str() : "-",
                  used ? std::to_string(static_cast<double>(extra) / used).substr(0, 4).c_str() : "-");
    return buffer;
}

/*
 * (앱으로서 설명) 전투 탭의 '편집' 버튼. 편집하는 위치(시작/대상별 공격·복귀/퇴각 단계)에 맞는 편집 창을 연다.
 *   시작 시퀀스에서만 goto 에 'inward'(내 부대 쪽 안쪽 지점)라는 이름을 쓸 수 있다.
 * (개발지식을 위한 설명) 편집기의 검사 함수로 '이 단계를 끼운 전체 설정을 검사'하는 람다를 넣는다. 부분만 보면 맞아도
 *   결합하면 틀리는 경우를 편집 중에 잡는다(클로저로 문맥을 담은 전략 주입).
 * (언어/문법 설명) optional::emplace(...) 는 optional 안에 객체를 바로 만든다. [this, pointer] 는 this 와 pointer 사본을 캡처.
 */
void UiModel::open_battle_edit(const std::string& title, const std::string& pointer_text) {
    if (!battle_data || session_open()) return;
    Json::json_pointer pointer(pointer_text);
    std::string key = pointer.back();
    // 'inward' 는 시작 시퀀스에서만 내 방향별 좌표로 바뀌는 이름 있는 지점이다.
    std::vector<std::string> named = key == "start" ? std::vector<std::string>{"inward"} : std::vector<std::string>{};
    SequenceCheck check = [this, pointer](const Json& steps) { validate_battle_inputs(battle_updated(pointer, steps)); };
    battle_session.emplace(BattleEditSession{title, pointer, key == "attack", SequenceEditorModel(check, named), 0});
    Json steps = battle_data->contains(pointer) ? (*battle_data)[pointer] : Json::array();
    battle_session->editor.set_steps(steps);
    battle_session->editor.path = free_editor.path;
}

// (개발지식을 위한 설명) 성공 콜백이 '이 저장 요청이 아직 현재 세션의 것인지(save_request == id)' 확인한 뒤에만 창을 닫는다. 그 사이 창을 닫고 새로 열었을 때 엉뚱한 창이 닫히는 경쟁을 막는다.
void UiModel::save_battle_edit() {
    if (!battle_session) return;
    try {
        // 실패하면 창을 열어 둔 채 오류를 보여, 사용자가 편집 내용을 잃지 않고 고칠 수 있게 한다.
        Json data = battle_updated(battle_session->pointer, battle_session->editor.steps());
        validate_battle_inputs(data);
        msg::SaveBattleInputs command;
        command.data = std::move(data);
        std::string title = battle_session->title;
        std::uint64_t id = next_request_id();
        command.request_id = id;
        battle_session->save_request = id;
        remember({id, Pending{"전투 시퀀스 저장", [this, title, id](const msg::CommandReply&) {
                                  log("전투 시퀀스 저장 · " + title);
                                  if (battle_session && battle_session->save_request == id) battle_session.reset();
                              }}});
        bus_.publish(std::move(command));
    } catch (const std::exception& error) {
        popup("전투 시퀀스 저장", error.what());
    }
}

void UiModel::close_battle_edit() {
    battle_session.reset();
}

// ---------------------------------------------------------------- 입력 설정 탭

void UiModel::save_input_priorities() {
    if (!input_settings) return;
    common::InputSettings settings = *input_settings;
    settings.priorities = input_priority_edits;
    msg::SaveInputSettings command;
    command.data = settings.to_json();
    send(command, "입력 우선순위 저장", [this](const msg::CommandReply&) { log("입력 우선순위 저장"); });
}

void UiModel::reset_input_priorities() {
    for (const auto& info : common::kInputKinds) input_priority_edits[info.kind] = info.default_priority;
}

void UiModel::open_input_edit(common::InputKind kind, int file_index) {
    if (!input_settings || session_open()) return;
    const auto& info = common::input_kind_info(kind);
    std::string title = info.label;
    switch (info.source) {
        case common::SequenceSource::Settings: {
            // 사냥 우클릭에서만 goto 에 좌표 대신 'target'(고른 몬스터 좌표)을 쓸 수 있다.
            std::vector<std::string> named;
            if (kind == common::InputKind::HunterClick) named.push_back(common::kTargetPoint);
            SequenceCheck check = [kind](const Json& steps) { common::validate_input_steps(kind, steps); };
            input_session.emplace(InputEditSession{kind, 0, title, SequenceEditorModel(check, named), 0});
            input_session->editor.set_steps(input_settings->steps(kind));
            break;
        }
        case common::SequenceSource::SatietyFile:
            input_session.emplace(InputEditSession{kind, 0, title, SequenceEditorModel(), 0});
            input_session->editor.set_steps(input_satiety.is_array() ? input_satiety : Json::array());
            break;
        case common::SequenceSource::ReconnectFiles: {
            if (file_index < 0 || file_index >= static_cast<int>(input_reconnect_paths.size())) return;
            title += " " + std::to_string(file_index + 1);
            input_session.emplace(InputEditSession{kind, file_index, title, SequenceEditorModel(), 0});
            input_session->editor.path = input_reconnect_paths[static_cast<std::size_t>(file_index)];
            editor_open(input_session->editor);
            break;
        }
        case common::SequenceSource::BattleTab:
        case common::SequenceSource::Generated: return;
    }
}

void UiModel::save_input_edit() {
    if (!input_session || !input_settings) return;
    try {
        const Json& steps = input_session->editor.checked();
        const auto source = common::input_kind_info(input_session->kind).source;
        if (source == common::SequenceSource::ReconnectFiles) {
            editor_save(input_session->editor);
            return;
        }
        common::InputSettings settings = *input_settings;
        msg::SaveInputSettings command;
        if (source == common::SequenceSource::Settings) settings.sequences[input_session->kind] = steps;
        else command.satiety = steps;
        command.data = settings.to_json();
        const std::string title = input_session->title;
        const std::uint64_t id = next_request_id();
        command.request_id = id;
        input_session->save_request = id;
        remember({id, Pending{"입력 시퀀스 저장", [this, title, id](const msg::CommandReply&) {
                                  log("입력 시퀀스 저장 · " + title);
                                  if (input_session && input_session->save_request == id) input_session.reset();
                              }}});
        bus_.publish(std::move(command));
    } catch (const std::exception& error) {
        popup("입력 시퀀스 저장", error.what());
    }
}

void UiModel::reset_input_edit() {
    if (!input_session) return;
    if (common::input_kind_info(input_session->kind).source != common::SequenceSource::Settings) return;
    input_session->editor.set_steps(common::default_input_steps(input_session->kind));
}

void UiModel::close_input_edit() {
    input_session.reset();
}

// ---------------------------------------------------------------- 재접속 탭

void UiModel::save_reconnect_settings() {
    guarded([&] {
        // 숫자 칸은 빈칸·글자를 거절한다(std::stod 는 '12abc' 의 앞부분만 읽으므로 끝까지 읽었는지 본다).
        auto number = [](const std::string& label, const std::string& text) {
            const std::string trimmed = python_strip(text);
            std::size_t used = 0;
            double value = 0;
            try {
                value = std::stod(trimmed, &used);
            } catch (const std::exception&) {
                used = 0;
            }
            if (trimmed.empty() || used != trimmed.size()) throw std::invalid_argument(label + "는 숫자여야 합니다.");
            return value;
        };
        common::ReconnectSettings settings;
        settings.enabled = reconnect_enabled;
        settings.interval_seconds = number("재접속 주기", reconnect_interval_text);
        settings.sequence_1 = python_strip(reconnect_sequence_1);
        settings.sequence_2 = python_strip(reconnect_sequence_2);
        settings.command.clear();
        std::size_t start = 0;
        while (start <= reconnect_command_text.size()) {
            const std::size_t end = std::min(reconnect_command_text.find('\n', start), reconnect_command_text.size());
            const std::string part = python_strip(reconnect_command_text.substr(start, end - start));
            if (!part.empty()) settings.command.push_back(part);
            start = end + 1;
        }
        settings.photo_delay_seconds = number("사진 전 대기", reconnect_photo_delay_text);
        settings.login_delay_seconds = number("시퀀스 2 전 대기", reconnect_login_delay_text);
        settings.validate();
        msg::SaveReconnectSettings command;
        command.data = settings.to_json();
        send(command, "재접속 설정 저장", [this](const msg::CommandReply&) { log("재접속 설정 저장"); });
    });
}

// (앱으로서 설명) 패킷으로 알 수 없는 상태(본캐 사망, 귓속말 확인 중)를 사람이 표시한다. 상태 계층이 받아 캐릭터 Phase 에 반영하고, 사냥·전투 판단이 이를 존중한다.
void UiModel::toggle_flag(msg::SetManualFlag::Flag flag) {
    msg::SetManualFlag command;
    command.flag = flag;
    bus_.publish(command);
}

// ---------------------------------------------------------------- 시퀀스 탭

// (앱으로서 설명) 시퀀스 버튼 실행 → RunSequence → 판단 계층이 다른 입력과 겹치지 않는지 검사(InputArbiter) → HID 가 실행.
void UiModel::run_button(int index) {
    if (index < 0 || index >= static_cast<int>(buttons.size())) return;
    // 누르는 시점의 목록을 읽어, 편집 저장 뒤에도 최신 단계가 실행된다.
    msg::RunSequence command;
    command.steps = buttons[static_cast<std::size_t>(index)].steps;
    send(command);
}

void UiModel::add_button() {
    if (buttons_load_error) {
        popup("버튼 추가", "저장된 버튼 JSON을 확인한 뒤 앱을 다시 열어 주세요.");
        return;
    }
    if (!buttons_loaded) {
        // 파일을 아직 못 읽은 채 저장하면 기존 버튼을 새 목록으로 덮어쓰므로 막는다(Python 에는 없던 상태).
        popup("버튼 추가", "저장된 버튼 목록을 아직 읽지 못했습니다. 잠시 뒤 다시 눌러 주세요.");
        return;
    }
    edit_button(static_cast<int>(buttons.size()));
}

// (개발지식을 위한 설명) 편집기에 '사본'을 넣어, 저장하지 않고 닫으면 원본이 그대로 남는다(취소 가능한 편집).
void UiModel::edit_button(int index) {
    if (session_open() || index < 0 || index > static_cast<int>(buttons.size())) return;
    ButtonEditSession session{index, "", SequenceEditorModel(), 0, {}, ""};
    if (index < static_cast<int>(buttons.size())) {
        session.name = buttons[static_cast<std::size_t>(index)].name;
        session.editor.set_steps(buttons[static_cast<std::size_t>(index)].steps);
    } else {
        session.name = "시퀀스 " + std::to_string(index + 1);
    }
    session.editor.path = free_editor.path;
    button_session.emplace(std::move(session));
}

Json UiModel::buttons_json(const std::vector<SequenceButton>& items) const {
    Json out = Json::array();
    for (const auto& item : items) out.push_back(Json{{"name", item.name}, {"steps", item.steps}});
    return out;
}

// (앱으로서 설명) 버튼 목록 전체를 SaveConfig(SequenceButtons)로 보내 저장 adapter 가 원자적으로(임시 파일 → rename) 쓴다. 결과는 ConfigSaved 로 돌아온다.
void UiModel::save_button_edit() {
    if (!button_session) return;
    try {
        std::string label = python_strip(button_session->name);
        if (label.empty()) throw std::invalid_argument("버튼 이름을 입력하세요.");
        const Json& steps = button_session->editor.checked();
        auto index = static_cast<std::size_t>(button_session->index);
        // 휴대폰 배정이 이름으로 버튼을 찾으므로 다른 버튼과 같은 이름은 받지 않는다.
        for (std::size_t i = 0; i < buttons.size(); i++)
            if (i != index && buttons[i].name == label)
                throw std::invalid_argument("같은 이름의 버튼이 이미 있습니다: " + label);
        std::vector<SequenceButton> items = buttons;
        button_session->renamed_from = index < items.size() && items[index].name != label ? items[index].name : "";
        // index 가 끝이면 덧붙이고, 아니면 그 자리 하나를 바꾼다.
        if (index < items.size()) items[index] = SequenceButton{label, steps};
        else items.push_back(SequenceButton{label, steps});
        msg::SaveConfig command;
        command.name = msg::ConfigName::SequenceButtons;
        command.data = buttons_json(items);
        command.request_id = next_request_id();
        button_session->save_request = command.request_id;
        button_session->pending_items = std::move(items);
        bus_.publish(std::move(command));
    } catch (const std::exception& error) {
        popup("버튼 저장 오류", error.what());
    }
}

void UiModel::close_button_edit() {
    button_session.reset();
}

// ---------------------------------------------------------------- 시퀀스 편집기

// (개발지식을 위한 설명) 편집기 모델은 예외만 던지고, 사용자에게 어떻게 보일지(어떤 제목의 창)는 이 계층이 정한다(관심사 분리).
void UiModel::editor_add(SequenceEditorModel& editor, bool replace) {
    try {
        editor.add(replace);
    } catch (const std::exception& error) {
        popup("입력 오류", error.what());
    }
}

void UiModel::editor_validate(SequenceEditorModel& editor) {
    try {
        editor.checked();
        popup("검사", "시퀀스 형식이 올바릅니다.", false);
    } catch (const std::exception& error) {
        popup("시퀀스 오류", error.what());
    }
}

// (개발지식을 위한 설명) UI 스레드에서 파일을 직접 읽지 않는다. 파일 I/O 는 저장 adapter 의 작업 스레드가 하고 결과만 메시지로 받는다(렌더가 멈추지 않게).
void UiModel::editor_open(SequenceEditorModel& editor) {
    std::string path = resolve_path(editor.path);
    if (path.empty()) return;
    msg::ReadJsonFile command;
    command.request_id = next_request_id();
    command.path = path;
    pending_files_[command.request_id] = PendingFile{editor.id(), false};
    bus_.publish(std::move(command));
}

void UiModel::editor_save(SequenceEditorModel& editor) {
    try {
        // 잘못된 시퀀스가 파일로 남아 나중에 실행할 때 실패하지 않도록 저장 전에 검사한다.
        const Json& steps = editor.checked();
        std::string path = resolve_path(editor.path);
        if (path.empty()) return;
        msg::WriteJsonFile command;
        command.request_id = next_request_id();
        command.path = path;
        command.data = steps;
        pending_files_[command.request_id] = PendingFile{editor.id(), true};
        bus_.publish(std::move(command));
    } catch (const std::exception& error) {
        popup("저장 오류", error.what());
    }
}

void UiModel::editor_run(SequenceEditorModel& editor) {
    try {
        msg::RunSequence command;
        command.steps = editor.checked();
        send(command, "실행 오류");
    } catch (const std::exception& error) {
        popup("실행 오류", error.what());
    }
}

// ---------------------------------------------------------------- 표시 값

// (앱으로서 설명) 상단 상태 줄 예: '[전투 가능] ... | 캐릭터 이름 · (x,y) · 포만감 · 맵'. 모든 재료는 판단 계층의 UiView 에서 온다.
std::string UiModel::status_text() const {
    if (!has_view) return "엔진 상태 대기 중";
    std::string header;
    for (const std::string& part : {"[" + view.stage + "]", view.rejection_tag, view.reason}) {  // (언어/문법 설명) 임시 문자열 세 개로 된 initializer_list 를 돌며 비어 있지 않은 것만 공백으로 잇는다.
        if (part.empty()) continue;
        if (!header.empty()) header += ' ';
        header += part;
    }
    if (!view.header.empty()) header += " | " + view.header;
    return header;
}

std::string UiModel::toggle_text() const {
    return has_view && view.hunting ? "자동 우클릭 끄기" : "자동 우클릭 켜기";
}

std::string UiModel::capture_text() const {
    return has_view && view.capturing ? "캡처 중" : "캡처 중지됨";
}

// (앱으로서 설명) BLE 상태 줄: 광고 중인지, 노트북이 마우스·키보드 보고서를 구독(연결)했는지, HID 전용 CPU 번호. HidStatus 가 오기 전엔 UiView 의 값으로 보인다.
std::string UiModel::ble_text() const {
    bool running = false, mouse = false, keyboard = false;
    std::optional<int> cpu;
    if (hid_status) {
        running = hid_status->running;
        mouse = hid_status->absolute_mouse;
        keyboard = hid_status->keyboard;
        cpu = hid_status->io_cpu;
    } else if (has_view) {
        running = view.ble_running;
        mouse = view.ble_mouse;
        keyboard = view.ble_keyboard;
        cpu = view.io_cpu;
    } else {
        return "BLE 꺼짐";
    }
    std::string text = std::string("광고 ") + python_bool(running) + " · 마우스 " + python_bool(mouse) + " · 키보드 " +
                       python_bool(keyboard) + " · 입력 CPU " + (cpu ? std::to_string(*cpu) : std::string("대기"));
    if (hid_status && !hid_status->error.empty()) text += " · " + hid_status->error;
    return text;
}

std::string UiModel::screen_detail_text() const {
    return "노트북 · " + feed_text;
}

std::string UiModel::corner_info_text() const {
    if (has_view && !view.corner_message.empty()) return view.corner_message;
    return "저장된 이동 기록 " + std::to_string(has_view ? view.corner_records.size() : 0) + "개";
}

std::string UiModel::mapping_info_text() const {
    if (!has_view || !view.mapping_ready) return "보정 필요";
    return view.mapping_method == "corner_estimate" ? "보정 완료 · 좌상단 이동 기반 추정" : "보정 완료";
}

std::string UiModel::battle_detail_text() const {
    return has_view && !view.battle_detail.empty() ? view.battle_detail : "전투 패턴 대기";
}

// ---------------------------------------------------------------- 휴대폰 탭

common::MobileSlots UiModel::saved_mobile_slots() const {
    return mobile_slots ? *mobile_slots : common::MobileSlots::first_buttons(buttons);
}

void UiModel::sync_mobile_slot_edits() {
    if (!mobile_slots_dirty) mobile_slot_edits = saved_mobile_slots();
}

int UiModel::mobile_slot_of(std::size_t index) const {
    if (!mobile_slots_loaded) return 0;
    const auto views = common::resolve_mobile_slots(mobile_slots, buttons);
    for (std::size_t slot = 0; slot < views.size(); slot++)
        if (views[slot].index == index) return static_cast<int>(slot) + 1;
    return 0;
}

std::string UiModel::mobile_slots_text() const {
    if (buttons_load_error) return "시퀀스 버튼 JSON 을 읽지 못해 배정할 수 없습니다 · " + buttons_error;
    if (!mobile_slots_loaded || !buttons_loaded) return "휴대폰 버튼 배정을 읽는 중…";
    if (!mobile_slots_error.empty()) return "배정 파일 읽기 실패 · " + mobile_slots_error + " · 다시 골라 저장하면 고쳐집니다.";
    if (mobile_slots_dirty) return "저장하지 않은 변경이 있습니다.";
    if (!mobile_slots) return "아직 고른 적이 없어 시퀀스 목록 앞 5개가 차례로 보입니다.";
    return "";
}

void UiModel::set_mobile_slot(int slot, const std::string& name) {
    if (slot < 0 || slot >= common::kMobileSlotCount) return;
    auto& current = mobile_slot_edits.names[static_cast<std::size_t>(slot)];
    if (current == name) return;
    current = name;
    mobile_slots_dirty = true;
}

void UiModel::save_mobile_slots() {
    if (mobile_slots_save_request != 0) return;
    if (buttons_load_error || !buttons_loaded) {
        popup("휴대폰 버튼 저장 오류", "시퀀스 버튼 목록을 읽은 뒤 저장할 수 있습니다.");
        return;
    }
    try {
        mobile_slot_edits.validate(buttons);
    } catch (const std::exception& error) {
        popup("휴대폰 버튼 저장 오류", error.what());
        return;
    }
    msg::SaveConfig command{msg::ConfigName::MobileSlots, mobile_slot_edits.to_json(), next_request_id()};
    mobile_slots_save_request = command.request_id;
    bus_.publish(std::move(command));
}

void UiModel::revert_mobile_slots() {
    mobile_slots_dirty = false;
    sync_mobile_slot_edits();
}

std::string UiModel::sequence_buttons_message() const {
    if (buttons_load_error) return "버튼 JSON 읽기 실패 · " + buttons_error;
    if (!buttons_loaded) return "버튼 목록 읽는 중…";
    return "";
}

}  // namespace pi::ui
