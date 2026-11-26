#include "ui/views.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_stdlib.h>

#include "ui/preview.hpp"
#include "ui/sequence_editor_model.hpp"

namespace pi::ui {

namespace {

// kLogLines 는 로그 창 높이(줄 수)입니다(Python Text height=7 에 여백 한 줄).
constexpr float kLogLines = 8.0f;

// kButtonsPerRow 는 시퀀스 탭 버튼 격자의 한 줄 버튼 수입니다(Python 과 같은 4개).
constexpr int kButtonsPerRow = 4;

// kFrameMaxWidth·Height 는 '수신 화면 보기' 창 이미지의 최대 크기입니다(Python thumbnail((960,540))).
constexpr int kFrameMaxWidth = 960;
constexpr int kFrameMaxHeight = 540;

// text 는 std::string 을 서식 해석 없이 그립니다(사용자 문구의 '%' 가 서식으로 읽히지 않게).
void text(const std::string& value) {
    ImGui::TextUnformatted(value.c_str());
}

// button 은 std::string 이름의 버튼입니다.
bool button(const std::string& label) {
    return ImGui::Button(label.c_str());
}

// combo 는 문자열 목록에서 하나를 고르는 상자입니다. 바뀌면 true.
bool combo(const char* id, std::string& value, const std::vector<std::string>& items, float width) {
    bool changed = false;
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo(id, value.c_str())) {
        for (const auto& item : items) {
            bool selected = item == value;
            if (ImGui::Selectable(item.c_str(), selected)) {
                value = item;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

// image 는 GL 텍스처를 주어진 크기로 그립니다.
void image(const PreviewTexture& preview, int width, int height) {
    ImGui::Image(ImTextureRef(static_cast<ImTextureID>(preview.id)),
                 ImVec2(static_cast<float>(width), static_cast<float>(height)));
}

// draw_sequence_editor 는 시퀀스 편집기 하나를 그립니다(Python SequenceEditor 의 위젯 배치).
// run 이면 '실행'·'실행 중단' 버튼을 보인다.
void draw_sequence_editor(UiModel& model, SequenceEditorModel& editor, bool run) {
    ImGui::PushID(static_cast<int>(editor.id()));
    std::vector<std::string> commands(kSequenceCommands.begin(), kSequenceCommands.end());
    combo("##command", editor.command, commands, 170);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(320);
    ImGui::InputText("##argument", &editor.argument);
    ImGui::SameLine();
    if (ImGui::Button("추가")) model.editor_add(editor, false);
    ImGui::SameLine();
    if (ImGui::Button("선택 수정")) model.editor_add(editor, true);
    text(editor.help_text());
    std::vector<std::string> layouts(kKeyboardLayouts.begin(), kKeyboardLayouts.end());
    combo("##layout", editor.layout, layouts, 130);

    float list_height = ImGui::GetTextLineHeightWithSpacing() * 12 + ImGui::GetStyle().FramePadding.y * 2;
    if (ImGui::BeginListBox("##steps", ImVec2(-FLT_MIN, list_height))) {
        auto lines = editor.lines();
        for (int i = 0; i < static_cast<int>(lines.size()); i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(lines[static_cast<std::size_t>(i)].c_str(), editor.selected() == i)) editor.select(i);
            ImGui::PopID();
        }
        ImGui::EndListBox();
    }
    ImGui::TextUnformatted("파일");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##path", &editor.path);
    if (ImGui::Button("삭제")) editor.remove();
    ImGui::SameLine();
    if (ImGui::Button("위로")) editor.move(-1);
    ImGui::SameLine();
    if (ImGui::Button("아래로")) editor.move(1);
    ImGui::SameLine();
    if (ImGui::Button("열기")) model.editor_open(editor);
    ImGui::SameLine();
    if (ImGui::Button("저장")) model.editor_save(editor);
    ImGui::SameLine();
    if (ImGui::Button("검사")) model.editor_validate(editor);
    if (run) {
        ImGui::SameLine();
        if (ImGui::Button("실행")) model.editor_run(editor);
        ImGui::SameLine();
        if (ImGui::Button("실행 중단")) model.stop_inputs();
    }
    ImGui::PopID();
}

// draw_connection_tab 은 연결 탭(어댑터·블루투스·노트북 모니터)입니다.
void draw_connection_tab(UiModel& model) {
    ImGui::SeparatorText("어댑터 연결");
    std::string selected_label = model.selected_interface;
    for (const auto& choice : model.interfaces)
        if (choice.name == model.selected_interface) selected_label = choice.label;
    ImGui::SetNextItemWidth(300);
    if (ImGui::BeginCombo("##adapter", selected_label.c_str())) {
        for (const auto& choice : model.interfaces) {
            bool selected = choice.name == model.selected_interface;
            if (ImGui::Selectable(choice.label.c_str(), selected)) model.selected_interface = choice.name;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("어댑터 목록")) model.list_interfaces();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150);
    ImGui::InputText("##server", &model.server_text);
    ImGui::SameLine();
    if (ImGui::Button("캡처 시작")) model.start_capture();
    ImGui::SameLine();
    if (ImGui::Button("캡처 중지")) model.stop_capture();
    ImGui::SameLine();
    if (ImGui::Button("현재 패킷저장")) model.save_recent_packets();
    ImGui::SameLine();
    text(model.capture_text());
    ImGui::TextUnformatted("서버 IPv4는 선택 사항 · Pi의 노트북 연결 Ethernet(eth0)을 선택 · 캡처 시작 후 게임 접속");

    ImGui::SeparatorText("블루투스");
    if (ImGui::Button("블루투스 연결 / 광고")) model.ble_start();
    ImGui::SameLine();
    if (ImGui::Button("블루투스 해제")) model.ble_disconnect();
    ImGui::SameLine();
    if (ImGui::Button("마우스 테스트 (960,540)")) model.test_mouse();
    ImGui::SameLine();
    text(model.ble_text());

    ImGui::SeparatorText("노트북 모니터 연결");
    std::string mode = model.video_mode;
    if (combo("##video_mode", mode, kVideoModes, 130)) model.set_video_mode(mode);
    ImGui::SameLine();
    if (ImGui::Button("한 장 요청")) model.request_shot();
    ImGui::SameLine();
    if (ImGui::Button("수신 화면 보기")) model.show_frame();
    text(model.screen_detail_text());
}

// draw_calibration_tab 은 보정 탭(좌상단 기록·보정, 객체 목록, 우클릭 Y 보정)입니다.
void draw_calibration_tab(UiModel& model) {
    ImGui::TextUnformatted(
        "캐릭터 화면 위치 (960,540) · 게임 좌상단 (240,0) · 좌우 레터박스 제외 X=240~1680\n"
        "기록하기 → 좌상단 우클릭 → 도착 후 이동 종료 → 자유롭게 재배치. 기록 3~4개를 모은 뒤 보정하기.");
    if (ImGui::Button("좌상단 기록하기")) model.corner_begin();
    ImGui::SameLine();
    if (ImGui::Button("이동 종료")) model.corner_finish();
    ImGui::SameLine();
    if (ImGui::Button("기록 바탕으로 보정하기")) model.corner_apply();
    ImGui::SameLine();
    if (ImGui::Button("현재 기록 취소")) model.corner_cancel();
    ImGui::SameLine();
    if (ImGui::Button("선택 기록 삭제")) model.corner_delete_selected();
    ImGui::SameLine();
    if (ImGui::Button("기록 전체 삭제")) model.corner_clear();
    ImGui::PushTextWrapPos(0);
    text(model.corner_info_text());
    ImGui::PopTextWrapPos();

    float row = ImGui::GetTextLineHeightWithSpacing();
    ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("corner_records", 1, flags, ImVec2(0, row * 4.5f))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("이동 기록 (출발 게임 좌표 → 이동 후 게임 좌표 · 이동량)");
        ImGui::TableHeadersRow();
        const auto& records = model.view.corner_records;
        for (int i = 0; i < static_cast<int>(records.size()); i++) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            if (ImGui::Selectable(records[static_cast<std::size_t>(i)].text.c_str(), model.selected_corner_record == i,
                                  ImGuiSelectableFlags_SpanAllColumns))
                model.selected_corner_record = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    float bottom = ImGui::GetFrameHeightWithSpacing() * 2 + row;
    float table_height = std::max(row * 5, ImGui::GetContentRegionAvail().y - bottom);
    ImGuiTableFlags entity_flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX |
                                   ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
    if (ImGui::BeginTable("entities", 7, entity_flags, ImVec2(0, table_height))) {
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableSetupColumn("객체 ID", ImGuiTableColumnFlags_WidthFixed, 100);
        ImGui::TableSetupColumn("종류", ImGuiTableColumnFlags_WidthFixed, 165);
        ImGui::TableSetupColumn("게임 좌표", ImGuiTableColumnFlags_WidthFixed, 165);
        ImGui::TableSetupColumn("내 위치 기준", ImGuiTableColumnFlags_WidthFixed, 165);
        ImGui::TableSetupColumn("예상 화면 좌표", ImGuiTableColumnFlags_WidthFixed, 165);
        ImGui::TableSetupColumn("좌표 수신 경과", ImGuiTableColumnFlags_WidthFixed, 110);
        ImGui::TableSetupColumn("자동 클릭 판정", ImGuiTableColumnFlags_WidthFixed, 220);
        ImGui::TableHeadersRow();
        for (const auto& entity : model.view.entities) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char id_text[16];
            std::snprintf(id_text, sizeof(id_text), "%04X", entity.id);
            ImGui::PushID(entity.id);
            bool selected = model.selected_entity && *model.selected_entity == entity.id;
            if (ImGui::Selectable(id_text, selected, ImGuiSelectableFlags_SpanAllColumns))
                model.selected_entity = entity.id;
            ImGui::PopID();
            for (const std::string* cell : {&entity.category, &entity.game_position, &entity.delta, &entity.screen,
                                            &entity.age, &entity.judgement}) {
                ImGui::TableNextColumn();
                text(*cell);
            }
        }
        ImGui::EndTable();
    }

    ImGui::TextUnformatted("우클릭 출력 Y 보정(픽셀, 아래 + / 관찰값 -60~-100)");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ImGui::InputText("##offset", &model.offset_text);
    if (ImGui::Button("우클릭 Y 보정 저장")) model.save_click_offset();
    ImGui::SameLine();
    if (ImGui::Button("보정 초기화")) model.reset_mapping();
    ImGui::SameLine();
    if (ImGui::Button("선택 객체로 마우스 이동")) model.preview_selected();
    text(model.mapping_info_text());
}

// draw_sequence_tab 은 시퀀스 탭(저장된 버튼 격자 + 자유 편집기)입니다(Python SequenceButtons).
void draw_sequence_tab(UiModel& model) {
    if (ImGui::Button("버튼 추가")) model.add_button();
    ImGui::SameLine();
    if (ImGui::Button("실행 중단")) model.stop_inputs();
    std::string message = model.sequence_buttons_message();
    if (!message.empty()) text(message);
    float width = 180;
    for (int i = 0; i < static_cast<int>(model.buttons.size()); i++) {
        ImGui::PushID(i);
        ImGui::BeginGroup();
        if (ImGui::Button(model.buttons[static_cast<std::size_t>(i)].name.c_str(), ImVec2(width, 0)))
            model.run_button(i);
        if (ImGui::Button("편집", ImVec2(width, 0))) model.edit_button(i);
        ImGui::EndGroup();
        ImGui::PopID();
        if (i % kButtonsPerRow != kButtonsPerRow - 1 && i + 1 < static_cast<int>(model.buttons.size()))
            ImGui::SameLine();
    }
    ImGui::Spacing();
    if (ImGui::CollapsingHeader("시퀀스 편집기")) draw_sequence_editor(model, model.free_editor, true);
}

// draw_battle_tab 은 전투 탭(전투 입력 설정·최소 포만감·수동 상태 버튼)입니다.
void draw_battle_tab(UiModel& model) {
    text(model.battle_detail_text());
    ImGui::SeparatorText("전투 입력 설정");
    if (!model.battle_data) {
        ImGui::TextUnformatted("전투 입력 설정을 기다리는 중");
    } else {
        if (ImGui::Button("전투 시작 시퀀스")) model.open_battle_edit("시작", "/start");
        if (ImGui::BeginTable("battle_inputs", 5, ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("앞쪽 거리 (노트북 px)");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("화살표 1회 (ms)");
            for (int i = 0; i < static_cast<int>(model.battle_targets.size()); i++) {
                auto& fields = model.battle_targets[static_cast<std::size_t>(i)];
                std::string label = std::to_string(i + 1) + "번째 대상";
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                text(label);
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(80);
                ImGui::InputText("##lead", &fields.lead_px);
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(80);
                ImGui::InputText("##pan", &fields.pan_ms);
                ImGui::TableNextColumn();
                if (ImGui::Button("공격 시퀀스"))
                    model.open_battle_edit(label + " · 공격 시퀀스", "/targets/" + std::to_string(i) + "/attack");
                ImGui::TableNextColumn();
                if (ImGui::Button("시점 복귀"))
                    model.open_battle_edit(label + " · 시점 복귀", "/targets/" + std::to_string(i) + "/return");
                ImGui::PopID();
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("퇴각 단계 간격 (ms)");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(80);
            ImGui::InputText("##retreat_gap", &model.retreat_gap_text);
            ImGui::TableNextColumn();
            if (ImGui::Button("메뉴 열기")) model.open_battle_edit("퇴각 · 메뉴 열기", "/retreat/open");
            ImGui::TableNextColumn();
            if (ImGui::Button("메뉴 선택")) model.open_battle_edit("퇴각 · 메뉴 선택", "/retreat/click");
            ImGui::TableNextColumn();
            if (ImGui::Button("퇴각 확인")) model.open_battle_edit("퇴각 · 퇴각 확인", "/retreat/confirm");
            ImGui::EndTable();
        }
        if (ImGui::Button("거리·시간 저장")) model.save_battle_numbers();
        ImGui::SameLine();
        ImGui::TextUnformatted("다음 입력부터 적용 · 시점 복귀는 다음 대상이 있을 때 실행");
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("최소 포만감(0=검사 끔)");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ImGui::InputText("##satiety", &model.satiety_text);
    if (ImGui::Button("귓속말 확인 시작/완료")) model.toggle_flag(msg::SetManualFlag::Flag::CheckingWhisper);
    if (ImGui::Button("본캐 사망/부활")) model.toggle_flag(msg::SetManualFlag::Flag::Dead);
}

// draw_screen_tab 은 노트북 화면 탭(받은 미리보기를 영역에 맞춰 보여 줌)입니다. 반환: 이미지를 그렸는지.
bool draw_screen_tab(UiModel& model, const PreviewTexture& preview) {
    text(model.screen_detail_text());
    if (!model.preview_jpeg) {
        ImGui::TextUnformatted("수신 화면을 기다려 주세요.");
        return true;
    }
    if (preview.id == 0) return true;   // 다음 프레임에 텍스처가 준비된다
    ImVec2 available = ImGui::GetContentRegionAvail();
    auto [width, height] = fit_within(preview.width, preview.height, static_cast<int>(available.x),
                                      static_cast<int>(std::max(1.0f, available.y)));
    if (width > 0 && height > 0) image(preview, width, height);
    return true;
}

// draw_log 는 로그 창입니다. 새 줄이 오면 맨 아래로 내린다.
void draw_log(UiModel& model) {
    if (ImGui::BeginChild("log", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
        for (const auto& line : model.log_lines) text(line);
        if (model.log_drawn_serial != model.log_serial) {
            ImGui::SetScrollHereY(1.0f);
            model.log_drawn_serial = model.log_serial;
        }
    }
    ImGui::EndChild();
}

// draw_button_edit 는 시퀀스 버튼 편집 창입니다(Python '시퀀스 버튼 편집' Toplevel).
void draw_button_edit(UiModel& model) {
    if (!model.button_session) return;
    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(780, 560), ImGuiCond_Appearing);
    if (ImGui::Begin("시퀀스 버튼 편집###button_edit", &open)) {
        auto& session = *model.button_session;
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputText("##name", &session.name);
        draw_sequence_editor(model, session.editor, false);
        ImGui::BeginDisabled(session.save_request != 0);
        if (ImGui::Button("버튼 변경사항 저장")) model.save_button_edit();
        ImGui::EndDisabled();
    }
    ImGui::End();
    if (!open) model.close_button_edit();
}

// draw_battle_edit 는 전투 시퀀스 편집 창입니다(Python BattleInputEditor.edit 의 Toplevel).
void draw_battle_edit(UiModel& model) {
    if (!model.battle_session) return;
    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(780, 560), ImGuiCond_Appearing);
    std::string title = model.battle_session->title + "###battle_edit";
    if (ImGui::Begin(title.c_str(), &open)) {
        auto& session = *model.battle_session;
        if (session.attack_note) ImGui::TextUnformatted("설정한 거리만큼 적 앞에 마우스를 옮긴 후 이 시퀀스를 실행합니다.");
        draw_sequence_editor(model, session.editor, false);
        ImGui::BeginDisabled(session.save_request != 0);
        if (ImGui::Button("시퀀스 적용 및 저장")) model.save_battle_edit();
        ImGui::EndDisabled();
    }
    ImGui::End();
    if (!open) model.close_battle_edit();
}

// draw_frame_window 는 '수신 화면 보기' 창입니다. 반환: 이미지를 그렸는지.
bool draw_frame_window(UiModel& model, const PreviewTexture& preview) {
    if (!model.show_frame_window) return false;
    bool drawn = false;
    if (ImGui::Begin("수신 화면###frame_window", &model.show_frame_window, ImGuiWindowFlags_AlwaysAutoResize)) {
        drawn = true;
        if (preview.id != 0) {
            auto [width, height] = fit_within(preview.width, preview.height, kFrameMaxWidth, kFrameMaxHeight);
            image(preview, width, height);
        } else {
            ImGui::TextUnformatted("수신 화면을 기다려 주세요.");
        }
    }
    ImGui::End();
    return drawn;
}

// draw_popups 는 쌓인 알림 중 맨 앞 하나를 모달 창으로 보입니다(Python messagebox 대신).
void draw_popups(UiModel& model) {
    if (model.popups.empty()) return;
    const Popup& front = model.popups.front();
    std::string name = front.title + "###ui_popup";
    if (!ImGui::IsPopupOpen("###ui_popup")) ImGui::OpenPopup(name.c_str());
    if (ImGui::BeginPopupModal(name.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (front.error) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.5f, 1.0f));
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
        text(front.text);
        ImGui::PopTextWrapPos();
        if (front.error) ImGui::PopStyleColor();
        if (ImGui::Button("확인", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            ImGui::CloseCurrentPopup();
            model.popups.pop_front();
        }
        ImGui::EndPopup();
    }
}

// fullscreen_window_flags 는 앱 창 전체를 덮는 바탕 창의 플래그입니다.
constexpr ImGuiWindowFlags kFullscreenFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                              ImGuiWindowFlags_NoSavedSettings |
                                              ImGuiWindowFlags_NoBringToFrontOnFocus;

// begin_fullscreen 은 앱 창 전체를 덮는 바탕 창을 엽니다.
bool begin_fullscreen(const char* id) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    return ImGui::Begin(id, nullptr, kFullscreenFlags);
}

}  // namespace

bool draw_main_window(UiModel& model, const PreviewTexture& preview) {
    bool preview_visible = false;
    if (begin_fullscreen("##main")) {
        ImGui::BeginDisabled(model.session_open());
        text(model.status_text());
        if (button(model.toggle_text() + "###toggle")) model.toggle_hunt();
        ImGui::SameLine();
        if (ImGui::Button("전체 입력 중단")) model.stop_inputs();
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0);
        text(model.reason_text);
        ImGui::PopTextWrapPos();

        float log_height = ImGui::GetTextLineHeightWithSpacing() * kLogLines;
        if (ImGui::BeginChild("tabs", ImVec2(0, -log_height))) {
            if (ImGui::BeginTabBar("main_tabs")) {
                if (ImGui::BeginTabItem("연결")) {
                    draw_connection_tab(model);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("보정")) {
                    draw_calibration_tab(model);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("시퀀스")) {
                    draw_sequence_tab(model);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("전투")) {
                    draw_battle_tab(model);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("노트북 화면")) {
                    preview_visible = draw_screen_tab(model, preview) || preview_visible;
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();
        draw_log(model);
        ImGui::EndDisabled();
    }
    ImGui::End();
    draw_button_edit(model);
    draw_battle_edit(model);
    preview_visible = draw_frame_window(model, preview) || preview_visible;
    draw_popups(model);
    return preview_visible;
}

void draw_builder_window(UiModel& model) {
    if (begin_fullscreen("##builder")) draw_sequence_editor(model, model.free_editor, false);
    ImGui::End();
    draw_popups(model);
}

}  // namespace pi::ui
