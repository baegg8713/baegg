/*
 * [파일 개요: decide/status_view.hpp]
 * (앱으로서 설명) 화면(UI) 맨 위의 상태 줄과 "객체 목록" 표를 만드는 함수들입니다. 판단 계층이 10Hz 로 UiView 메시지를
 *   만들 때 여기서 문구를 얻습니다. 또 DisplayStage(표시 단계)는 문구뿐 아니라 영상 요청 속도(VideoPolicy)를 정하는
 *   기준이기도 합니다 - 예: "전투 가능"이면 화면을 받지 않고(0 FPS), "게임 접속 시도 중"이면 20 FPS 로 받습니다.
 * (개발지식을 위한 설명) "표시 문자열로 분기하지 않는다": 사람이 읽는 문구는 바뀌기 쉬우므로 프로그램 분기는 enum 으로 하고,
 *   문구는 enum 에서 만들어 냅니다. 문구를 바꿔도 로직이 깨지지 않습니다.
 *   UI 는 다른 계층 객체를 모르므로 이 판단 계층이 완성된 문자열을 메시지(msg::EntityRow 등)로 넘겨줍니다(뷰 모델 패턴).
 * (언어/문법 설명) enum class(범위 있는 열거형), 멤버 함수가 있는 struct, 기본 인자를 씁니다.
 */
// 화면 표시용 문구(표시 단계·객체 목록·상단 요약)를 만드는 순수 함수입니다.
// 원본: legacy/pi_app/state.py(display, rejection_notice_tag), legacy/pi_app/decision.py(entity_rows), legacy/pi_app/ui.py(refresh 의 상단 문구).
// 표시 단계 문구는 Python 과 글자 하나까지 같게 두고, 판단 분기는 문구 대신 DisplayStage 로 한다.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "decide/hunter.hpp"  // (개발지식을 위한 설명) entity_rows 가 Hunter 의 유형 기준(excluded_type)을 물어보기 때문에 hunter.hpp 가 필요하다.
#include "decide/screen_mapping.hpp"
#include "messages/state.hpp"
#include "messages/ui.hpp"

namespace pi::decide {

/*
 * (앱으로서 설명) 사용자가 보는 진행 단계 8가지입니다. 상태 계층의 Phase(패킷만으로 정한 단계)에 판단 계층만 아는 정보
 *   (전투 배치를 읽었는지, 전투종료 표시 시간, 귓속말 확인 중)를 더해 더 잘게 나눕니다.
 * (언어/문법 설명) enum class: 값 이름이 DisplayStage::Battle 처럼 범위 안에 있고, 정수로 암시적 변환되지 않아 안전합니다.
 */
// DisplayStage 는 사용자에게 보이는 단계입니다(Phase 보다 세분: 패턴 읽기·전투종료·귓속말 확인).
// 영상 요청 속도를 이 단계로 정하므로, 문구가 아니라 이 값으로 분기한다.
enum class DisplayStage { Connecting, PatternReading, Battle, Waiting, Blocked, Ended, WhisperWait, Ready };

// display_stage_text 는 단계의 화면 문구입니다(Python display 의 첫 값).
// 영상 요청 키·진단 기록·화면이 Python 과 같은 문구를 써야 기존 로그와 비교할 수 있다.
const char* display_stage_text(DisplayStage stage);  // (언어/문법 설명) const char* 반환: 문자열 리터럴(정적 수명)의 주소를 돌려주므로 복사·할당이 없다.

// Display 는 상단에 보일 (단계, 세부 사유)입니다.
// 화면 문구와 판단 분기(stage)를 함께 들고 다녀, 문구 비교 없이 단계로 분기하게 한다.
struct Display {
    DisplayStage stage = DisplayStage::Connecting;
    std::string reason;
    std::string text() const { return display_stage_text(stage); }  // (언어/문법 설명) 클래스 안 인라인 멤버 함수. const char* 를 std::string 반환값으로 암시적 변환한다.
};

/*
 * (앱으로서 설명) 상태 스냅숏 + 판단 계층이 가진 전투 배치 문구로 지금 표시 단계를 정합니다. 우선순위:
 *   접속 중/오프라인 → 전투(배치를 읽었으면 "전투", 아니면 "전투 패턴 읽기") → 대기 → 전투 불가 → 전투종료(1초) → 귓속말 확인 → 전투 가능.
 * (언어/문법 설명) 기본 인자 video_detail = "" 는 선언(헤더)에만 쓰고 정의(.cpp)에서는 다시 쓰지 않습니다.
 */
// display 는 상태 스냅숏과 판단 계층이 가진 배치 문구(pattern)로 표시 단계를 정합니다(Python CharacterState.display).
// 상태 계층은 배치를 모르므로(영상 판독은 판단 계층 소유) 여기서 둘을 합친다. now_mono 는 '전투종료' 표시 마감과 비교한다.
Display display(const msg::StateSnapshot& state, const std::optional<std::string>& pattern, double now_mono,
                const std::string& video_detail = "");

// rejection_notice_tag 는 최근 5초 안에 받은 0x30DE 값을 "[전투 거부(a,b)]" 로 돌려줍니다(아니면 빈 문자열).
// 캡처가 멈추거나 연결이 끊긴 뒤에는 오래된 값이 남아 보이지 않게 한다.
std::string rejection_notice_tag(const msg::StateSnapshot& state, double now_mono);

/*
 * (앱으로서 설명) UI 의 "객체 목록" 표 각 행(ID·분류·게임 좌표·내 기준 차이·화면 좌표·마지막 수신·판정)을 만듭니다.
 *   마지막 "판정" 열은 자동 사냥과 똑같은 규칙(exclusion_reason → 유형 기준 → 클릭 범위)으로 계산하므로,
 *   사용자는 "왜 저 몬스터를 안 누르지?"를 화면에서 바로 확인할 수 있습니다.
 */
// entity_rows 는 객체 목록 행을 만듭니다(Python DecisionRuntime.entity_rows).
// 자동 우클릭이 왜 그 객체를 고르지 않는지 보이도록 Hunter 와 같은 제외 판정과 클릭 범위 검사를 그대로 쓴다. now 는 epoch 초.
std::vector<msg::EntityRow> entity_rows(const msg::StateSnapshot& state, const ScreenMapping& mapping,
                                        const Hunter& hunter, double now);

// status_header 는 상단 상태 줄입니다(Python ui.refresh 의 self.status 문구).
// "[단계] [전투 거부(a,b)] 사유 | 캐릭터 … | 위치 … | 포만감 … | 맵 …" 모양을 Python 판과 같게 만든다.
std::string status_header(const msg::StateSnapshot& state, const Display& shown, const std::string& rejection_tag);

}  // namespace pi::decide
