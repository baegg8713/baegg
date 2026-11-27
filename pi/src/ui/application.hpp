/*
 * [파일 개요] ui/application.hpp
 * (앱으로서 설명) pi_app 의 "화면"을 띄우는 진입점 선언이다. main.cpp 가 App(엔진)을 만든 뒤 이 Application 을 만들고,
 *   메인 스레드에서 run() 을 부른다. 창에는 연결·보정·시퀀스·전투·노트북 화면 탭과 로그 창이 있고(views.cpp), 창을 닫으면 앱 전체가 끝난다.
 *   --sequence-builder 옵션이면 같은 클래스가 "시퀀스 만들기" 창 하나만 띄운다(UiOptions::Mode).
 * (개발지식을 위한 설명) UI 계층은 다른 계층(decide·state·adapters)의 헤더를 include 하지 않는다(tools/check_layers.cmake 가 검사).
 *   오직 bus::Bus 로 메시지를 받고(구독), 버튼을 누르면 명령 메시지를 publish 한다. 이렇게 하면 UI 를 빼고(PI_BUILD_UI=OFF)
 *   엔진만 돌릴 수 있고, UI 를 테스트할 때도 버스만 있으면 된다.
 * (언어/문법 설명) 이 헤더는 SDL·ImGui 헤더를 전혀 include 하지 않는다. 구현을 숨기는 PImpl(Pointer to implementation) 기법을 쓰기 때문이다(아래 Impl).
 */
// 화면 프로그램(Dear ImGui + SDL2 + OpenGL3)의 진입점입니다(Python ui.Application·sequence_builder.py 대신).
// UI 는 다른 계층을 모르고 버스 메시지만 주고받는다: 구독한 메시지로 상태를 알고, 버튼은 명령 메시지로 바꾼다.
#pragma once  // (언어/문법 설명) 같은 헤더가 한 번역 단위에 두 번 include 되어도 한 번만 읽게 하는 컴파일러 지시어(include guard 대용).

#include <memory>
#include <string>

#include "bus/bus.hpp"

namespace pi::ui {  // (언어/문법 설명) C++17 중첩 네임스페이스 축약. namespace pi { namespace ui { 와 같다.

// UiOptions 는 화면 프로그램 설정입니다.
// 글꼴·시퀀스 폴더처럼 설치마다 다른 값을 조립 지점(app)이 정하게 하려고 둔다.
/*
 * (앱으로서 설명) 화면 프로그램의 설정 묶음. main.cpp 가 글꼴 경로·시퀀스 폴더·모드(메인/시퀀스 편집기)를 채워 넘긴다.
 *   테스트(tests/ui/test_application_smoke.cpp)는 headless=true, max_frames 로 창 없이 몇 프레임만 돌린다.
 * (개발지식을 위한 설명) "설정은 바깥(조립 지점)이 정하고 부품은 받기만 한다"는 의존성 주입의 가장 단순한 형태다.
 * (언어/문법 설명) 멤버 선언에 '= 값' 을 붙이는 것을 기본 멤버 초기화(default member initializer)라 한다.
 *   UiOptions{} 로 만들면 적힌 기본값이 들어간다. struct 는 기본 접근 지정이 public 인 class 다.
 */
struct UiOptions {
    // font_path 는 한글 글꼴 파일입니다(없으면 ImGui 기본 글꼴로 띄우고 로그를 남긴다. 한글은 '?' 로 보인다).
    std::string font_path = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
    // sequence_dir 는 시퀀스 JSON 기본 폴더(pi/)입니다. 편집기 경로 입력의 기본값이자 상대 경로 기준이다.
    std::string sequence_dir;

    // Mode 는 띄울 화면입니다. SequenceBuilder 는 실행 없는 시퀀스 편집기 하나(Python sequence_builder.py)다.
    enum class Mode { Main, SequenceBuilder };  // (언어/문법 설명) enum class: 범위 있는 열거형. Mode::Main 처럼 이름을 붙여 쓰고 int 로 암묵 변환되지 않는다.
    Mode mode = Mode::Main;

    // GlProfile 은 OpenGL 컨텍스트 종류입니다. Auto 면 환경 변수 PI_UI_GL(desktop|gles)을 보고, 없으면 desktop 3.0 → GLES 3.0 순서로 시도한다.
    // Pi OS 는 드라이버·세션(X11·Wayland·KMS)에 따라 desktop GL 이 안 될 수 있어 실행 중에 고른다.
    enum class GlProfile { Auto, Desktop, Gles };
    GlProfile gl = GlProfile::Auto;

    float font_size = 18.0f;  // (언어/문법 설명) 18.0f 의 f 접미사는 double 이 아닌 float 리터럴이라는 뜻.
    // headless 면 창을 만들지 않고 메시지 처리와 ImGui 프레임 구성만 한다(그리지 않음). 창 생성이 실패해도 이 모드로 바뀐다.
    bool headless = false;
    // max_frames 가 0 보다 크면 그 프레임 수만큼 돌고 끝난다(스모크 테스트용).
    int max_frames = 0;
};

// Application 은 메인 창 하나를 띄우고 메시지를 그리는 화면 프로그램입니다.
// 생성자에서 UI 가 받는 메시지를 모두 구독하므로 조립 단계(bus.dispatch 시작 전)에 만들어야 한다.
/*
 * (앱으로서 설명) 메인 창(또는 시퀀스 편집기 창)을 띄우고, 엔진이 보내는 메시지(UiView, LogLine, CommandReply, 미리보기 JPEG 등)를
 *   그리며, 사용자 조작을 명령 메시지(StartCapture, StartHunting, RunSequence ...)로 바꿔 버스에 보낸다.
 *   창을 닫으면 msg::Shutdown 을 publish 해 엔진·어댑터가 모두 정리되게 한다.
 * (개발지식을 위한 설명) 스레드 구조: run() 은 메인 스레드(렌더 스레드)에서 돈다. 버스 handler 는 엔진 스레드에서 돌기 때문에
 *   UI 상태를 직접 바꾸면 경쟁 조건이 생긴다. 그래서 Inbox(우편함)가 엔진 스레드에서 메시지를 복사해 두고,
 *   렌더 루프가 프레임마다 꺼내(drain) UiModel 에 반영한다. 구독(subscribe)은 dispatch 시작 전에만 해야 하므로
 *   생성자에서 모두 등록하고, 그래서 App::start() 보다 먼저 만들어야 한다.
 * (언어/문법 설명) 복사 생성자·복사 대입을 '= delete' 로 지워 창·GL 자원을 두 객체가 나눠 갖는 실수를 컴파일 오류로 막는다.
 *   소멸자를 헤더에서 선언만 하고 .cpp 에서 '= default' 로 정의하는 이유는 PImpl 때문이다(unique_ptr<Impl> 의 소멸에는 Impl 의 완전한 정의가 필요).
 */
class Application {
public:
    Application(bus::Bus& bus, UiOptions options);  // (언어/문법 설명) bus 는 참조(&)로 받아 빌려 쓰고, options 는 값으로 받아 내부로 move 한다(sink 인자 관용구).
    ~Application();
    Application(const Application&) = delete;  // (언어/문법 설명) = delete: 이 함수를 호출하면 컴파일 오류. 복사 금지.
    Application& operator=(const Application&) = delete;

    // run 은 메인 스레드에서 SDL 이벤트 루프를 돕니다. 창을 닫으면 msg::Shutdown 을 보내고 0 을 돌려준다.
    // 다른 곳에서 Shutdown 이 오면 다시 보내지 않고 끝난다. 창을 만들 수 없으면 headless 로 돌고, 이때도 같은 규칙이다.
    // 창 있는 run 은 한 프로세스에서 한 번만 부른다: ImGui GL 로더가 libGL 을 닫았다 다시 여는 것을 Mesa 가 견디지 못해
    // 같은 프로세스에서 창을 두 번째로 만들면 GL 초기화에서 죽는 것을 확인했다(창 없는 run 은 여러 번 돌려도 된다).
    int run();

    // headless 는 마지막 run 이 창 없이 돌았는지입니다(진단·테스트용).
    // GL 이 없는 환경에서 창 대신 창 없는 모드로 바뀌었는지 확인하게 한다.
    bool headless() const;  // (언어/문법 설명) 끝의 const: 이 멤버 함수는 객체 상태를 바꾸지 않는다는 약속. const 객체에서도 부를 수 있다.

private:
    /*
     * (개발지식을 위한 설명) PImpl 관용구: 구현 세부(SDL 창 포인터, GL 텍스처, ImGui 상태, UiModel)를 .cpp 안의 Impl 에 숨긴다.
     *   헤더를 include 하는 main.cpp 는 SDL/ImGui 헤더 없이 컴파일되고, 구현이 바뀌어도 main.cpp 를 다시 컴파일하지 않아도 된다.
     * (언어/문법 설명) 'struct Impl;' 은 전방 선언(forward declaration)이다. 크기를 몰라도 포인터(unique_ptr)로는 가질 수 있다.
     *   std::unique_ptr 는 단독 소유 스마트 포인터로, Application 이 사라질 때 Impl 을 자동으로 delete 한다(RAII).
     */
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pi::ui
