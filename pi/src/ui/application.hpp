// 화면 프로그램(Dear ImGui + SDL2 + OpenGL3)의 진입점입니다(Python ui.Application·sequence_builder.py 대신).
// UI 는 다른 계층을 모르고 버스 메시지만 주고받는다: 구독한 메시지로 상태를 알고, 버튼은 명령 메시지로 바꾼다.
#pragma once

#include <memory>
#include <string>

#include "bus/bus.hpp"

namespace pi::ui {

// UiOptions 는 화면 프로그램 설정입니다.
// 글꼴·시퀀스 폴더처럼 설치마다 다른 값을 조립 지점(app)이 정하게 하려고 둔다.
struct UiOptions {
    // font_path 는 한글 글꼴 파일입니다(없으면 ImGui 기본 글꼴로 띄우고 로그를 남긴다. 한글은 '?' 로 보인다).
    std::string font_path = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
    // sequence_dir 는 시퀀스 JSON 기본 폴더(pi/)입니다. 편집기 경로 입력의 기본값이자 상대 경로 기준이다.
    std::string sequence_dir;

    // Mode 는 띄울 화면입니다. SequenceBuilder 는 실행 없는 시퀀스 편집기 하나(Python sequence_builder.py)다.
    enum class Mode { Main, SequenceBuilder };
    Mode mode = Mode::Main;

    // GlProfile 은 OpenGL 컨텍스트 종류입니다. Auto 면 환경 변수 PI_UI_GL(desktop|gles)을 보고, 없으면 desktop 3.0 → GLES 3.0 순서로 시도한다.
    // Pi OS 는 드라이버·세션(X11·Wayland·KMS)에 따라 desktop GL 이 안 될 수 있어 실행 중에 고른다.
    enum class GlProfile { Auto, Desktop, Gles };
    GlProfile gl = GlProfile::Auto;

    float font_size = 18.0f;
    // headless 면 창을 만들지 않고 메시지 처리와 ImGui 프레임 구성만 한다(그리지 않음). 창 생성이 실패해도 이 모드로 바뀐다.
    bool headless = false;
    // max_frames 가 0 보다 크면 그 프레임 수만큼 돌고 끝난다(스모크 테스트용).
    int max_frames = 0;
};

// Application 은 메인 창 하나를 띄우고 메시지를 그리는 화면 프로그램입니다.
// 생성자에서 UI 가 받는 메시지를 모두 구독하므로 조립 단계(bus.dispatch 시작 전)에 만들어야 한다.
class Application {
public:
    Application(bus::Bus& bus, UiOptions options);
    ~Application();
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    // run 은 메인 스레드에서 SDL 이벤트 루프를 돕니다. 창을 닫으면 msg::Shutdown 을 보내고 0 을 돌려준다.
    // 다른 곳에서 Shutdown 이 오면 다시 보내지 않고 끝난다. 창을 만들 수 없으면 headless 로 돌고, 이때도 같은 규칙이다.
    // 창 있는 run 은 한 프로세스에서 한 번만 부른다: ImGui GL 로더가 libGL 을 닫았다 다시 여는 것을 Mesa 가 견디지 못해
    // 같은 프로세스에서 창을 두 번째로 만들면 GL 초기화에서 죽는 것을 확인했다(창 없는 run 은 여러 번 돌려도 된다).
    int run();

    // headless 는 마지막 run 이 창 없이 돌았는지입니다(진단·테스트용).
    // GL 이 없는 환경에서 창 대신 창 없는 모드로 바뀌었는지 확인하게 한다.
    bool headless() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pi::ui
