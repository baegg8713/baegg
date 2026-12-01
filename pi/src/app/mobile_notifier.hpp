/*
 * [파일 개요] app/mobile_notifier.hpp — 휴대폰 알림 보내기(Web Push 또는 ntfy)
 *
 * (앱으로서 설명)
 *   전투 거부·전투 진입 지연(RejectionAlarm) 문구를 휴대폰에 알린다. 설정(MobileConfig)에 따라 경로가 하나로 정해진다:
 *     - Web Push: mobile/web_push.py 를 Pi 사용자 설정 폴더의 Python 가상환경(webpush-env)으로 실행한다.
 *       등록된 모든 휴대폰(Android Chrome 패널 앱)에 암호화한 알림을 보낸다. 구독 등록·해지·테스트도 같은 스크립트가 한다.
 *     - ntfy: https://ntfy.sh/<주제> 로 POST 한다(휴대폰 ntfy 앱이 그 주제를 구독).
 * (개발지식을 위한 설명)
 *   알림은 인터넷을 거쳐 수 초가 걸릴 수 있어 자기 스레드의 큐로 보낸다. 판단 계층·HTTP 요청이 기다리지 않는다.
 *   큐에는 상한(kAlertQueueLimit)이 있어 인터넷이 끊긴 동안 알림이 끝없이 쌓이지 않는다.
 */
// 휴대폰 알림을 보내는 부품입니다.
// 알림 전송(인터넷·자식 프로세스)을 HTTP 패널 코드와 떼어, 패널은 화면·명령만 다루고 전송 실패가 요청을 막지 않게 합니다.
#pragma once

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "app/mobile_config.hpp"
#include "bus/bus.hpp"

namespace pi::app {

// PushResult 는 web_push.py 의 종료 코드입니다(0 성공, 1 전송 실패, 2 구독 정보 오류, 3 구독 만료).
// 휴대폰 화면이 실패 이유별로 다른 안내(다시 켜기·인터넷 확인)를 하려고 종류를 나눈다.
enum class PushResult { Ok = 0, Failed = 1, BadSubscription = 2, Expired = 3 };

// MobileNotifier 는 휴대폰 알림을 자기 스레드에서 보내는 부품입니다.
// 생성하면 알림 경로가 있을 때만 스레드를 띄우고, 소멸할 때 멈추고 기다린다.
class MobileNotifier {
public:
    // kAlertQueueLimit 은 보내지 못하고 기다리는 알림 수의 상한입니다.
    // 인터넷이 끊긴 동안 쌓인 옛 알림을 나중에 한꺼번에 받지 않게 넘치는 것은 버린다.
    static constexpr std::size_t kAlertQueueLimit = 64;

    // 생성자는 버스(실패 로그), 설정, mobile/ 폴더(web_push.py), 설정 폴더(가상환경·구독 DB)를 받습니다.
    MobileNotifier(bus::Bus& bus, MobileConfig config, std::filesystem::path mobile_dir,
                   std::filesystem::path config_dir);
    MobileNotifier(const MobileNotifier&) = delete;
    MobileNotifier& operator=(const MobileNotifier&) = delete;
    ~MobileNotifier();

    // enqueue 는 알림 문구 하나를 보낼 큐에 넣습니다(기다리지 않는다). 알림 경로가 없으면 버린다.
    // 판단 계층의 엔진 스레드에서 불리므로 인터넷 전송을 여기서 하지 않는다.
    void enqueue(std::string text);
    // web_push 는 web_push.py 를 action(subscribe·unsubscribe·test·send)으로 실행하고 끝날 때까지 기다립니다.
    // 구독 정보(푸시 주소·키)를 명령줄이 아닌 표준 입력으로 넘겨 프로세스 목록에 보이지 않게 한다.
    PushResult web_push(const std::string& action, const std::string& body) const;
    // stop 은 보내는 스레드를 멈추고 기다립니다(여러 번 불러도 된다).
    // 앱 종료 때 남은 알림 때문에 종료가 늦어지지 않게 큐를 버린다.
    void stop();

private:
    // loop 는 큐에서 알림을 꺼내 설정된 경로로 보냅니다(보내는 스레드).
    void loop();
    // send_ntfy 는 ntfy.sh 주제로 문구 하나를 보냅니다(성공하면 true).
    bool send_ntfy(const std::string& text) const;

    bus::Bus& bus_;
    MobileConfig config_;
    std::filesystem::path mobile_dir_;
    std::filesystem::path config_dir_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::string> queue_;
    bool closing_ = false;
    std::thread thread_;
};

}  // namespace pi::app
