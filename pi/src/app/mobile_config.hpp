/*
 * [파일 개요] app/mobile_config.hpp — 휴대폰 원격 패널 설정(~/.config/pi-packet/mobile.json)
 *
 * (앱으로서 설명)
 *   mobile/install.sh 가 mobile/setup.py 로 만드는 파일이다. 앱은 읽기만 한다.
 *   두 가지 접속 방식 중 하나다:
 *     - 외부 접속(기본): Tailscale HTTPS 주소(panel_url)로 열고, 알림은 패널 앱이 직접 받는 Web Push(webpush_key).
 *       패널은 루프백(127.0.0.1)에만 열고 Tailscale Serve 가 HTTPS 로 넘겨 준다.
 *     - 같은 LAN(--lan): http://<Pi 이름>.local:<port>/ 로 열고, 알림은 선택(ntfy.sh 주제, ntfy_topic).
 *   예: {"token": "…", "port": 8088, "bind": "127.0.0.1", "panel_url": "https://pi.tailnet.ts.net/", "webpush_key": "…"}
 * (개발지식을 위한 설명) HTTP 라이브러리 없이도 읽고 검사할 수 있게 패널 본체(mobile_panel.cpp)와 나눴다.
 *   그래서 라이브러리 없는 빌드에서도 테스트가 설정 검사를 확인한다.
 */
// 휴대폰 원격 패널 설정입니다.
// 설정이 틀린 채 패널이 뜨면 휴대폰에서 원인을 알 수 없으므로, 시작 전에 한 곳에서 검사하고 Pi 화면에 이유를 보이려고 둡니다.
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace pi::app {

// kMobileConfigFile 은 설정 디렉터리 안의 휴대폰 패널 설정 파일 이름입니다.
// mobile/setup.py 와 start_pi.sh 가 같은 이름을 쓴다(바꾸면 세 곳을 함께 고친다).
inline constexpr const char* kMobileConfigFile = "mobile.json";

// kMobileSetupHint 는 패널이 꺼져 있을 때 Pi 화면에 보일 설치 안내입니다.
// 휴대폰 탭에서 무엇을 실행해야 하는지 README 를 찾지 않고 알게 한다.
inline constexpr const char* kMobileSetupHint =
    "Pi 터미널에서 pi 폴더로 가서 sh mobile/install.sh (LTE·다른 Wi-Fi 에서도 접속) 또는 "
    "sh mobile/install.sh --lan (같은 Wi-Fi 에서만) 을 실행한 뒤 앱을 다시 시작하세요.";

// MobileConfig 는 mobile.json 한 개의 내용입니다.
// webpush_key 가 있으면 외부 접속 방식이고, 그때 ntfy_topic 은 쓰지 않는다(알림이 두 번 가지 않게).
struct MobileConfig {
    std::string token;        // 휴대폰이 Authorization: Bearer 로 보내는 접속 키(16자 이상)
    std::string bind = "0.0.0.0";
    int port = 8088;
    std::string panel_url;    // 외부 접속 주소(https://…ts.net/)
    std::string webpush_key;  // Web Push 공개 키(외부 접속)
    std::string ntfy_topic;   // ntfy.sh 주제(같은 LAN, 선택)

    // from_json 은 mobile.json 을 검사해 읽습니다(틀리면 std::invalid_argument, 문구는 Pi 화면에 그대로 보인다).
    // 잘못된 포트·짧은 키로 패널이 뜨면 휴대폰에서는 '연결 안 됨' 만 보이므로 시작 전에 막는다.
    static MobileConfig from_json(const nlohmann::json& data);

    // web_push·ntfy 는 알림을 어느 경로로 보내는지입니다(둘 다 false 면 알림 끔).
    // 외부 접속이면 Web Push 만 쓴다. 같은 알림이 두 앱에 두 번 오지 않게 한다.
    bool web_push() const { return !webpush_key.empty(); }
    bool ntfy() const { return !web_push() && !ntfy_topic.empty(); }

    // address 는 휴대폰 Chrome 에서 열 주소입니다. 같은 LAN 이면 host_name(Pi 이름)으로 .local 주소를 만든다.
    // 설치 때 출력한 주소를 놓쳐도 Pi 화면에서 다시 볼 수 있게 한다.
    std::string address(const std::string& host_name) const;
    // notify_text 는 알림 방식을 사람이 읽는 문구로 바꿉니다(Pi 화면 휴대폰 탭).
    // ntfy 는 휴대폰 ntfy 앱에서 구독할 주제가 필요해 주제 이름까지 보인다.
    std::string notify_text() const;
};

}  // namespace pi::app
