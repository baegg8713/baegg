/*
 * [파일 개요] ui/views.cpp
 * (앱으로서 설명) 메인 창의 실제 배치. 위에서 아래로:
 *   상태 줄 → [자동 우클릭 켜기/끄기] [전체 입력 중단] 안내 문구 →
 *   탭 5개: 연결(캡처·블루투스·노트북 모니터) / 보정(좌상단 기록·객체 표·Y 보정) / 시퀀스(버튼 격자·자유 편집기) /
 *           전투(전투 입력 설정·최소 포만감·귓속말/사망 표시) / 노트북 화면(미리보기) →
 *   맨 아래 로그 창. 그리고 떠 있는 창: 버튼 편집, 전투 시퀀스 편집, 수신 화면, 알림(모달).
 * (개발지식을 위한 설명) Dear ImGui 즉시 모드의 핵심 규칙:
 *   - 'if (ImGui::Button("추가")) 동작;' : 버튼을 그리는 함수가 '이번 프레임에 눌렸는가'를 돌려준다. 콜백 등록이 없다.
 *   - Begin/End, BeginTable/EndTable, PushID/PopID 처럼 짝을 반드시 맞춘다(스택 구조). Begin 이 false 여도 End 는 불러야 한다
 *     (BeginChild/Begin 의 경우). BeginCombo/BeginTabItem 등은 true 일 때만 End 를 부른다 — 함수마다 규칙이 다르니 주의.
 *   - 위젯은 '라벨 문자열'로 식별된다. "##id" 는 화면에 안 보이는 식별자, "보이는문구###id" 는 문구가 바뀌어도 같은 id 를 유지.
 *     같은 라벨이 반복되는 목록에서는 PushID(i) 로 범위를 나눠 id 충돌을 막는다.
 *   이 파일은 상태를 갖지 않는다(파일 내 static 변수 없음). 모든 값은 UiModel 에 있다.
 */
#include "ui/views.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_stdlib.h>  // (개발지식을 위한 설명) ImGui::InputText 가 std::string* 을 직접 받게 해 주는 확장(크기 자동 조절).

#include "common/battle_color.hpp"
#include "common/input_settings.hpp"
#include "ui/sequence_editor_model.hpp"

namespace pi::ui {

namespace {

// kLogLines 는 로그 창 높이(줄 수)입니다(Python Text height=7 에 여백 한 줄).
constexpr float kLogLines = 8.0f;

// kButtonsPerRow 는 시퀀스 탭 버튼 격자의 한 줄 버튼 수입니다(Python 과 같은 4개).
constexpr int kButtonsPerRow = 4;


// text 는 std::string 을 서식 해석 없이 그립니다(사용자 문구의 '%' 가 서식으로 읽히지 않게).
// (개발지식을 위한 설명) ImGui::Text 는 printf 서식을 해석하므로 사용자 문자열에 % 가 있으면 깨지거나 위험하다. 그래서 TextUnformatted 로 감싼다.
void text(const std::string& value) {
    ImGui::TextUnformatted(value.c_str());
}

// button 은 std::string 이름의 버튼입니다.
bool button(const std::string& label) {
    return ImGui::Button(label.c_str());
}

// combo 는 문자열 목록에서 하나를 고르는 상자입니다. 바뀌면 true.
// (언어/문법 설명) std::string& value : 호출자의 문자열을 직접 바꾸는 출력 인자(참조). 반환값은 '바뀌었는가'.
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

// draw_sequence_editor 는 시퀀스 편집기 하나를 그립니다(Python SequenceEditor 의 위젯 배치).
// run 이면 '실행'·'실행 중단' 버튼을 보인다.
/*
 * (앱으로서 설명) 시퀀스 편집기 위젯 묶음: [명령 선택][인자 입력][추가][선택 수정] / 도움말 / 키보드 배열 선택 /
 *   단계 목록(12줄) / 파일 경로 / [삭제][위로][아래로][열기][저장][검사] (+ 실행 가능한 편집기면 [실행][실행 중단]).
 *   시퀀스 탭, 버튼 편집 창, 전투 편집 창, 시퀀스 만들기 창이 모두 이 함수를 재사용한다.
 * (개발지식을 위한 설명) 편집기마다 PushID(editor.id()) 로 감싸서, 두 편집기가 동시에 그려져도 "##command" 같은 id 가 겹치지 않는다.
 *   버튼은 모델 메서드를 부르기만 한다(동작 로직이 뷰에 없음).
 * (언어/문법 설명) std::vector<std::string> commands(begin, end) : 반복자 구간 생성자로 std::array<const char*> 를 문자열 vector 로 복사.
 *   -FLT_MIN 너비는 ImGui 관용구로 '남은 너비를 끝까지 채움'.
 */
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
/*
 * (앱으로서 설명) 연결 탭. 앱을 쓰는 첫 단계가 모두 여기 있다:
 *   1) 어댑터 연결: 인터페이스 고르기 → 캡처 시작(게임 패킷 수신). 서버 IPv4 는 비워도 된다.
 *   2) 블루투스: '연결/광고'로 Pi 를 HID 장치로 등록 → 노트북에서 페어링 → '마우스 테스트'로 확인.
 *   3) 노트북 모니터: 영상 요청 모드 선택, 한 장 요청, 받은 화면 보기.
 */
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
    if (ImGui::Button("캡처 시작")) model.start_capture();
    ImGui::SameLine();
    if (ImGui::Button("캡처 중지")) model.stop_capture();
    ImGui::SameLine();
    if (ImGui::Button("현재 패킷저장")) model.save_recent_packets();
    ImGui::SameLine();
    text(model.capture_text());
    ImGui::TextUnformatted("Pi의 노트북 연결 Ethernet(eth0)을 선택 · 캡처 시작 후 게임 접속");

    ImGui::SeparatorText("블루투스");
    if (ImGui::Button("블루투스 연결 / 광고")) model.ble_start();
    ImGui::SameLine();
    if (ImGui::Button("블루투스 해제")) model.ble_disconnect();
    ImGui::SameLine();
    if (ImGui::Button("마우스 테스트 (960,540)")) model.test_mouse();
    ImGui::SameLine();
    text(model.ble_text());

    ImGui::SeparatorText("노트북 연결");
    text(model.screen_detail_text());
}

// draw_calibration_tab 은 보정 탭(좌상단 기록·보정, 객체 목록, 우클릭 Y 보정)입니다.
/*
 * (앱으로서 설명) 보정 탭. 게임 좌표(타일)를 노트북 화면 픽셀로 바꾸는 변환을 맞추는 곳이다.
 *   위 표: 저장된 이동 기록(출발 좌표 → 도착 좌표). 아래 표: 지금 보이는 게임 객체(몬스터·유저)와
 *   각 객체의 게임 좌표, 내 캐릭터 기준 상대 위치, 예상 화면 좌표, 좌표 수신 경과, 자동 클릭 대상인지 판정(제외 사유).
 * (개발지식을 위한 설명) ImGui 테이블: BeginTable(id, 열 수, 플래그, 크기) → TableSetupColumn(헤더) → TableHeadersRow →
 *   행마다 TableNextRow / 칸마다 TableNextColumn → EndTable. ScrollFreeze 로 헤더를 고정한다.
 * (언어/문법 설명) for (const std::string* cell : {&a, &b, ...}) : 여러 필드의 주소를 목록으로 만들어 같은 코드로 돈다.
 *   "%04X" 는 4자리 0 채움 대문자 16진수(객체 ID 표시).
 */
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
// (앱으로서 설명) 시퀀스 탭: 저장된 버튼을 4열 격자로 보이고(이름 버튼=실행, 아래 '편집'), 접이식 '시퀀스 편집기'에서 자유롭게 만들어 실행·저장한다.
void draw_sequence_tab(UiModel& model) {
    if (ImGui::Button("버튼 추가")) model.add_button();
    ImGui::SameLine();
    if (ImGui::Button("실행 중단")) model.stop_inputs();
    std::string message = model.sequence_buttons_message();
    if (!message.empty()) text(message);
    ImGui::TextDisabled("휴대폰 패널에 올릴 버튼은 '휴대폰' 탭에서 고릅니다.");
    float width = 180;
    for (int i = 0; i < static_cast<int>(model.buttons.size()); i++) {
        ImGui::PushID(i);
        ImGui::BeginGroup();
        if (ImGui::Button(model.buttons[static_cast<std::size_t>(i)].name.c_str(), ImVec2(width, 0)))
            model.run_button(i);
        if (ImGui::Button("편집", ImVec2(width, 0))) model.edit_button(i);
        // 버튼마다 같은 높이가 되게 배정이 없어도 빈 줄을 그린다(격자가 어긋나지 않게).
        int slot = model.mobile_slot_of(static_cast<std::size_t>(i));
        if (slot > 0) ImGui::TextDisabled("휴대폰 %d번", slot);
        else ImGui::TextUnformatted(" ");
        ImGui::EndGroup();
        ImGui::PopID();
        // (개발지식을 위한 설명) ImGui 는 기본적으로 위젯을 세로로 쌓는다. SameLine() 을 부르면 다음 위젯이 같은 줄에 온다. 4개마다 줄을 바꾼다.
        if (i % kButtonsPerRow != kButtonsPerRow - 1 && i + 1 < static_cast<int>(model.buttons.size()))
            ImGui::SameLine();
    }
    ImGui::Spacing();
    if (ImGui::CollapsingHeader("시퀀스 편집기")) draw_sequence_editor(model, model.free_editor, true);
}

// draw_mobile_tab 은 휴대폰 탭(원격 패널 접속 정보, 휴대폰 1~5번 버튼 배정)입니다.
/*
 * (앱으로서 설명) 휴대폰 탭. 위쪽은 휴대폰에서 열 주소·접속 키·알림 방식·최근 접속(패널이 꺼져 있으면 설치 방법),
 *   아래쪽은 휴대폰 패널 1~5번 칸에 올릴 시퀀스 버튼 고르기다. 시퀀스 내용은 시퀀스 탭에서 만들고 고친다.
 *   같은 배정을 휴대폰 패널의 '버튼 설정' 화면에서도 고칠 수 있고, 어느 쪽에서 저장해도 양쪽에 바로 보인다.
 * (개발지식을 위한 설명) 콤보에서 고른 값은 모델의 mobile_slot_edits 만 바꾸고, '저장' 을 눌러야 SaveConfig 로 간다.
 */
void draw_mobile_tab(UiModel& model) {
    ImGui::SeparatorText("원격 패널 연결");
    if (!model.mobile_status) {
        ImGui::TextUnformatted("휴대폰 패널 상태를 기다리는 중입니다.");
    } else if (!model.mobile_status->running) {
        ImGui::PushTextWrapPos(0);
        text(model.mobile_status->problem);
        ImGui::PopTextWrapPos();
    } else {
        const auto& status = *model.mobile_status;
        auto row = [](const char* label, const std::string& value) {
            ImGui::TextUnformatted(label);
            ImGui::SameLine(160);
            text(value);
        };
        row("휴대폰 주소", status.address);
        row("접속 키", model.mobile_show_key ? status.access_key : std::string(status.access_key.size(), '*'));
        ImGui::SameLine();
        ImGui::Checkbox("키 보기", &model.mobile_show_key);
        row("알림", status.notify);
        row("최근 휴대폰 접속", status.last_access.empty() ? std::string("아직 없음") : status.last_access);
    }

    ImGui::SeparatorText("휴대폰 버튼 (1~5번)");
    ImGui::TextUnformatted("휴대폰 패널에 보일 시퀀스 버튼을 고릅니다. 시퀀스 내용은 시퀀스 탭에서 만들고 고칩니다.");
    const std::string message = model.mobile_slots_text();
    if (!message.empty()) text(message);
    const bool ready = model.buttons_loaded && !model.buttons_load_error;
    ImGui::BeginDisabled(!ready);
    for (int slot = 0; slot < pi::common::kMobileSlotCount; slot++) {
        ImGui::PushID(slot);
        const std::string& chosen = model.mobile_slot_edits.names[static_cast<std::size_t>(slot)];
        bool missing = !chosen.empty() && std::none_of(model.buttons.begin(), model.buttons.end(),
                                                       [&](const SequenceButton& b) { return b.name == chosen; });
        std::string preview = chosen.empty() ? std::string("(비움)") : missing ? "없는 버튼: " + chosen : chosen;
        ImGui::Text("%d번", slot + 1);
        ImGui::SameLine(60);
        ImGui::SetNextItemWidth(320);
        if (ImGui::BeginCombo("##slot", preview.c_str())) {
            if (ImGui::Selectable("(비움)", chosen.empty())) model.set_mobile_slot(slot, "");
            for (std::size_t i = 0; i < model.buttons.size(); i++) {
                ImGui::PushID(static_cast<int>(i));
                const std::string& name = model.buttons[i].name;
                if (ImGui::Selectable(name.c_str(), name == chosen)) model.set_mobile_slot(slot, name);
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
    ImGui::BeginDisabled(model.mobile_slots_save_request != 0);
    if (ImGui::Button("휴대폰 버튼 저장")) model.save_mobile_slots();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!model.mobile_slots_dirty);
    if (ImGui::Button("되돌리기")) model.revert_mobile_slots();
    ImGui::EndDisabled();
    ImGui::EndDisabled();
}

// draw_battle_tab 은 전투 탭(전투 입력 설정·최소 포만감·수동 상태 버튼)입니다.
/*
 * (앱으로서 설명) 전투 탭. 전투(게임의 턴/실시간 전투 화면)에서 자동으로 할 입력을 정한다:
 *   시작 시퀀스, 대상별 '앞쪽 거리'(조준점을 적 부대에서 내 쪽으로 당길 px)와 '속도 측정 화살표(ms)'(이동 속도를 모를 때 한 번 누르는 시간),
 *   대상별 공격·시점 복귀 시퀀스, 퇴각 3단계(메뉴 열기/선택/확인)와 단계 간격.
 *   아래 '최소 포만감'은 자동 사냥 켜기 때 함께 보내는 값이고, 귓속말/사망 버튼은 사람이 상태를 표시하는 토글이다.
 * (언어/문법 설명) auto& fields : 참조로 받아 InputText 가 model.battle_targets 의 원소를 직접 고치게 한다(auto 만 쓰면 복사본을 고친다).
 */
// kHsvKeys 는 모드 버튼 옆 한 줄에 놓는 HSV 범위 칸(키·짧은 이름)입니다.
// 사냥터마다 가장 자주 바꾸는 값이라 접힌 상세 설정이 아니라 모드 버튼 옆에 바로 둔다.
constexpr std::pair<const char*, const char*> kHsvKeys[] = {{"h_min", "H최소"}, {"h_max", "H최대"}, {"s_min", "S최소"},
                                                           {"s_max", "S최대"}, {"v_min", "V최소"}, {"v_max", "V최대"}};

// draw_color_field 는 색상 식별 설정 칸 하나(숫자 입력칸 또는 체크박스)를 그립니다.
// 칸 모양과 이름·단위를 공용 표(common::kColorFields)에서 읽어, 칸을 더해도 화면 코드를 고치지 않게 한다.
void draw_color_field(UiModel& model, const common::ColorField& field) {
    const std::string label = std::string(field.label) + (field.unit[0] ? std::string(" (") + field.unit + ")" : "") + "##" + field.key;
    if (field.kind == common::ColorFieldKind::Toggle) {
        ImGui::Checkbox(label.c_str(), &model.color_toggles[field.key]);
        return;
    }
    ImGui::SetNextItemWidth(80);
    ImGui::InputText(label.c_str(), &model.color_texts[field.key]);
}

// draw_battle_mode 는 전투 탭 맨 위의 전투 모드 전환·HSV 입력·색상 상세 설정·이동 시간 표입니다.
// 1번(HP바 식별)·2번(색상 식별) 중 하나만 쓰므로 라디오 버튼으로 두고, 바꾸면 바로 저장해 다음 전투부터 적용한다.
void draw_battle_mode(UiModel& model) {
    ImGui::SeparatorText("전투 모드");
    if (ImGui::RadioButton("1번 HP바 식별", !model.battle_color_mode) && model.battle_color_mode) model.set_battle_mode(false);
    ImGui::SameLine();
    if (ImGui::RadioButton("2번 색상 식별", model.battle_color_mode) && !model.battle_color_mode) model.set_battle_mode(true);
    ImGui::SameLine();
    ImGui::TextUnformatted("|  HSV");
    for (const auto& [key, label] : kHsvKeys) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(42);
        ImGui::InputText((std::string("##") + key).c_str(), &model.color_texts[key]);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s (OpenCV HSV: H 0~179, S·V 0~255)", label);
    }
    // 범위 가운데 색을 미리 보여 준다(Hue 최소가 최대보다 크면 179→0 으로 넘어가는 범위의 가운데).
    auto number = [&](const char* key, double fallback) {
        try { return std::stod(model.color_texts[key]); } catch (const std::exception&) { return fallback; }
    };
    const double h_min = number("h_min", 140), h_max = number("h_max", 160);
    const double hue = h_min <= h_max ? (h_min + h_max) / 2 : std::fmod((h_min + h_max + 180) / 2, 180.0);
    float r = 0, g = 0, b = 0;
    ImGui::ColorConvertHSVtoRGB(static_cast<float>(hue / 180.0),
                                static_cast<float>((number("s_min", 150) + number("s_max", 255)) / 2 / 255.0),
                                static_cast<float>((number("v_min", 130) + number("v_max", 255)) / 2 / 255.0), r, g, b);
    ImGui::SameLine();
    ImGui::ColorButton("##hsv_preview", ImVec4(r, g, b, 1), ImGuiColorEditFlags_NoTooltip, ImVec2(20, 20));
    ImGui::SameLine();
    if (ImGui::Button("색상 설정 저장")) model.save_color_settings();
    text(model.battle_color_mode ? "색상 식별: 체력바 대신 위 HSV 범위의 단색 스킨으로 몬스터 부대를 찾는다(다음 전투부터)"
                                 : "HP바 식별: 적 체력바로 몬스터를 찾는다(기존 방식)");
    if (ImGui::TreeNode("색상 식별 상세 설정")) {
        const char* section = "";
        for (const auto& field : common::kColorFields) {
            const bool hsv = std::any_of(std::begin(kHsvKeys), std::end(kHsvKeys),
                                         [&](const auto& item) { return std::string_view(item.first) == field.key; });
            if (hsv) continue;  // HSV 범위는 모드 버튼 옆 칸에서 고친다
            if (std::string_view(section) != field.section) {
                section = field.section;
                ImGui::SeparatorText(section);
            }
            draw_color_field(model, field);
        }
        if (ImGui::Button("색상 설정 저장##detail")) model.save_color_settings();
        ImGui::SameLine();
        if (ImGui::Button("기본값 복원")) model.reset_color_fields();
        ImGui::SameLine();
        ImGui::TextUnformatted("복원은 입력칸만 바꾼다 · 저장해야 적용");
        ImGui::TreePop();
    }
    if (ImGui::TreeNode("패턴별 카메라 이동 시간 (색상 식별)")) {
        static const char* directions[] = {"3시", "6시", "9시", "12시"};
        static const char* orders[] = {"첫 번째", "두 번째", "세 번째"};
        static const char* horizontal[] = {"없음", "LEFT", "RIGHT"};
        static const char* vertical[] = {"없음", "UP", "DOWN"};
        bool changed = false;
        ImGui::SetNextItemWidth(80);
        changed |= ImGui::Combo("아군 방향", &model.profile_me, directions, 4);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80);
        changed |= ImGui::Combo("대상 방향", &model.profile_target, directions, 4);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        changed |= ImGui::Combo("공격 순번", &model.profile_order, orders, 3);
        if (changed) model.load_profile_fields();
        ImGui::SetNextItemWidth(80);
        ImGui::Combo("##h_arrow", &model.profile_h_arrow, horizontal, 3);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::InputText("가로 이동 (ms)", &model.profile_h_ms_text);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80);
        ImGui::Combo("##v_arrow", &model.profile_v_arrow, vertical, 3);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(70);
        ImGui::InputText("세로 이동 (ms)", &model.profile_v_ms_text);
        text(model.profile_stats_text());
        ImGui::Checkbox("자동 학습 활성화 (색상 설정 저장으로 적용)", &model.color_toggles["profile_learning"]);
        if (ImGui::Button("현재 값 저장")) model.save_camera_profile();
        ImGui::SameLine();
        if (ImGui::Button("이 칸 초기화")) model.reset_camera_profiles(false);
        ImGui::SameLine();
        if (ImGui::Button("학습 데이터 초기화")) model.reset_camera_profiles(true);
        ImGui::TreePop();
    }
}

void draw_battle_tab(UiModel& model) {
    text(model.battle_detail_text());
    if (model.battle_data) draw_battle_mode(model);
    ImGui::SeparatorText("전투 입력 설정");
    if (!model.battle_data) {
        ImGui::TextUnformatted("전투 입력 설정을 기다리는 중");
    } else {
        ImGui::TextUnformatted("전투 시작 시퀀스 1");
        for (int side : {3, 6, 9, 12}) {
            ImGui::SameLine();
            const auto label = std::to_string(side) + "시";
            if (button(label)) model.open_battle_edit("시작 1 · " + label, "/opening/" + std::to_string(side));
        }
        if (ImGui::Button("전투 시작 시퀀스 2")) model.open_battle_edit("전투 시작 시퀀스 2", "/start");
        ImGui::SetNextItemWidth(80);
        ImGui::InputText("HP바 아래 몬스터 중심 (노트북 px, HP바 식별)", &model.hp_offset_text);
        ImGui::SetNextItemWidth(80);
        ImGui::InputText("##scale_x", &model.scale_x_text);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80);
        ImGui::InputText("미니맵 1px → 화면 px (가로·세로)", &model.scale_y_text);
        ImGui::SetNextItemWidth(80);
        ImGui::InputText("흰 사각형 안쪽 여유 (%)", &model.view_margin_text);
        ImGui::SetNextItemWidth(80);
        ImGui::InputText("아군 위치 맵 중앙 보정 (미니맵 px, HP바 식별)", &model.ally_center_text);
        if (ImGui::BeginTable("battle_inputs", 5, ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("앞쪽 거리 (노트북 px)");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("속도 측정 화살표 (ms)");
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

// draw_log 는 로그 창입니다. 새 줄이 오면 맨 아래로 내린다.
// (개발지식을 위한 설명) BeginChild 는 스크롤 가능한 하위 영역. 새 줄이 생겼을 때만(serial 비교) SetScrollHereY(1.0) 로 맨 아래로 내려, 사용자가 위로 스크롤해 읽는 중에는 방해하지 않는다.
void draw_log(UiModel& model) {
    if (ImGui::BeginChild("log", ImVec2(0, 0), true)) {
        for (const auto& line : model.log_lines) text(line);
        if (model.log_drawn_serial != model.log_serial) {
            ImGui::SetScrollHereY(1.0f);
            model.log_drawn_serial = model.log_serial;
        }
    }
    ImGui::EndChild();
}

// draw_button_edit 는 시퀀스 버튼 편집 창입니다(Python '시퀀스 버튼 편집' Toplevel).
/*
 * (앱으로서 설명) 시퀀스 버튼 편집 창: 버튼 이름 + 편집기 + [버튼 변경사항 저장]. 저장 요청 후 답이 올 때까지 저장 버튼을 비활성화한다.
 * (개발지식을 위한 설명) Begin(제목, &open) 에 bool 주소를 주면 창에 X 버튼이 생기고, 누르면 ImGui 가 open 을 false 로 바꾼다.
 *   ImGuiCond_Appearing 은 '창이 처음 나타날 때만 크기 적용'(이후 사용자가 조절한 크기 유지).
 */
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
// (개발지식을 위한 설명) 제목이 편집 대상마다 바뀌지만 '###battle_edit' 로 같은 창 id 를 유지해 위치·크기가 이어진다.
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

// draw_input_tab 은 입력 설정 탭(입력 종류별 우선순위와 시퀀스 편집)입니다.
/*
 * (앱으로서 설명) 블루투스로 나가는 입력은 한 번에 하나만 실행된다. 겹치면 우선순위가 큰 입력이 실행 중인 작은 입력을 취소하고
 *   바로 이어서 실행되고, 같거나 작으면 기다린다. 퇴각은 9 로 고정이다. 시퀀스는 출처에 따라 여기·전투 탭에서 고친다.
 */
void draw_input_tab(UiModel& model) {
    if (!model.input_settings) {
        ImGui::TextUnformatted("입력 설정을 기다리는 중입니다.");
        return;
    }
    ImGui::TextUnformatted("우선순위가 큰 입력이 실행 중인 작은 입력을 취소하고 먼저 실행됩니다. 같으면 먼저 온 입력이 끝날 때까지 기다립니다.");
    if (ImGui::Button("우선순위 저장")) model.save_input_priorities();
    ImGui::SameLine();
    if (ImGui::Button("우선순위 기본값")) model.reset_input_priorities();
    if (ImGui::BeginTable("input_settings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("입력", ImGuiTableColumnFlags_WidthFixed, 200);
        ImGui::TableSetupColumn("우선순위", ImGuiTableColumnFlags_WidthFixed, 180);
        ImGui::TableSetupColumn("시퀀스");
        ImGui::TableHeadersRow();
        for (const auto& info : common::kInputKinds) {
            ImGui::PushID(info.key);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(info.label);
            ImGui::TableNextColumn();
            if (info.kind == common::InputKind::Retreat) {
                ImGui::TextUnformatted("9 (고정)");
            } else {
                int& value = model.input_priority_edits[info.kind];
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::SliderInt("##priority", &value, common::kMinInputPriority, common::kMaxInputPriority);
            }
            ImGui::TableNextColumn();
            switch (info.source) {
                case common::SequenceSource::Settings:
                    if (ImGui::SmallButton("편집")) model.open_input_edit(info.kind);
                    if (*info.note) {
                        ImGui::SameLine();
                        ImGui::TextUnformatted(info.note);
                    }
                    break;
                case common::SequenceSource::SatietyFile:
                    if (ImGui::SmallButton("편집")) model.open_input_edit(info.kind);
                    ImGui::SameLine();
                    ImGui::TextUnformatted(info.note);
                    break;
                case common::SequenceSource::ReconnectFiles:
                    if (model.input_reconnect_paths.empty()) {
                        ImGui::TextUnformatted("재접속 설정(reconnect.json) 없음");
                        break;
                    }
                    for (int i = 0; i < static_cast<int>(model.input_reconnect_paths.size()); i++) {
                        if (i) ImGui::SameLine();
                        std::string label = "편집 " + std::to_string(i + 1);
                        if (ImGui::SmallButton(label.c_str())) model.open_input_edit(info.kind, i);
                    }
                    break;
                case common::SequenceSource::BattleTab:
                case common::SequenceSource::Generated: ImGui::TextUnformatted(info.note); break;
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// draw_reconnect_tab 은 재접속 탭(주기적 재접속 사용·주기·시퀀스 파일·스크립트·단계 사이 대기)입니다.
/*
 * (앱으로서 설명) 재접속 흐름: 시퀀스 1(로그아웃) → 사진 전 대기 → 로그인 화면 사진 → 스크립트 → 시퀀스 2 전 대기 → 시퀀스 2(로그인).
 *   상대 경로는 pi 디렉터리 기준이다. 시퀀스 파일의 내용은 '편집'으로 고치고(저장된 경로의 파일), 설정은 '재접속 설정 저장'으로 적용한다.
 */
void draw_reconnect_tab(UiModel& model) {
    text(model.has_view ? model.view.reconnect : std::string("재접속 상태를 기다리는 중입니다."));
    if (!model.reconnect_settings) {
        ImGui::TextUnformatted("재접속 설정을 기다리는 중입니다.");
        return;
    }
    ImGui::Checkbox("주기적 재접속 사용", &model.reconnect_enabled);
    auto field = [](const char* label, const char* id, std::string& value, float width) {
        ImGui::TextUnformatted(label);
        ImGui::SameLine(220);
        ImGui::SetNextItemWidth(width);
        ImGui::InputText(id, &value);
    };
    field("재접속 주기 (초)", "##reconnect_interval", model.reconnect_interval_text, 120);
    ImGui::SeparatorText("1. 시퀀스 1 (로그아웃)");
    field("시퀀스 1 파일", "##reconnect_sequence_1", model.reconnect_sequence_1, 520);
    ImGui::SameLine();
    if (ImGui::Button("편집##reconnect_edit_1")) model.open_input_edit(common::InputKind::Reconnect, 0);
    field("사진 전 대기 (초)", "##reconnect_photo_delay", model.reconnect_photo_delay_text, 120);
    ImGui::SeparatorText("2. 로그인 화면 사진 → 스크립트");
    ImGui::TextUnformatted("스크립트 명령 (한 줄에 인자 하나, ./ ·../ 로 시작하면 pi 디렉터리 기준, 사진은 logs/reconnect/ 에 저장된 뒤 실행)");
    ImGui::InputTextMultiline("##reconnect_command", &model.reconnect_command_text,
                              ImVec2(-FLT_MIN, ImGui::GetTextLineHeightWithSpacing() * 4));
    ImGui::SeparatorText("3. 시퀀스 2 (로그인)");
    field("시퀀스 2 전 대기 (초)", "##reconnect_login_delay", model.reconnect_login_delay_text, 120);
    field("시퀀스 2 파일", "##reconnect_sequence_2", model.reconnect_sequence_2, 520);
    ImGui::SameLine();
    if (ImGui::Button("편집##reconnect_edit_2")) model.open_input_edit(common::InputKind::Reconnect, 1);
    ImGui::Spacing();
    if (ImGui::Button("재접속 설정 저장")) model.save_reconnect_settings();
    ImGui::SameLine();
    ImGui::TextUnformatted("파일 경로를 바꿨으면 저장한 뒤 '편집'을 누르세요(편집은 저장된 경로의 파일을 엽니다).");
}

// draw_input_edit 는 입력 설정 탭의 시퀀스 편집 창입니다.
// (개발지식을 위한 설명) 전투 편집 창처럼 '###input_edit' 로 같은 창 id 를 유지해 대상이 바뀌어도 위치·크기가 이어진다.
void draw_input_edit(UiModel& model) {
    if (!model.input_session) return;
    bool open = true;
    ImGui::SetNextWindowSize(ImVec2(780, 560), ImGuiCond_Appearing);
    std::string title = model.input_session->title + "###input_edit";
    if (ImGui::Begin(title.c_str(), &open)) {
        auto& session = *model.input_session;
        if (session.kind == common::InputKind::HunterClick)
            ImGui::TextUnformatted("goto 에 target 을 적으면 실행 때 고른 몬스터 좌표로 바뀝니다.");
        draw_sequence_editor(model, session.editor, false);
        if (ImGui::Button("적용 및 저장")) model.save_input_edit();
        if (common::input_kind_info(session.kind).source == common::SequenceSource::Settings) {
            ImGui::SameLine();
            if (ImGui::Button("기본값으로")) model.reset_input_edit();
        }
    }
    ImGui::End();
    if (!open) model.close_input_edit();
}

// draw_popups 는 쌓인 알림 중 맨 앞 하나를 모달 창으로 보입니다(Python messagebox 대신).
/*
 * (앱으로서 설명) 오류·안내 알림을 한 번에 하나씩 모달(뒤 창 조작 불가)로 보인다. 확인(또는 Enter)으로 닫으면 다음 알림이 뜬다.
 * (개발지식을 위한 설명) ImGui 팝업은 OpenPopup 으로 '열기 요청' 후 BeginPopupModal 이 true 인 동안 내용을 그린다.
 *   오류면 PushStyleColor 로 글자색을 붉게 바꾸고 Pop 으로 되돌린다(스타일 스택).
 */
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
// (언어/문법 설명) 플래그를 비트 OR(|)로 합친다. 각 플래그는 서로 다른 비트 하나인 정수 상수다.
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

/*
 * (앱으로서 설명) 매 프레임 메인 화면 전체를 그리는 최상위 함수. 편집 창이 열려 있으면(session_open) 메인 창 전체를
 *   BeginDisabled 로 비활성화해, 편집 중에 다른 버튼을 누르는 일을 막는다(Python 의 grab_set 과 같은 효과).
 * (개발지식을 위한 설명) 탭은 BeginTabBar/BeginTabItem 으로 만든다. 선택된 탭의 함수만 실행되므로, 안 보이는 탭은 그리기 비용이 없다.
 *   로그 창 높이(8줄)를 남기기 위해 탭 영역을 BeginChild("tabs", (0, -log_height)) 로 만든다(음수 높이 = 끝에서 그만큼 남김).
 *   떠 있는 창(편집·팝업)은 메인 창 End 이후에 별도로 그린다.
 */
void draw_main_window(UiModel& model) {
    if (begin_fullscreen("##main")) {
        ImGui::BeginDisabled(model.session_open());
        text(model.status_text());
        if (button(model.toggle_text() + "###toggle")) model.toggle_hunt();
        ImGui::SameLine();
        if (ImGui::Button("전체 입력 중단")) model.stop_inputs();
        ImGui::SameLine();
        if (ImGui::Button("14번 거절 테스트")) model.test_rejection14();
        ImGui::SameLine();
        if (ImGui::Button("셔플 시작 / 중지")) model.toggle_shuffle();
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
                if (ImGui::BeginTabItem("입력 설정")) {
                    draw_input_tab(model);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("재접속")) {
                    draw_reconnect_tab(model);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("휴대폰")) {
                    draw_mobile_tab(model);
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
    draw_input_edit(model);
    draw_popups(model);
}

// (앱으로서 설명) sh start_pi.sh --sequence-builder 로 띄우는 단독 창. 실행 버튼 없이 시퀀스 JSON 을 만들고 저장만 한다.
void draw_builder_window(UiModel& model) {
    if (begin_fullscreen("##builder")) draw_sequence_editor(model, model.free_editor, false);
    ImGui::End();
    draw_popups(model);
}

}  // namespace pi::ui
