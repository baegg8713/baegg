// 영상 요청 조건 구현입니다(video_policy.hpp 설명 참고).
#include "decide/video_policy.hpp"

namespace pi::decide {

bool video_mode_known(const std::string& mode) {
    return mode == "자동" || mode == "20 FPS" || mode == "사진 한 장" || mode == "무시";
}

std::optional<msg::FramePolicy> VideoPolicy::update(const VideoInput& input) {
    // 자동 모드 FPS: 접속·상태 확인·전투 대기 20, 전투종료 1장, 그 밖(전투 가능·불가)은 쉰다.
    int automatic = 0;
    switch (input.stage) {
        case DisplayStage::Waiting:
        case DisplayStage::Connecting:
        case DisplayStage::WhisperWait: automatic = 20; break;
        case DisplayStage::Ended: automatic = 1; break;
        default: automatic = 0; break;
    }
    int rate = input.mode == "자동" ? automatic : input.mode == "20 FPS" ? 20 : input.mode == "사진 한 장" ? 1 : 0;
    msg::ReadingMode reading = msg::ReadingMode::None;
    // 전투 중에는 모드와 상관없이 전투 FPS 로 요청하고, 패턴 확정 전에는 패턴, 뒤에는 카메라(부대 점) 판독을 요청한다.
    if (input.battle_active) {
        rate = kBattleFps;
        reading = input.has_pattern ? msg::ReadingMode::Camera : msg::ReadingMode::Pattern;
        if (input.retreat) reading = msg::ReadingMode::Retreat;
    }
    msg::FrameKey key{input.battle_key.capture_epoch, input.battle_key.session.value_or(0),
                      input.battle_key.battle_number, display_stage_text(input.stage), input.mode, input.shot};
    // '사진 한 장'은 shot 번호가 바뀔 때만 새 요청 키를 만든다.
    if (input.mode == "사진 한 장" && reading == msg::ReadingMode::None) {
        if (!single_request_ || single_request_->first.shot != input.shot) single_request_ = std::make_pair(key, reading);
        key = single_request_->first;
        reading = single_request_->second;
    } else {
        single_request_.reset();
    }
    // 전투 불가 기록 중에는 다른 요청보다 기록 FPS 를 우선한다.
    if (input.recording) rate = kRejectionRecordFps;
    msg::FramePolicy next = current_;
    next.key = key;
    next.rate = rate;
    next.mode = reading;
    next.recording = input.recording;
    next.record_until_mono = input.recording ? input.record_until : 0;
    const bool same = next.key == current_.key && next.rate == current_.rate && next.mode == current_.mode &&
                      next.recording == current_.recording && next.record_until_mono == current_.record_until_mono;
    if (same && current_.policy_id != 0) return std::nullopt;
    next.policy_id = current_.policy_id + 1;
    current_ = next;
    return current_;
}

}  // namespace pi::decide
