// 화면 표시용 문구(표시 단계·객체 목록·상단 요약)를 만드는 순수 함수입니다.
// 원본: legacy/pi_app/state.py(display, rejection_notice_tag), legacy/pi_app/decision.py(entity_rows), legacy/pi_app/ui.py(refresh 의 상단 문구).
// 표시 단계 문구는 Python 과 글자 하나까지 같게 두고, 판단 분기는 문구 대신 DisplayStage 로 한다.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "decide/hunter.hpp"
#include "decide/screen_mapping.hpp"
#include "messages/state.hpp"
#include "messages/ui.hpp"

namespace pi::decide {

// DisplayStage 는 사용자에게 보이는 단계입니다(Phase 보다 세분: 패턴 읽기·전투종료·귓속말 확인).
// 영상 요청 속도를 이 단계로 정하므로, 문구가 아니라 이 값으로 분기한다.
enum class DisplayStage { Connecting, PatternReading, Battle, Waiting, Blocked, Ended, WhisperWait, Ready };

// display_stage_text 는 단계의 화면 문구입니다(Python display 의 첫 값).
// 영상 요청 키·진단 기록·화면이 Python 과 같은 문구를 써야 기존 로그와 비교할 수 있다.
const char* display_stage_text(DisplayStage stage);

// Display 는 상단에 보일 (단계, 세부 사유)입니다.
// 화면 문구와 판단 분기(stage)를 함께 들고 다녀, 문구 비교 없이 단계로 분기하게 한다.
struct Display {
    DisplayStage stage = DisplayStage::Connecting;
    std::string reason;
    std::string text() const { return display_stage_text(stage); }
};

// display 는 상태 스냅숏과 판단 계층이 가진 배치 문구(pattern)로 표시 단계를 정합니다(Python CharacterState.display).
// 상태 계층은 배치를 모르므로(영상 판독은 판단 계층 소유) 여기서 둘을 합친다. now_mono 는 '전투종료' 표시 마감과 비교한다.
Display display(const msg::StateSnapshot& state, const std::optional<std::string>& pattern, double now_mono,
                const std::string& video_detail = "");

// rejection_notice_tag 는 최근 5초 안에 받은 0x30DE 값을 "[전투 거부(a,b)]" 로 돌려줍니다(아니면 빈 문자열).
// 캡처가 멈추거나 연결이 끊긴 뒤에는 오래된 값이 남아 보이지 않게 한다.
std::string rejection_notice_tag(const msg::StateSnapshot& state, double now_mono);

// entity_rows 는 객체 목록 행을 만듭니다(Python DecisionRuntime.entity_rows).
// 자동 우클릭이 왜 그 객체를 고르지 않는지 보이도록 Hunter 와 같은 제외 판정과 클릭 범위 검사를 그대로 쓴다. now 는 epoch 초.
std::vector<msg::EntityRow> entity_rows(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                        const Hunter& hunter, double now);

// status_header 는 상단 상태 줄입니다(Python ui.refresh 의 self.status 문구).
// "[단계] [전투 거부(a,b)] 사유 | 캐릭터 … | 위치 … | 포만감 … | 맵 …" 모양을 Python 판과 같게 만든다.
std::string status_header(const msg::StateSnapshot& state, const Display& shown, const std::string& rejection_tag);

}  // namespace pi::decide
