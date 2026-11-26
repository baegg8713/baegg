// 조립 지점(app)의 설정입니다: 경로·환경 변수·엔진 주기를 한곳에서 정해 각 계층·adapter 의 옵션으로 나눠 준다.
// 원본: legacy/run_pi_app.py, legacy/pi_app/ui.py(Application.__init__ 의 경로), legacy/pi_app/native_hid.py(환경 변수).
#pragma once

#include <chrono>
#include <memory>
#include <string>

#include "adapters/capture/capture_adapter.hpp"
#include "adapters/hid/hid_adapter.hpp"
#include "adapters/screen/screen_adapter.hpp"
#include "adapters/storage/storage_adapter.hpp"
#include "decide/random.hpp"

namespace pi::app {

// kAppVersion 은 시작 로그에 찍는 앱 버전입니다(Python pi_app.__version__).
// 실제 Pi 에서 어느 판이 돌고 있는지 application.log 만 보고 구분하게 한다. C++ 판은 Python 0.4.0 과 같은 동작을 목표로 한다.
inline constexpr const char* kAppVersion = "0.4.0-cpp";

// kDefaultTickPeriod 는 엔진 루프가 msg::Tick 을 보내는 기본 주기입니다.
// Python poll 은 전투 12ms·사냥 25ms·그 외 100ms 였다. 한 주기로 묶어 가장 빠른 전투 주기보다 조금 빠르게 둔다(messages/clock.hpp 계약).
inline constexpr std::chrono::milliseconds kDefaultTickPeriod{10};

// AppOptions 는 App 하나를 조립하는 데 필요한 모든 설정입니다.
// main 은 환경 변수에서, 통합 테스트는 임시 디렉터리·모의 HID·임의 포트로 채워, 같은 조립 코드를 운영과 테스트가 함께 쓰게 한다.
struct AppOptions {
    // root 는 pi 디렉터리입니다(gersang_lookup.json·포만감.json·logs/ 의 기준). Python 은 소스 파일 위치로 정했다.
    std::string root;
    // lookup_path 는 맵·포털 이름표(gersang_lookup.json)입니다(Python packet_monitor_core 와 같은 디렉터리).
    std::string lookup_path;
    adapters::CaptureOptions capture;
    adapters::ScreenOptions screen;
    adapters::HidOptions hid;
    adapters::StoragePaths storage;
    // tick_period 는 msg::Tick 주기입니다.
    std::chrono::milliseconds tick_period = kDefaultTickPeriod;
    // echo_logs 면 msg::LogLine 을 stdout 에도 씁니다. 화면 없이 돌 때 로그 창 대신이다.
    bool echo_logs = false;
    // random 은 판단 계층의 난수 원천입니다(null 이면 MersenneRandom).
    std::shared_ptr<decide::Random> random;
};

// default_root 는 pi 디렉터리 기본값입니다: 환경 변수 PI_APP_ROOT, 없으면 빌드한 소스 디렉터리.
// Python 판은 소스 파일 위치(Path(__file__))를 기준으로 logs/·포만감.json 을 찾았다. C++ 실행 파일은 빌드 디렉터리에 있어
// 같은 기준(소스 트리)을 컴파일 때 넣고, 실행 파일을 옮겨 쓰는 경우를 위해 환경 변수로 바꿀 수 있게 한다.
std::string default_root();

// options_for_root 는 root 를 기준으로 Python 판과 같은 경로를 채운 설정을 만듭니다(환경 변수는 읽지 않는다).
// 경로 규칙을 한 곳에 두어 main 과 테스트가 같은 배치를 쓰게 한다.
// root/gersang_lookup.json, root/logs(application.log·packet_snapshots·battle_diagnostics), root/포만감.json, ~/.config/pi-packet.
AppOptions options_for_root(const std::string& root);

// options_from_environment 는 options_for_root 에 환경 변수를 더합니다(ARCHITECTURE.md §12).
// PI_HID_ADAPTER(BlueZ 어댑터, 기본 hci0), PI_HID_SIMULATE=1(BlueZ 대신 모의 전송, C++ 판에서 더한 것).
// PI_HID_CPU 는 reserve_input_cpu 가 읽고 다시 적은 값을 HID adapter 가 직접 읽으므로 여기서 옮기지 않는다.
AppOptions options_from_environment(const std::string& root);

}  // namespace pi::app
