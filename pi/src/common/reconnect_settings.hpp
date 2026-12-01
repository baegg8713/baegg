/*
 * [파일 개요: common/reconnect_settings.hpp]
 * (앱으로서 설명) 주기적 재접속 설정(pi/reconnect.json): 사용 여부, 주기, 재접속 시퀀스 1(로그아웃)·2(로그인) 파일,
 *   로그인 화면 사진을 처리할 스크립트 명령, 그리고 단계 사이 대기 시간.
 *   흐름: 시퀀스 1 → (사진 전 대기) → 로그인 화면 사진 → 스크립트 → (시퀀스 2 전 대기) → 시퀀스 2.
 *   UI 의 '재접속' 탭이 고치고, 판단 계층이 받아 재시작 없이 다음 재접속부터 쓴다.
 * (개발지식을 위한 설명) UI 와 판단 계층이 같은 읽기·검사를 쓰게 common 에 둔다(두 계층은 서로를 include 할 수 없다).
 */
// 주기적 재접속 설정입니다(판단 계층·UI 공용).
// 두 계층이 같은 기본값·검사를 써서, 화면에서 통과한 설정이 판단 계층에서 거절되지 않게 합니다.
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace pi::common {

// kMaxReconnectDelaySeconds 는 단계 사이 대기 시간의 상한(초)입니다.
// 잘못 적은 큰 값으로 재접속이 몇 시간씩 멈춰 있지 않게 막는다(로그인 화면 전환은 보통 수 초다).
inline constexpr double kMaxReconnectDelaySeconds = 600;

// ReconnectSettings 는 주기적 재접속 설정 하나입니다.
// 파일 경로·스크립트 경로가 상대 경로면 pi 디렉터리 기준이다(예전 reconnect.json 과 같은 해석).
struct ReconnectSettings {
    bool enabled = false;
    double interval_seconds = 3600;
    std::string sequence_1 = "../게임실행_시퀀스_1.json";
    std::string sequence_2 = "../게임실행_시퀀스_2.json";
    std::vector<std::string> command = {"/usr/bin/python3", "../게임실행_스크립트.py"};
    double photo_delay_seconds = 0;   // 시퀀스 1 이 끝난 뒤 사진을 찍기 전 대기
    double login_delay_seconds = 0;   // 스크립트가 끝난 뒤 시퀀스 2 전 대기

    // from_json 은 reconnect.json 을 검사해 읽습니다(틀리면 std::invalid_argument).
    // 예전 파일(enabled 없음)은 파일이 있다는 것 자체가 사용 설정이었으므로 enabled 가 없으면 켜진 것으로 본다.
    static ReconnectSettings from_json(const nlohmann::json& data);
    // to_json 은 저장할 JSON 입니다(from_json 으로 다시 읽으면 같은 값).
    // 화면과 파일이 같은 모양을 쓰게 한다.
    nlohmann::json to_json() const;
    // validate 는 값 범위를 검사합니다(틀리면 std::invalid_argument).
    // 켜져 있을 때만 주기·경로·명령이 필요하다. 꺼 둔 채 경로를 비워 저장하는 것은 허용한다.
    void validate() const;
};

// resolve_reconnect_path 는 상대 경로를 base(pi 디렉터리) 기준의 절대 경로로 바꿉니다(이미 절대 경로면 그대로).
// 파일을 읽는 쪽(app)과 화면에 경로를 보이는 쪽이 같은 해석을 쓰게 한다. 파일 시스템에 접근하지 않는다.
std::string resolve_reconnect_path(const std::string& base, const std::string& path);

}  // namespace pi::common
