/*
 * [파일 개요] ui/views.hpp
 * (앱으로서 설명) 화면에 무엇이 어디 보이는지(메인 창의 탭, 시퀀스 편집기 창)를 그리는 함수 두 개의 선언.
 *   application.cpp 의 draw() 가 매 프레임 이 중 하나를 부른다.
 * (개발지식을 위한 설명) 즉시 모드 GUI 에서 '그리기 함수'는 상태가 없다. UiModel 을 읽어 위젯을 그리고, 버튼이 눌리면
 *   UiModel 의 메서드를 부른다(그 메서드가 버스에 명령을 publish). 뷰가 상태를 갖지 않으니 재현·테스트가 쉽다.
 */
// ImGui 로 화면 모델을 그리는 함수들입니다(Python ui.py·sequence_editor.py·battle_input_editor.py 의 위젯 배치).
// 그리기는 상태를 갖지 않고 UiModel 을 읽고 버튼마다 UiModel 메서드를 부르기만 해, 동작은 모델 테스트로 확인하고 여기서는 배치만 다룹니다.
// ImGui 프레임 안(NewFrame 과 Render 사이)에서 메인 스레드만 부른다.
#pragma once

#include <cstdint>

#include "ui/model.hpp"

namespace pi::ui {

// draw_main_window 는 통합 앱 메인 창(상단 상태·탭·로그 창)과 편집 창·알림 창을 그립니다.
// (언어/문법 설명) model 은 non-const 참조(버튼이 모델을 바꿀 수 있음).
void draw_main_window(UiModel& model);

// draw_builder_window 는 시퀀스 만들기(실행 없는 편집기 하나) 창을 그립니다(Python sequence_builder.py).
// BLE·캡처 없이 시퀀스 JSON 만 만드는 단독 실행 모드다.
void draw_builder_window(UiModel& model);

}  // namespace pi::ui
