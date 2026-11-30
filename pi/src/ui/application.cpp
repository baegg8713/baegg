/*
 * [파일 개요] ui/application.cpp
 * (앱으로서 설명) 화면 프로그램의 본체. SDL2 로 창을 열고 OpenGL 컨텍스트를 만든 뒤, Dear ImGui 로 매 프레임 화면을 다시 그린다.
 *   프레임마다 순서: SDL 이벤트 처리 → 우편함(Inbox)의 메시지를 UiModel 에 반영 → 미리보기 텍스처 갱신 → ImGui 로 창 그리기 → 화면 교체.
 *   창을 만들 수 없는 환경(GL 드라이버 없음, 테스트)에서는 headless 루프로 같은 그리기 코드를 "그리지 않고" 돌린다.
 * (개발지식을 위한 설명) 세 라이브러리의 역할 분담:
 *   - SDL2: 운영체제 창·키보드/마우스 이벤트·GL 컨텍스트 생성(플랫폼 계층).
 *   - OpenGL(또는 GLES): GPU 로 실제 삼각형/텍스처를 그리는 API(렌더러 계층).
 *   - Dear ImGui: 즉시 모드(immediate-mode) GUI. 위젯 객체를 만들어 두지 않고, 매 프레임 "버튼을 그려라" 함수를 불러
 *     그 반환값(눌렸는가)으로 입력을 처리한다. 화면 상태는 우리 쪽(UiModel)이 갖고 ImGui 는 그것을 그릴 뿐이다.
 *   ImGui 의 backends/imgui_impl_sdl2 · imgui_impl_opengl3 는 ImGui 와 SDL/GL 을 잇는 공식 어댑터다.
 */
#include "ui/application.hpp"

#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// (개발지식을 위한 설명) 아래 다섯 줄은 외부 라이브러리 헤더다. CMake 의 pkg_check_modules(SDL2/IMGUI) 가 include 경로를 잡아 준다.
#include <SDL.h>
#include <SDL_opengl.h>
#include <backends/imgui_impl_opengl3.h>
#include <backends/imgui_impl_sdl2.h>
#include <imgui.h>

#include "messages/storage.hpp"
#include "ui/inbox.hpp"
#include "ui/model.hpp"
#include "ui/preview.hpp"
#include "ui/views.hpp"

namespace pi::ui {

namespace {  // (언어/문법 설명) 이름 없는 네임스페이스: 안의 이름은 이 .cpp 안에서만 보인다(내부 링크, 다른 파일과 이름 충돌 방지).

// kMainWindowWidth·Height 는 메인 창 처음 크기입니다(Python root.geometry('1060x820')).
constexpr int kMainWindowWidth = 1060;  // (언어/문법 설명) constexpr: 컴파일 시점 상수. k 접두어는 상수라는 이 코드베이스의 명명 관습.
constexpr int kMainWindowHeight = 820;

// kBuilderWindowWidth·Height 는 시퀀스 만들기 창 처음 크기입니다(Python 860x520: 편집 목록 12줄과 버튼 줄이 들어가는 크기).
constexpr int kBuilderWindowWidth = 860;
constexpr int kBuilderWindowHeight = 520;

// kIdleWaitMs 는 입력이 없을 때 이벤트를 기다리는 최대 시간(ms)입니다.
// 버스 메시지는 SDL 이벤트를 깨우지 않으므로, 이 간격(약 30Hz)으로 우편함을 확인해 화면을 갱신한다. Pi 의 CPU 를 아끼려고 계속 돌지 않는다.
constexpr int kIdleWaitMs = 33;

// GlChoice 는 시도할 GL 컨텍스트 하나입니다(속성과 그에 맞는 GLSL 버전 문자열).
// (개발지식을 위한 설명) GLSL 은 GPU 셰이더 언어다. desktop GL 3.0 은 '#version 130', GLES 3.0 은 '#version 300 es' 를 써야 ImGui 셰이더가 컴파일된다.
struct GlChoice {
    bool gles = false;
    const char* glsl = "#version 130";  // (언어/문법 설명) const char*: 바꿀 수 없는 문자 배열(문자열 리터럴)을 가리키는 포인터.
};

// gl_choices 는 옵션·환경 변수에 따라 시도할 GL 컨텍스트 순서를 정합니다.
// Pi 의 드라이버·세션에 따라 desktop GL 이 안 될 수 있어 실행 중에 GLES 로 넘어간다.
/*
 * (앱으로서 설명) Pi 에서 어떤 GL 로 창을 열지 후보 순서를 정한다. 기본(Auto)은 desktop 먼저, 실패하면 GLES.
 *   PI_UI_GL=gles|desktop 환경 변수로 강제할 수 있다(ARCHITECTURE.md §12).
 * (언어/문법 설명) 'return {desktop};' 처럼 중괄호 목록으로 vector 를 바로 만들어 돌려준다(initializer_list 생성자).
 *   switch 에 default 없이 모든 enum 값을 적어 두면, 나중에 값이 늘었을 때 컴파일러(-Wall)가 누락을 경고한다.
 */
std::vector<GlChoice> gl_choices(UiOptions::GlProfile profile) {
    if (profile == UiOptions::GlProfile::Auto) {
        const char* env = std::getenv("PI_UI_GL");  // (언어/문법 설명) std::getenv: 환경 변수 값(없으면 nullptr). std::strcmp 는 C 문자열 비교(같으면 0).
        if (env && std::strcmp(env, "gles") == 0) profile = UiOptions::GlProfile::Gles;
        else if (env && std::strcmp(env, "desktop") == 0) profile = UiOptions::GlProfile::Desktop;
    }
    const GlChoice desktop{false, "#version 130"};
    const GlChoice gles{true, "#version 300 es"};
    switch (profile) {
        case UiOptions::GlProfile::Desktop: return {desktop};
        case UiOptions::GlProfile::Gles: return {gles};
        case UiOptions::GlProfile::Auto: break;
    }
    return {desktop, gles};
}

// set_gl_attributes 는 SDL 이 만들 GL 컨텍스트 속성을 정합니다(desktop 3.0 또는 GLES 3.0).
// (개발지식을 위한 설명) SDL_GL_SetAttribute 는 '다음에 만들 컨텍스트'의 속성을 정한다. 2D UI 만 그리므로 깊이·스텐실 버퍼는 0, 깜빡임 방지를 위해 더블 버퍼는 켠다.
void set_gl_attributes(const GlChoice& choice) {
    SDL_GL_ResetAttributes();
    if (choice.gles) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    } else {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    }
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
}

}  // namespace

// Impl 은 Application 의 내부 상태입니다(SDL·GL·ImGui 자원과 화면 모델).
// 헤더가 SDL·ImGui 를 include 하지 않게 해, 조립 지점(app)이 화면 라이브러리 헤더 없이 UI 를 만들게 한다.
/*
 * (앱으로서 설명) 화면 프로그램이 실제로 들고 있는 모든 것: 버스 참조, 우편함(Inbox), 화면 모델(UiModel),
 *   SDL 창·GL 컨텍스트, 미리보기(노트북 화면 JPEG)를 올린 GL 텍스처.
 * (개발지식을 위한 설명) 멤버 선언 순서가 중요하다. 생성자 초기화 목록은 '선언 순서'대로 실행되므로
 *   options 가 inbox·model 보다 먼저 선언되어 있어야 model(bus_ref, options.sequence_dir) 가 이미 채워진 options 를 쓴다.
 *   Inbox 는 생성자에서 버스 구독을 등록하므로 Impl 이 만들어지는 시점(= Application 생성 시점)이 곧 구독 시점이다.
 * (언어/문법 설명) 'Application::Impl' 은 헤더에서 전방 선언한 중첩 struct 의 정의다.
 *   ': bus(bus_ref), options(std::move(options_value)), ...' 는 멤버 초기화 목록. 참조 멤버(bus::Bus& bus)는 반드시 여기서 초기화해야 한다.
 */
struct Application::Impl {
    Impl(bus::Bus& bus_ref, UiOptions options_value)
        : bus(bus_ref), options(std::move(options_value)), inbox(bus_ref), model(bus_ref, options.sequence_dir) {
        bus.subscribe<msg::RejectionAlarm>([this](const auto&) { ++alarms; });
    }
    std::atomic<unsigned> alarms{0};
    SDL_AudioDeviceID audio = 0;
    void queue_alarm() {
        if (!audio) {
            SDL_AudioSpec spec{};
            spec.freq = 22050;
            spec.channels = 1;
            spec.samples = 512;
            spec.format = AUDIO_S16SYS;
            if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0)
                audio = SDL_OpenAudioDevice(nullptr, 0, &spec, nullptr, 0);
            if (!audio) { log(std::string("거절 알림음 장치 오류 · ") + SDL_GetError()); return; }
            SDL_PauseAudioDevice(audio, 0);
        }
        std::vector<Sint16> sound(3 * 6000);
        for (int beat = 0; beat < 3; ++beat)
            for (int i = 0; i < 3300; ++i)
                sound[beat * 6000 + i] = static_cast<Sint16>(6000 * std::sin(i * (2 * 3.14159265 * 880 / 22050)));
        if (SDL_QueueAudio(audio, sound.data(), sound.size() * sizeof(Sint16)) != 0)
            log(std::string("거절 알림음 재생 오류 · ") + SDL_GetError());
    }

    bus::Bus& bus;  // (언어/문법 설명) 참조 멤버: 버스는 App 이 소유하고 UI 는 빌려 쓴다. 참조라 다른 버스로 바꿀 수 없다.
    UiOptions options;
    Inbox inbox;
    UiModel model;
    bool headless = false;

    SDL_Window* window = nullptr;  // (언어/문법 설명) SDL 은 C 라이브러리라 원시 포인터로 자원을 준다. 정리는 close_window 가 직접 한다.
    SDL_GLContext gl_context = nullptr;
    const char* glsl = nullptr;
    GLuint preview_texture = 0;  // (개발지식을 위한 설명) GL 텍스처는 GPU 메모리에 있는 이미지이고, 프로그램은 정수 이름(id)으로만 가리킨다. 0 은 '없음'.
    PreviewTexture preview;
    std::uint64_t uploaded_serial = 0;  // (개발지식을 위한 설명) 마지막으로 올린 미리보기 번호. model.preview_serial 과 같으면 새 JPEG 가 없으므로 다시 풀지 않는다.
    bool preview_wanted = false;

    // log 는 UI 기반 자원(창·글꼴) 문제를 로그 창과 application.log 에 남깁니다.
    // (앱으로서 설명) UI 자신의 오류도 다른 계층과 같은 LogLine 메시지로 보내, 로그 창과 logs/application.log 에 함께 남게 한다.
    void log(const std::string& text) { bus.publish(msg::LogLine{text, "ui"}); }

    // open_window 는 SDL 창과 GL 컨텍스트를 만듭니다. 실패하면 false(만든 것은 모두 정리한다).
    /*
     * (앱으로서 설명) 창 제목·크기를 모드에 따라 고르고, GL 후보를 차례로 시도해 창+컨텍스트를 만든다.
     *   모두 실패하면 false 를 돌려주고 run() 이 headless 로 바꾼다(앱은 화면 없이도 계속 동작).
     * (개발지식을 위한 설명) 실패 경로마다 이미 만든 자원(창)을 즉시 정리한다. C API 를 쓸 때는 이렇게 '부분 실패 정리'를 손으로 해야 한다.
     *   SDL_GL_SetSwapInterval(1) 은 수직동기(VSync): 모니터 주사율에 맞춰 교체해 화면 찢김과 불필요한 CPU 사용을 줄인다.
     * (언어/문법 설명) 'for (const GlChoice& choice : gl_choices(...))' 는 범위 기반 for. 임시 vector 의 수명은 루프 끝까지 연장된다.
     *   'cond ? a : b' 는 조건 연산자.
     */
    bool open_window() {
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
            log(std::string("화면 초기화 실패(창 없이 실행) · ") + SDL_GetError());
            return false;
        }
        bool builder = options.mode == UiOptions::Mode::SequenceBuilder;
        const char* title = builder ? "HID 시퀀스 만들기" : "Pi 실시간 패킷 · BLE 컨트롤러";
        int width = builder ? kBuilderWindowWidth : kMainWindowWidth;
        int height = builder ? kBuilderWindowHeight : kMainWindowHeight;
        std::string errors;  // (개발지식을 위한 설명) 시도마다의 실패 이유를 모아 마지막에 한 줄 로그로 남긴다(어느 GL 이 왜 실패했는지 진단용).
        for (const GlChoice& choice : gl_choices(options.gl)) {
            set_gl_attributes(choice);
            window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height,
                                      SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
            if (!window) {
                errors += std::string(choice.gles ? " gles: " : " desktop: ") + SDL_GetError();
                continue;
            }
            gl_context = SDL_GL_CreateContext(window);
            if (!gl_context) {
                errors += std::string(choice.gles ? " gles: " : " desktop: ") + SDL_GetError();
                SDL_DestroyWindow(window);
                window = nullptr;
                continue;
            }
            glsl = choice.glsl;
            break;
        }
        if (!window) {
            log("창을 만들 수 없어 창 없이 실행 ·" + errors);
            SDL_Quit();
            return false;
        }
        SDL_GL_MakeCurrent(window, gl_context);
        SDL_GL_SetSwapInterval(1);
        return true;
    }

    // close_window 는 GL·SDL 자원을 만든 반대 순서로 정리합니다.
    // (개발지식을 위한 설명) 자원은 '만든 반대 순서'로 해제한다: 텍스처(컨텍스트가 살아 있어야 지울 수 있음) → 컨텍스트 → 창 → SDL 종료.
    void close_window() {
        close_audio();
        if (preview_texture) glDeleteTextures(1, &preview_texture);
        preview_texture = 0;
        if (gl_context) SDL_GL_DeleteContext(gl_context);
        if (window) SDL_DestroyWindow(window);
        gl_context = nullptr;
        window = nullptr;
        SDL_Quit();
    }

    void close_audio() {
        if (audio) {
            SDL_CloseAudioDevice(audio);
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            audio = 0;
        }
    }

    // load_font 는 한글 글꼴을 읽습니다. 파일이 없으면 기본 글꼴을 쓰고 로그를 남긴다.
    // ImGui 1.92 는 글자를 필요할 때 아틀라스에 올리므로 한글 범위를 미리 지정하지 않는다.
    // (앱으로서 설명) 기본 ImGui 글꼴에는 한글이 없으므로 Noto Sans CJK 를 읽는다. 없으면 한글이 '?' 로 보이지만 앱은 뜬다.
    void load_font() {
        ImGuiIO& io = ImGui::GetIO();
        std::error_code error;  // (언어/문법 설명) filesystem 함수에 error_code 를 넘기면 예외 대신 오류 코드로 실패를 알린다(여기서는 무시).
        const ImWchar* ranges = nullptr;
#ifndef IMGUI_HAS_TEXTURES
        // 고정 아틀라스에서는 첫 프레임 전에 한글 글리프를 포함해야 한다.
        ranges = io.Fonts->GetGlyphRangesKorean();
#endif
        if (!options.font_path.empty() && std::filesystem::exists(options.font_path, error) &&
            io.Fonts->AddFontFromFileTTF(options.font_path.c_str(), options.font_size, nullptr, ranges)) {
            return;
        }
        io.Fonts->AddFontDefault();
        log("한글 글꼴을 찾지 못해 기본 글꼴을 씁니다 · " + options.font_path);
    }

    // apply_inbox 는 우편함의 메시지를 화면 모델에 넘깁니다(프레임마다 렌더 스레드에서).
    /*
     * (개발지식을 위한 설명) 엔진 스레드가 Inbox 에 쌓아 둔 메시지를 렌더 스레드가 한꺼번에 꺼내 UiModel 에 반영한다.
     *   이 한 지점에서만 UiModel 이 바뀌므로, 그리기 코드는 락 없이 UiModel 을 읽을 수 있다(단일 스레드 소유).
     * (언어/문법 설명) 'const auto& item' : auto 는 타입 추론, const& 는 복사 없이 읽기 전용으로 참조.
     */
    void apply_inbox() {
        for (unsigned n = alarms.exchange(0); n; --n) queue_alarm();
        for (const auto& item : inbox.drain()) model.apply(item);
    }

    // draw 는 ImGui 프레임 안에서 모드에 맞는 창을 그립니다.
    // (앱으로서 설명) 모드에 따라 views.cpp 의 draw_main_window(탭 창) 또는 draw_builder_window(시퀀스 편집기)를 부른다. 반환값은 '미리보기가 화면에 보이는가'.
    void draw() {
        if (options.mode == UiOptions::Mode::SequenceBuilder) {
            draw_builder_window(model);
            preview_wanted = false;
        } else {
            preview_wanted = draw_main_window(model, preview);
        }
    }

    // update_preview_texture 는 미리보기가 보이는 동안 새 JPEG 가 오면 풀어서 GL 텍스처로 올립니다.
    // 보이지 않을 때 20fps JPEG 를 계속 풀면 Pi CPU 를 낭비하므로 보일 때만 한다.
    /*
     * (앱으로서 설명) 노트북 화면 미리보기. 화면 adapter 가 보내는 JPEG(LatestPreview, 최대 10Hz)를 RGBA 픽셀로 풀어 GPU 텍스처로 올린다.
     * (개발지식을 위한 설명) glTexImage2D 는 CPU 메모리의 픽셀을 GPU 텍스처로 복사한다. GL_LINEAR 는 확대·축소 시 부드러운 보간,
     *   CLAMP_TO_EDGE 는 가장자리 밖을 반복하지 않게 한다. GL_UNPACK_ALIGNMENT=1 은 행마다 4바이트 정렬을 가정하지 말라는 뜻.
     *   GL 호출은 컨텍스트를 만든 스레드(메인)에서만 해야 하므로 여기(렌더 루프)에서만 한다.
     * (언어/문법 설명) decode_jpeg_rgba 는 std::optional 을 돌려준다. 'if (!image) return;' 은 값이 없으면(디코드 실패) 건너뛰는 것.
     *   static_cast<T>(x) 는 명시적 타입 변환(여기서는 GLuint → uint64_t).
     */
    void update_preview_texture() {
        if (!preview_wanted || model.preview_serial == uploaded_serial || !model.preview_jpeg) return;
        uploaded_serial = model.preview_serial;
        auto image = decode_jpeg_rgba(model.preview_jpeg);
        if (!image) return;
        if (!preview_texture) {
            glGenTextures(1, &preview_texture);
            glBindTexture(GL_TEXTURE_2D, preview_texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        glBindTexture(GL_TEXTURE_2D, preview_texture);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image->width, image->height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     image->pixels.data());
        preview = PreviewTexture{static_cast<std::uint64_t>(preview_texture), image->width, image->height};
    }

    // run_windowed 는 창이 있는 이벤트 루프입니다. 반환: 사용자가 창을 닫았는지.
    /*
     * (앱으로서 설명) 창이 있을 때의 메인 루프. 사용자가 창을 닫거나(SDL_QUIT/창 닫기 이벤트) 다른 곳에서 Shutdown 이 오면 끝난다.
     * (개발지식을 위한 설명) 즉시 모드 GUI 의 전형적인 루프:
     *   1) 이벤트 대기: SDL_WaitEventTimeout 으로 최대 33ms 잔다(입력이 없어도 약 30Hz 로 깨어 우편함을 확인).
     *      바쁜 루프(busy loop)로 CPU 를 태우지 않으면서도 엔진 메시지가 늦어도 33ms 안에 화면에 반영된다.
     *   2) 상태 반영: apply_inbox.
     *   3) 프레임: NewFrame → draw(위젯 함수 호출) → Render(그릴 정점 목록 생성) → RenderDrawData(GL 로 실제 그리기) → SwapWindow.
     *   ImGui 컨텍스트 생성·백엔드 초기화·종료는 이 함수 안에서 짝을 이룬다.
     * (언어/문법 설명) do { ... } while (SDL_PollEvent(&event)); : 첫 이벤트를 처리한 뒤 쌓인 이벤트를 모두 비우는 반복.
     *   '|=' 는 비트 OR 대입(플래그 켜기).
     */
    bool run_windowed() {
        IMGUI_CHECKVERSION();  // (개발지식을 위한 설명) 헤더와 링크된 ImGui 라이브러리의 버전·구조체 크기가 맞는지 확인하는 매크로.
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();  // (개발지식을 위한 설명) ImGuiIO: 화면 크기·입력·설정 플래그를 담는 ImGui 의 전역 입출력 구조체.
        io.IniFilename = nullptr;   // 창 배치 파일(imgui.ini)을 작업 폴더에 남기지 않는다
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        ImGui::StyleColorsDark();
        ImGui_ImplSDL2_InitForOpenGL(window, gl_context);
        ImGui_ImplOpenGL3_Init(glsl);
        load_font();

        bool user_closed = false;
        int frames = 0;
        while (true) {
            SDL_Event event;
            if (SDL_WaitEventTimeout(&event, kIdleWaitMs)) {
                do {
                    ImGui_ImplSDL2_ProcessEvent(&event);  // (개발지식을 위한 설명) SDL 이벤트(키·마우스)를 ImGui 입력으로 전달.
                    if (event.type == SDL_QUIT) user_closed = true;
                    if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE &&
                        event.window.windowID == SDL_GetWindowID(window))
                        user_closed = true;
                } while (SDL_PollEvent(&event));
            }
            apply_inbox();
            if (user_closed || model.shutdown_received()) break;

            update_preview_texture();
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL2_NewFrame();
            ImGui::NewFrame();
            draw();
            ImGui::Render();  // (개발지식을 위한 설명) 이번 프레임에 호출된 위젯들을 그리기 명령 목록(DrawData)으로 확정한다. 아직 GPU 에 그리지는 않음.
            glViewport(0, 0, static_cast<int>(io.DisplaySize.x * io.DisplayFramebufferScale.x),
                       static_cast<int>(io.DisplaySize.y * io.DisplayFramebufferScale.y));
            glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            SDL_GL_SwapWindow(window);  // (개발지식을 위한 설명) 더블 버퍼: 뒤 버퍼에 다 그린 뒤 앞 버퍼와 교체해 화면에 보인다.
            if (options.max_frames > 0 && ++frames >= options.max_frames) {
                user_closed = true;
                break;
            }
        }
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        return user_closed;
    }

    // run_headless 는 창 없이 메시지 처리와 ImGui 프레임 구성만 하는 루프입니다. 반환: 프레임 제한으로 끝났는지.
    // GL 이 없는 환경(SDL_VIDEODRIVER=dummy, CI)에서도 그리기 코드가 크래시 없이 도는지 확인하게 한다.
    // 텍스처는 실제로 올리지 않고 '올렸다' 고만 표시해 ImGui 가 글꼴 아틀라스를 계속 요청하지 않게 한다.
    /*
     * (개발지식을 위한 설명) ImGui 는 원래 렌더러 백엔드가 글꼴 텍스처를 GPU 에 올려 줘야 동작한다(ImGui 1.92 의 동적 텍스처 프로토콜).
     *   GL 이 없으므로 BackendFlags 에 '텍스처를 다룰 줄 안다'고 선언하고, 아래 for 루프에서 요청(WantCreate/Updates/Destroy)을
     *   실제 업로드 없이 '처리 완료'로 표시해 준다. 그래야 테스트에서 그리기 코드 전체를 실행해 볼 수 있다.
     * (언어/문법 설명) std::this_thread::sleep_for: 현재 스레드를 지정 시간 재운다. max_frames 가 있으면(테스트) 1ms 만 자서 빨리 끝낸다.
     */
    bool run_headless() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
#ifdef IMGUI_HAS_TEXTURES
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
#endif
        io.DisplaySize = ImVec2(static_cast<float>(kMainWindowWidth), static_cast<float>(kMainWindowHeight));
        load_font();
#ifndef IMGUI_HAS_TEXTURES
        // 창 없는 모드에서는 OpenGL 백엔드 대신 고정 글꼴 아틀라스를 직접 준비한다.
        if (!io.Fonts->Build()) {
            ImGui::DestroyContext();
            throw std::runtime_error("ImGui 글꼴 아틀라스 생성 실패");
        }
#endif
        bool limited = false;
        int frames = 0;
        while (true) {
            apply_inbox();
            if (model.shutdown_received()) break;
            io.DeltaTime = 1.0f / 30.0f;  // (개발지식을 위한 설명) 창 없는 모드에선 백엔드가 시간 간격을 채워 주지 않으므로 직접 30Hz 로 넣는다.
            ImGui::NewFrame();
            draw();
            ImGui::Render();
#ifdef IMGUI_HAS_TEXTURES
            for (ImTextureData* texture : ImGui::GetPlatformIO().Textures) {
                if (texture->Status == ImTextureStatus_WantCreate) {
                    texture->SetTexID(static_cast<ImTextureID>(1));
                    texture->SetStatus(ImTextureStatus_OK);
                } else if (texture->Status == ImTextureStatus_WantUpdates) {
                    texture->SetStatus(ImTextureStatus_OK);
                } else if (texture->Status == ImTextureStatus_WantDestroy) {
                    texture->SetTexID(ImTextureID_Invalid);
                    texture->SetStatus(ImTextureStatus_Destroyed);
                }
            }
#endif
            if (options.max_frames > 0 && ++frames >= options.max_frames) {
                limited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(options.max_frames > 0 ? 1 : kIdleWaitMs));
        }
        ImGui::DestroyContext();
        return limited;
    }
};

// (언어/문법 설명) std::make_unique<Impl>(...) 은 Impl 을 힙에 만들어 unique_ptr 로 감싼다. std::move 로 options 를 복사 없이 넘긴다.
Application::Application(bus::Bus& bus, UiOptions options) : impl_(std::make_unique<Impl>(bus, std::move(options))) {}

Application::~Application() = default;  // (언어/문법 설명) 여기(.cpp)에서는 Impl 정의가 보이므로 unique_ptr<Impl> 의 소멸자를 만들 수 있다. PImpl 에서 소멸자를 .cpp 에 두는 이유.

bool Application::headless() const {
    return impl_->headless;
}

/*
 * (앱으로서 설명) UI 의 수명 전체. model.start() 로 시작 요청(인터페이스 목록 등)을 보내고, 창(또는 headless) 루프를 돈 뒤,
 *   사용자가 이 화면에서 닫았다면 request_close() 로 msg::Shutdown 을 보내 앱 전체를 끝낸다.
 *   이미 다른 곳(시그널 Ctrl+C, App::stop)에서 Shutdown 이 왔다면 다시 보내지 않는다(중복 종료 방지).
 * (언어/문법 설명) 'Impl& impl = *impl_;' 은 unique_ptr 이 가리키는 객체를 참조로 받아 짧게 쓰는 것.
 *   '||' 는 단락 평가: options.headless 가 true 면 open_window() 를 아예 부르지 않는다.
 */
int Application::run() {
    Impl& impl = *impl_;
    impl.model.start();
    impl.headless = impl.options.headless || !impl.open_window();
    bool closed_here = false;
    if (impl.headless) {
        closed_here = impl.run_headless();
        impl.close_audio();
    } else {
        closed_here = impl.run_windowed();
        impl.close_window();
    }
    // 다른 곳에서 Shutdown 이 와서 끝났으면 다시 보내지 않는다.
    if (closed_here && !impl.model.shutdown_received()) impl.model.request_close();
    return 0;
}

}  // namespace pi::ui
