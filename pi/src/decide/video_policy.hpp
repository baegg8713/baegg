/*
 * [파일 개요: decide/video_policy.hpp]
 * (앱으로서 설명) Pi 는 노트북 화면을 계속 받지 않고 "필요할 때 필요한 만큼"만 요청합니다(노트북 CPU·네트워크 절약).
 *   이 부품이 지금 상황(표시 단계, UI 영상 모드, 전투 중인지, 배치를 읽었는지, 퇴각 중인지, 전투 불가 기록 중인지)으로
 *   요청 조건 msg::FramePolicy - 초당 몇 장(rate), 받은 사진으로 무엇을 판독할지(mode: None/Pattern/Camera/Retreat),
 *   요청 키(key) - 를 정합니다. 결과는 화면 adapter(요청 속도)와 해석 계층 vision(판독 종류)이 받습니다.
 * (개발지식을 위한 설명) 변경 감지(change detection)와 세대 번호(generation id): 조건이 실제로 바뀔 때만 policy_id 를 1 올려
 *   새 정책을 발행합니다. 비동기로 늦게 도착한 프레임·판독 결과에는 그것을 요청할 때의 policy_id 가 붙어 있어,
 *   현재 id 와 다르면 버립니다(옛 조건으로 찍은 사진을 새 판단에 쓰지 않음). 바뀌지 않았는데 id 를 올리면
 *   진행 중인 정상 프레임까지 버려지므로 "같으면 그대로"가 중요합니다.
 * (언어/문법 설명) 상태(current_, single_request_)를 가진 작은 class 와 입력 묶음 struct(VideoInput)로 구성됩니다.
 */
// 노트북 화면 요청 조건(FPS·판독 종류·키)을 정하는 부품입니다(버스를 모른다).
// 원본: legacy/pi_app/decision.py advance_video 의 앞부분(자동 모드 FPS 표, 전투 FPS, '사진 한 장' 요청 키, 전투 불가 기록 FPS).
// 조건이 바뀔 때만 policy_id 를 올려, 화면 adapter·해석 계층이 이전 조건의 늦은 프레임을 버리게 한다.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>  // (언어/문법 설명) <utility>: std::pair, std::make_pair, std::move 등.

#include "decide/battle_camera.hpp"
#include "decide/status_view.hpp"
#include "messages/frame.hpp"

namespace pi::decide {

// kRejectionRecordFps·kRejectionRecordSeconds 는 14번 공지의 어두운 픽셀 판정 뒤 영상 저장 요청 속도와 기간입니다.
// 노트북 송신 기록과 Pi 수신 기록을 같은 구간으로 대조하려고 고정값으로 둔다.
inline constexpr int kRejectionRecordFps = 20;
inline constexpr double kRejectionRecordSeconds = 18;

// video_mode_known 은 UI 영상 모드 문자열이 알려진 값('자동'·'20 FPS'·'사진 한 장'·'무시')인지입니다.
// 모르는 모드로 요청 속도를 정하지 않으려고 명령 단계에서 거른다.
bool video_mode_known(const std::string& mode);

/*
 * (앱으로서 설명) 판단 엔진(DecisionEngine::advance_video)이 매 Tick 채워 넘기는 현재 상황입니다.
 *   mode 는 UI 의 영상 모드 선택('자동'/'20 FPS'/'사진 한 장'/'무시'), shot 은 '사진 한 장' 버튼을 누른 횟수,
 *   recording 은 전투 불가 기록 ID(14번 공지의 어두운 픽셀 판정 뒤 18초 동안 있음)입니다.
 * (개발지식을 위한 설명) 매개변수가 많은 함수 대신 입력을 struct 하나로 묶으면(Parameter Object) 호출부에서
 *   필드 이름으로 채우게 되어 순서 실수를 막고, 테스트에서 일부만 바꿔 쓰기 쉽습니다.
 */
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
    std::optional<std::int64_t> recording;  // (언어/문법 설명) std::int64_t: 64비트 부호 있는 정수(나노초 기록 ID 를 담을 만큼 큼).
    double record_until = 0;
    bool portraits = false;
    bool mobile_viewing = false;
    double hp_center_offset = 0; // HP바 아래 끝 → 몬스터 중심 거리(frame px). 전투 입력 설정 hp_offset_px 에서 바꾼다
    std::optional<msg::ColorDetectParams> color;  // 이 전투가 색상 식별 모드면 판독 조건(Pattern·Camera 판독에 싣는다)
};

/*
 * (앱으로서 설명) 현재 요청 조건을 기억하고 update 때마다 새 조건과 비교합니다.
 *   '사진 한 장' 모드는 버튼을 누를 때마다(shot 이 바뀔 때만) 새 요청 키를 만들어 한 장씩만 받게 합니다.
 */
// VideoPolicy 는 지금 요청 조건과 '사진 한 장' 요청 키를 들고 있습니다.
// '사진 한 장'은 shot 번호가 바뀔 때만 새 키를 만들어야 같은 사진을 계속 다시 요청하지 않는다.
class VideoPolicy {
public:
    // update 는 지금 상태로 요청 조건을 다시 정하고, 바뀌었으면 policy_id 를 올린 새 조건을 돌려줍니다(같으면 비어 있음).
    // 같은 조건이면 policy_id 를 유지해야 진행 중인 프레임이 버려지지 않는다.
    std::optional<msg::FramePolicy> update(const VideoInput& input);

    // current 는 지금 요청 조건입니다(처음에는 policy_id 0 의 쉼).
    // 엔진이 늦게 온 판독을 policy_id 로 거르고 화면에 요청 FPS 를 보여 주는 데 쓴다.
    const msg::FramePolicy& current() const { return current_; }  // (언어/문법 설명) const 참조 반환 + const 멤버 함수: 복사 없이 읽기 전용으로 내부 값을 보여 준다.

private:
    msg::FramePolicy current_;
    std::optional<std::pair<msg::FrameKey, msg::ReadingMode>> single_request_;  // (언어/문법 설명) optional<pair<A,B>>: 값 두 개 묶음이 있거나 없음. ->first / ->second 로 꺼낸다.
};

}  // namespace pi::decide
