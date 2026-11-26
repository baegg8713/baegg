#include "ui/model.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "common/py_json.hpp"
#include "common/sequence.hpp"
#include "ui/battle_inputs_check.hpp"
#include "ui/text.hpp"

namespace pi::ui {

namespace {

using Json = nlohmann::json;

// kRequestIdBase 는 UI 가 붙이는 request_id 의 시작값입니다.
// 다른 부품이 같은 CommandReply 로 자기 명령의 답을 받더라도 번호가 겹쳐 UI 가 남의 답을 제 것으로 오인하지 않게 큰 값에서 시작한다.
constexpr std::uint64_t kRequestIdBase = 0x5549000000000000ULL;   // 'UI'

// python_bool 은 Python str(bool) 문구('True'·'False')입니다(BLE 상태 줄이 Python 과 같게).
const char* python_bool(bool value) {
    return value ? "True" : "False";
}

// python_float_text 는 Python str(float) 과 비슷한 문구입니다(정수 값이면 '-80.0').
// 우클릭 Y 보정 입력칸 초기값이 Python 판처럼 보이게 한다.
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

// key_error 는 Python KeyError 문구("'name'")로 실패하는 객체 키 접근입니다.
const Json& key_at(const Json& object, const char* key) {
    if (!object.is_object()) throw std::invalid_argument(std::string("'") + key + "'");
    auto it = object.find(key);
    if (it == object.end()) throw std::invalid_argument(std::string("'") + key + "'");
    return *it;
}

// to_int 는 입력칸 정수를 int 범위로 읽습니다(넘치면 Python int 변환 실패와 같은 문구).
int to_int(const std::string& text) {
    std::int64_t value = python_int(text);
    if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max())
        throw InputError("invalid literal for int() with base 10: " + python_repr_str(text));
    return static_cast<int>(value);
}

}  // namespace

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

void UiModel::remember(std::map<std::uint64_t, Pending>::value_type entry) {
    pending_.insert(std::move(entry));
    while (pending_.size() > kPendingLimit) pending_.erase(pending_.begin());
}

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

void UiModel::guarded(const std::function<void()>& action) {
    try {
        action();
    } catch (const std::exception& error) {
        log(error.what());
        popup("오류", error.what());
    }
}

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

SequenceEditorModel* UiModel::find_editor(std::uint64_t id) {
    if (free_editor.id() == id) return &free_editor;
    if (button_session && button_session->editor.id() == id) return &button_session->editor;
    if (battle_session && battle_session->editor.id() == id) return &battle_session->editor;
    return nullptr;
}

// ---------------------------------------------------------------- 받은 메시지

void UiModel::apply(const InboxItem& item) {
    std::visit([this](const auto& message) { apply(message); }, item);
}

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

void UiModel::apply(const msg::LogLine& line) {
    log_lines.push_back(clock_() + " " + line.text);
    if (log_lines.size() > kLogLimit) log_lines.erase(log_lines.begin(), log_lines.begin() + kLogTrim);
    log_serial++;
}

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
        auto eth0 = std::find_if(interfaces.begin(), interfaces.end(), [](const InterfaceChoice& choice) {
            return choice.label.find("eth0") != std::string::npos;
        });
        selected_interface = eth0 != interfaces.end() ? eth0->name : interfaces.front().name;
    }
}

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

void UiModel::apply(const msg::LatestPreview& preview) {
    if (!preview.jpeg || preview.jpeg->empty()) return;
    preview_jpeg = preview.jpeg;
    preview_frame_id = preview.frame_id;
    preview_serial++;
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

void UiModel::apply(const msg::ConfigLoaded& loaded) {
    if (loaded.name != msg::ConfigName::SequenceButtons) return;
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
        if (!loaded.data.is_array()) throw std::invalid_argument("시퀀스 버튼 목록 형식 오류");
        std::vector<SequenceButton> items;
        for (const auto& item : loaded.data) {
            const Json& name = key_at(item, "name");
            if (!name.is_string() || python_strip(name.get<std::string>()).empty())
                throw std::invalid_argument("버튼 이름이 비어 있습니다.");
            const Json& steps = key_at(item, "steps");
            common::validate_sequence(steps, common::kDesktopWidth, common::kDesktopHeight);
            items.push_back(SequenceButton{name.get<std::string>(), steps});
        }
        buttons = std::move(items);
        buttons_load_error = false;
        buttons_error.clear();
    } catch (const std::exception& error) {
        buttons_load_error = true;
        buttons_error = error.what();
        buttons.clear();
    }
}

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
    pending_files_.erase(it);
    if (!written.ok) popup("저장 오류", written.error);
}

void UiModel::apply(const msg::ConfigSaved& saved) {
    if (saved.name != msg::ConfigName::SequenceButtons || saved.request_id == 0) return;
    if (!button_session || button_session->save_request != saved.request_id) return;
    if (!saved.ok) {
        button_session->save_request = 0;
        popup("버튼 저장 오류", saved.error);
        return;
    }
    // 파일 저장이 성공한 뒤에만 화면 목록을 바꾼다.
    buttons = std::move(button_session->pending_items);
    button_session.reset();
}

void UiModel::apply(const msg::Shutdown&) {
    shutdown_received_ = true;
}

// ---------------------------------------------------------------- 시작·종료

void UiModel::start() {
    list_interfaces();
    publish_video_mode();
}

void UiModel::request_close() {
    if (close_requested_) return;
    close_requested_ = true;
    bus_.publish(msg::Shutdown{});
}

// ---------------------------------------------------------------- 상단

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

void UiModel::stop_inputs() {
    send(msg::StopInputs{});
    reason_text = "입력 중단";
}

// ---------------------------------------------------------------- 연결 탭

void UiModel::list_interfaces() {
    send(msg::ListInterfaces{});
}

void UiModel::start_capture() {
    guarded([&] {
        if (selected_interface.empty()) throw std::invalid_argument("어댑터를 선택하세요.");
        msg::StartCapture command;
        command.interface_name = selected_interface;
        command.server = python_strip(server_text);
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

void UiModel::ble_start() {
    bus_.publish(msg::HidControl{msg::HidControl::Action::Start});
}

void UiModel::ble_disconnect() {
    stop_inputs();
    bus_.publish(msg::HidControl{msg::HidControl::Action::Stop});
}

void UiModel::test_mouse() {
    msg::RunSequence command;
    command.steps = Json::array({Json{{"goto", {{"x", 960}, {"y", 540}}}}});
    send(command, "오류", [this](const msg::CommandReply&) {
        log("마우스 테스트 전송: 노트북 포인터가 (960,540)으로 이동했는지 확인하세요. 클릭은 보내지 않습니다.");
    });
}

void UiModel::publish_video_mode() {
    msg::SetVideoMode command;
    command.mode = video_mode;
    command.shot = shot;
    send(command);
}

void UiModel::set_video_mode(const std::string& mode) {
    if (mode == video_mode) return;
    video_mode = mode;
    publish_video_mode();
}

void UiModel::request_shot() {
    // shot 을 올려 같은 '사진 한 장' 모드에서도 새 요청으로 구분되게 한다.
    shot++;
    video_mode = "사진 한 장";
    publish_video_mode();
}

void UiModel::show_frame() {
    guarded([&] {
        if (!preview_jpeg || preview_jpeg->empty()) throw std::invalid_argument("수신 화면을 기다려 주세요.");
        show_frame_window = true;
    });
}

// ---------------------------------------------------------------- 보정 탭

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

void UiModel::preview_selected() {
    guarded([&] {
        if (!selected_entity) throw std::invalid_argument("객체를 먼저 선택하세요.");
        msg::PreviewTarget command;
        command.entity_id = *selected_entity;
        send(command);
    });
}

// ---------------------------------------------------------------- 전투 탭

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
    if (battle_data->contains("retreat_gap_ms")) retreat_gap_text = text_of((*battle_data)["retreat_gap_ms"]);
}

Json UiModel::battle_updated(const Json::json_pointer& pointer, const Json& steps) const {
    Json data = battle_data ? *battle_data : Json::object();
    data[pointer] = steps;
    return data;
}

void UiModel::save_battle_numbers() {
    if (!battle_data) return;
    try {
        Json data = *battle_data;
        // 화면에 있는 2개만 고치고, 세 번째 대상 값은 기존 값을 그대로 둔다.
        Json& targets = data["targets"];
        for (std::size_t i = 0; i < battle_targets.size() && targets.is_array() && i < targets.size(); i++) {
            targets[i]["lead_px"] = python_int(battle_targets[i].lead_px);
            targets[i]["pan_ms"] = python_int(battle_targets[i].pan_ms);
        }
        data["retreat_gap_ms"] = python_int(retreat_gap_text);
        validate_battle_inputs(data);
        msg::SaveBattleInputs command;
        command.data = std::move(data);
        send(command, "전투 설정 저장", [this](const msg::CommandReply&) { log("전투 거리·시간 저장"); });
    } catch (const std::exception& error) {
        popup("전투 설정 저장", error.what());
    }
}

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

void UiModel::toggle_flag(msg::SetManualFlag::Flag flag) {
    msg::SetManualFlag command;
    command.flag = flag;
    bus_.publish(command);
}

// ---------------------------------------------------------------- 시퀀스 탭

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

void UiModel::edit_button(int index) {
    if (session_open() || index < 0 || index > static_cast<int>(buttons.size())) return;
    ButtonEditSession session{index, "", SequenceEditorModel(), 0, {}};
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

void UiModel::save_button_edit() {
    if (!button_session) return;
    try {
        std::string label = python_strip(button_session->name);
        if (label.empty()) throw std::invalid_argument("버튼 이름을 입력하세요.");
        const Json& steps = button_session->editor.checked();
        std::vector<SequenceButton> items = buttons;
        // index 가 끝이면 덧붙이고, 아니면 그 자리 하나를 바꾼다.
        auto index = static_cast<std::size_t>(button_session->index);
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

std::string UiModel::status_text() const {
    if (!has_view) return "엔진 상태 대기 중";
    std::string header;
    for (const std::string& part : {"[" + view.stage + "]", view.rejection_tag, view.reason}) {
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
    int rate = has_view ? view.frame_rate : 0;
    std::string request = rate > 1 ? std::to_string(rate) : rate ? "한 장" : "무시";
    return "영상 · " + feed_text + " | 요청 · " + request;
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

std::string UiModel::sequence_buttons_message() const {
    if (buttons_load_error) return "버튼 JSON 읽기 실패 · " + buttons_error;
    if (!buttons_loaded) return "버튼 목록 읽는 중…";
    return "";
}

}  // namespace pi::ui
