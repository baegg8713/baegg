// 노트북 화면 요청 조건(FPS·판독 종류·키)을 정하는 부품입니다(버스를 모른다).
// 원본: legacy/pi_app/decision.py advance_video 의 앞부분(자동 모드 FPS 표, 전투 FPS, '사진 한 장' 요청 키, 전투 불가 기록 FPS).
// 조건이 바뀔 때만 policy_id 를 올려, 화면 adapter·해석 계층이 이전 조건의 늦은 프레임을 버리게 한다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "decide/battle_camera.hpp"
#include "decide/status_view.hpp"
#include "messages/frame.hpp"

namespace pi::decide {

// kRejectionRecordFps·kRejectionRecordSeconds 는 전투 불가 신호(C2S 0x30DE) 뒤 영상 저장 요청 속도와 기간입니다.
// 노트북 송신 기록과 Pi 수신 기록을 같은 구간으로 대조하려고 고정값으로 둔다.
inline constexpr int kRejectionRecordFps = 20;
inline constexpr double kRejectionRecordSeconds = 20;

// video_mode_known 은 UI 영상 모드 문자열이 알려진 값('자동'·'20 FPS'·'사진 한 장'·'무시')인지입니다.
// 모르는 모드로 요청 속도를 정하지 않으려고 명령 단계에서 거른다.
bool video_mode_known(const std::string& mode);

// VideoInput 은 요청 조건을 정하는 데 필요한 지금 상태입니다.
// battle_active 는 캡처 중·연결 유지·전투 중, retreat 는 이 전투의 계획이 퇴각 단계(판독을 퇴각 창으로)인지다.
struct VideoInput {
    DisplayStage stage = DisplayStage::Connecting;
    std::string mode = "자동";
    int shot = 0;
    BattleKey battle_key;
    bool battle_active = false;
    bool has_pattern = false;
    bool retreat = false;
    std::optional<std::int64_t> recording;
    double record_until = 0;
};

// VideoPolicy 는 지금 요청 조건과 '사진 한 장' 요청 키를 들고 있습니다.
// '사진 한 장'은 shot 번호가 바뀔 때만 새 키를 만들어야 같은 사진을 계속 다시 요청하지 않는다.
class VideoPolicy {
public:
    // update 는 지금 상태로 요청 조건을 다시 정하고, 바뀌었으면 policy_id 를 올린 새 조건을 돌려줍니다(같으면 비어 있음).
    // 같은 조건이면 policy_id 를 유지해야 진행 중인 프레임이 버려지지 않는다.
    std::optional<msg::FramePolicy> update(const VideoInput& input);

    // current 는 지금 요청 조건입니다(처음에는 policy_id 0 의 쉼).
    // 엔진이 늦게 온 판독을 policy_id 로 거르고 화면에 요청 FPS 를 보여 주는 데 쓴다.
    const msg::FramePolicy& current() const { return current_; }

private:
    msg::FramePolicy current_;
    std::optional<std::pair<msg::FrameKey, msg::ReadingMode>> single_request_;
};

}  // namespace pi::decide
