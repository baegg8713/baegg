/*
 * [파일 개요: decide/video_policy.cpp]
 * (앱으로서 설명) 영상 요청 정책 표의 구현입니다(ARCHITECTURE.md §9.5 의 표). 순서:
 *   (1) 자동 모드 FPS 를 표시 단계로 정함 → (2) UI 모드로 덮어씀 → (3) 전투 중이면 전투 FPS(10)와 판독 종류
 *   → (4) '사진 한 장' 키 처리 → (5) 전투 불가 기록 중이면 20 FPS 우선 → (6) 이전 조건과 비교해 바뀌었을 때만 새 policy_id.
 */
// 영상 요청 조건 구현입니다(video_policy.hpp 설명 참고).
#include "decide/video_policy.hpp"

namespace pi::decide {

bool video_mode_known(const std::string& mode) {  // (앱으로서 설명) UI 가 보낸 영상 모드 문자열을 검증한다. 모르는 값이면 명령을 거부한다.
    return mode == "자동" || mode == "20 FPS" || mode == "사진 한 장" || mode == "무시";
}

std::optional<msg::FramePolicy> VideoPolicy::update(const VideoInput& input) {
    // 자동 모드 FPS: 접속·상태 확인·전투 대기 20, 전투종료 1장, 그 밖(전투 가능·불가)은 쉰다.
    int automatic = 0;
    switch (input.stage) {
        case DisplayStage::Waiting:
        case DisplayStage::Connecting:  // (언어/문법 설명) case 를 연달아 쓰면(fall-through) 세 경우가 같은 코드를 실행한다.
        case DisplayStage::WhisperWait: automatic = 20; break;
        case DisplayStage::Ended: automatic = 1; break;
        default: automatic = 0; break;  // (언어/문법 설명) default: 위 case 에 없는 모든 enum 값. break 로 switch 를 빠져나간다.
    }
    int rate = input.mode == "자동" ? automatic : input.mode == "20 FPS" ? 20 : input.mode == "사진 한 장" ? 1 : 0;  // (언어/문법 설명) 삼항 연산자 연쇄: if-else if 를 한 식으로 쓴 것. "무시" 같은 나머지는 0(요청 안 함).
    msg::ReadingMode reading = msg::ReadingMode::None;
    // 전투 중에는 모드와 상관없이 전투 FPS 로 요청하고, 패턴 확정 전에는 패턴, 뒤에는 카메라(부대 점) 판독을 요청한다.
    if (input.battle_active) {
        rate = kBattleFps;
        reading = input.has_pattern ? msg::ReadingMode::Camera : msg::ReadingMode::Pattern;
        // 접속 후 Tab(미니맵 고대비) 적용 전 프레임은 대비가 낮아 패턴을 못 읽거나 잘못 읽는다. 판독을 끄면 조건이 바뀌어
        // 그 전 프레임과 두 프레임 확인 후보가 policy_id 로 버려지고, 적용 뒤 다시 켤 때 새 프레임부터 읽는다.
        if (reading == msg::ReadingMode::Pattern && input.hold_pattern) reading = msg::ReadingMode::None;
        if (input.retreat) reading = msg::ReadingMode::Retreat;
    }
    if (!input.battle_active && input.portraits) { rate = 2; reading = msg::ReadingMode::Portraits; }
    msg::FrameKey key{input.battle_key.capture_epoch, input.battle_key.session.value_or(0),  // (언어/문법 설명) FrameKey 를 중괄호로 필드 순서대로 초기화. session 은 optional 이라 value_or(0).
                      input.battle_key.battle_number, display_stage_text(input.stage), input.mode, input.shot};
    // '사진 한 장'은 shot 번호가 바뀔 때만 새 요청 키를 만든다.
    if (input.mode == "사진 한 장" && reading == msg::ReadingMode::None) {
        if (!single_request_ || single_request_->first.shot != input.shot) single_request_ = std::make_pair(key, reading);  // (언어/문법 설명) 버튼을 다시 눌러 shot 번호가 바뀐 경우에만 새 키를 저장. 아니면 이전 키를 그대로 써서 같은 요청으로 본다.
        key = single_request_->first;
        reading = single_request_->second;
    } else {
        single_request_.reset();
    }
    // 전투 불가 기록 중에는 다른 요청보다 기록 FPS 를 우선한다.
    if (input.recording) rate = kRejectionRecordFps;
    if (input.mobile_viewing && rate < 20) rate = 20;
    msg::FramePolicy next = current_;  // (언어/문법 설명) 지금 조건을 복사한 뒤 필요한 필드만 바꿔 새 조건을 만든다(policy_id 는 아래에서 결정).
    next.key = key;
    next.rate = rate;
    next.mode = reading;
    // 몬스터 중심 거리는 체력바를 읽는 Camera 판독에만 의미가 있다. 다른 모드에서 설정이 바뀌어도 진행 중 프레임을 버리지 않게 0 으로 둔다.
    next.hp_center_offset = reading == msg::ReadingMode::Camera ? input.hp_center_offset : 0;
    next.recording = input.recording;
    next.record_until_mono = input.recording ? input.record_until : 0;
    const bool same = next.key == current_.key && next.rate == current_.rate && next.mode == current_.mode &&
                      next.hp_center_offset == current_.hp_center_offset &&  // (개발지식을 위한 설명) 조건 필드를 하나씩 비교해 변경 여부를 판정한다. policy_id 는 비교에서 빠진다.
                      next.recording == current_.recording && next.record_until_mono == current_.record_until_mono;
    if (same && current_.policy_id != 0) return std::nullopt;  // (앱으로서 설명) 처음(policy_id 0)은 같은 조건이어도 반드시 한 번 발행해 adapter 들이 초기 조건을 받게 한다.
    next.policy_id = current_.policy_id + 1;
    current_ = next;
    return current_;
}

}  // namespace pi::decide
