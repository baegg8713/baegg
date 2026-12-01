/*
 * [파일 개요] app/mobile_panel.hpp — 휴대폰 원격 패널(HTTP 서버)
 *
 * (앱으로서 설명)
 *   휴대폰 Chrome 이 여는 웹 앱(mobile/index.html)과 그 API 를 Pi 앱 안에서 제공한다.
 *     GET  /state              단계·입력 모드·최근 알림·휴대폰 1~5번 버튼·전체 시퀀스 이름(1초마다)
 *     GET  /frame              노트북 화면 JPEG(롱 폴링, 새 장이 없으면 204)
 *     POST /control/begin|end  버튼 입력 시작(자동 입력 중지) / 종료(자동 우클릭 켜기)
 *     POST /control/1~5        그 칸에 배정된 시퀀스 실행(버튼 입력 중일 때만)
 *     POST /slots              휴대폰 1~5번 배정 저장({"slots": [이름, …]}, Pi 휴대폰 탭과 같은 파일)
 *     POST /push/subscribe|unsubscribe|test   이 기기의 Web Push 구독
 *   정적 파일(/, /sw.js, /panel.webmanifest, 아이콘) 말고는 모두 접속 키(Authorization: Bearer)가 필요하다.
 * (개발지식을 위한 설명)
 *   설정이 없으면 패널을 띄우지 않고, 이유를 MobilePanelStatus 로 Pi 화면 휴대폰 탭에 보인다.
 *   cpp-httplib·libcurl 없이 빌드하면 패널 본체가 컴파일되지 않고 open 이 설치 안내만 보낸다.
 */
// 휴대폰 원격 패널입니다(조립 지점 App 이 하나 만든다).
// 휴대폰에서 화면을 보고 시퀀스를 누르는 기능을 판단 계층 밖에 두어, 엔진은 MobileCommand 메시지만 알게 합니다.
#pragma once

#include <memory>
#include <string>

#include "bus/bus.hpp"

namespace pi::app {

class MobilePanel {
public:
    virtual ~MobilePanel() = default;
    // open 은 설정 폴더의 mobile.json 으로 패널을 띄웁니다. 설정이 없거나 시작에 실패하면 nullptr 이다.
    // 어느 경우든 MobilePanelStatus 를 보내, Pi 화면 휴대폰 탭에 주소 또는 꺼진 이유가 보이게 한다. 예외를 던지지 않는다.
    static std::unique_ptr<MobilePanel> open(bus::Bus& bus, const std::string& root, const std::string& config_dir);
};

}  // namespace pi::app
