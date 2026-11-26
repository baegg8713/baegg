#include "ui/application.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

namespace {

// kMainWindowWidth·Height 는 메인 창 처음 크기입니다(Python root.geometry('1060x820')).
constexpr int kMainWindowWidth = 1060;
constexpr int kMainWindowHeight = 820;

// kBuilderWindowWidth·Height 는 시퀀스 만들기 창 처음 크기입니다(Python 860x520: 편집 목록 12줄과 버튼 줄이 들어가는 크기).
constexpr int kBuilderWindowWidth = 860;
constexpr int kBuilderWindowHeight = 520;

// kIdleWaitMs 는 입력이 없을 때 이벤트를 기다리는 최대 시간(ms)입니다.
// 버스 메시지는 SDL 이벤트를 깨우지 않으므로, 이 간격(약 30Hz)으로 우편함을 확인해 화면을 갱신한다. Pi 의 CPU 를 아끼려고 계속 돌지 않는다.
constexpr int kIdleWaitMs = 33;

// GlChoice 는 시도할 GL 컨텍스트 하나입니다(속성과 그에 맞는 GLSL 버전 문자열).
struct GlChoice {
    bool gles = false;
    const char* glsl = "#version 130";
};

// gl_choices 는 옵션·환경 변수에 따라 시도할 GL 컨텍스트 순서를 정합니다.
// Pi 의 드라이버·세션에 따라 desktop GL 이 안 될 수 있어 실행 중에 GLES 로 넘어간다.
std::vector<GlChoice> gl_choices(UiOptions::GlProfile profile) {
    if (profile == UiOptions::GlProfile::Auto) {
        const char* env = std::getenv("PI_UI_GL");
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
struct Application::Impl {
    Impl(bus::Bus& bus_ref, UiOptions options_value)
        : bus(bus_ref), options(std::move(options_value)), inbox(bus_ref), model(bus_ref, options.sequence_dir) {}

    bus::Bus& bus;
    UiOptions options;
    Inbox inbox;
    UiModel model;
    bool headless = false;

    SDL_Window* window = nullptr;
    SDL_GLContext gl_context = nullptr;
    const char* glsl = nullptr;
    GLuint preview_texture = 0;
    PreviewTexture preview;
    std::uint64_t uploaded_serial = 0;
    bool preview_wanted = false;

    // log 는 UI 기반 자원(창·글꼴) 문제를 로그 창과 application.log 에 남깁니다.
    void log(const std::string& text) { bus.publish(msg::LogLine{text, "ui"}); }

    // open_window 는 SDL 창과 GL 컨텍스트를 만듭니다. 실패하면 false(만든 것은 모두 정리한다).
    bool open_window() {
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
            log(std::string("화면 초기화 실패(창 없이 실행) · ") + SDL_GetError());
            return false;
        }
        bool builder = options.mode == UiOptions::Mode::SequenceBuilder;
        const char* title = builder ? "HID 시퀀스 만들기" : "Pi 실시간 패킷 · BLE 컨트롤러";
        int width = builder ? kBuilderWindowWidth : kMainWindowWidth;
        int height = builder ? kBuilderWindowHeight : kMainWindowHeight;
        std::string errors;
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
    void close_window() {
        if (preview_texture) glDeleteTextures(1, &preview_texture);
        preview_texture = 0;
        if (gl_context) SDL_GL_DeleteContext(gl_context);
        if (window) SDL_DestroyWindow(window);
        gl_context = nullptr;
        window = nullptr;
        SDL_Quit();
    }

    // load_font 는 한글 글꼴을 읽습니다. 파일이 없으면 기본 글꼴을 쓰고 로그를 남긴다.
    // ImGui 1.92 는 글자를 필요할 때 아틀라스에 올리므로 한글 범위를 미리 지정하지 않는다.
    void load_font() {
        ImGuiIO& io = ImGui::GetIO();
        std::error_code error;
        if (!options.font_path.empty() && std::filesystem::exists(options.font_path, error) &&
            io.Fonts->AddFontFromFileTTF(options.font_path.c_str(), options.font_size)) {
            return;
        }
        io.Fonts->AddFontDefault();
        log("한글 글꼴을 찾지 못해 기본 글꼴을 씁니다 · " + options.font_path);
    }

    // apply_inbox 는 우편함의 메시지를 화면 모델에 넘깁니다(프레임마다 렌더 스레드에서).
    void apply_inbox() {
        for (const auto& item : inbox.drain()) model.apply(item);
    }

    // draw 는 ImGui 프레임 안에서 모드에 맞는 창을 그립니다.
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
    bool run_windowed() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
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
                    ImGui_ImplSDL2_ProcessEvent(&event);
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
            ImGui::Render();
            glViewport(0, 0, static_cast<int>(io.DisplaySize.x * io.DisplayFramebufferScale.x),
                       static_cast<int>(io.DisplaySize.y * io.DisplayFramebufferScale.y));
            glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            SDL_GL_SwapWindow(window);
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
    bool run_headless() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(static_cast<float>(kMainWindowWidth), static_cast<float>(kMainWindowHeight));
        load_font();
        bool limited = false;
        int frames = 0;
        while (true) {
            apply_inbox();
            if (model.shutdown_received()) break;
            io.DeltaTime = 1.0f / 30.0f;
            ImGui::NewFrame();
            draw();
            ImGui::Render();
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

Application::Application(bus::Bus& bus, UiOptions options) : impl_(std::make_unique<Impl>(bus, std::move(options))) {}

Application::~Application() = default;

bool Application::headless() const {
    return impl_->headless;
}

int Application::run() {
    Impl& impl = *impl_;
    impl.model.start();
    impl.headless = impl.options.headless || !impl.open_window();
    bool closed_here = false;
    if (impl.headless) {
        closed_here = impl.run_headless();
    } else {
        closed_here = impl.run_windowed();
        impl.close_window();
    }
    // 다른 곳에서 Shutdown 이 와서 끝났으면 다시 보내지 않는다.
    if (closed_here && !impl.model.shutdown_received()) impl.model.request_close();
    return 0;
}

}  // namespace pi::ui
