/*
 * [파일 개요] ui/model.hpp
 * (앱으로서 설명) 메인 창에 보이는 모든 값과 모든 버튼 동작을 가진 UiModel 의 선언. 탭 구성은 대략:
 *   상단(상태 줄·자동 우클릭 켜기/끄기·전체 입력 중단) / 연결 탭(캡처 어댑터·블루투스 HID·영상 모드·수신 화면 보기) /
 *   보정 탭(좌상단 기록으로 화면 좌표 보정·Y 보정·객체 목록 미리보기) / 전투 탭(전투 입력 거리·시간·시퀀스 편집, 귓속말·사망 표시) /
 *   시퀀스 탭(사용자 시퀀스 버튼 실행·편집, 자유 편집기) / 아래 로그 창.
 * (개발지식을 위한 설명) 들어오는 쪽: apply(메시지) 오버로드들이 엔진이 보낸 사실(UiView 10Hz, CommandReply, LogLine ...)을 반영.
 *   나가는 쪽: 버튼 메서드들이 명령 메시지에 request_id 를 붙여 publish(send) 하고, 답(CommandReply)을 id 로 짝지어
 *   실패면 오류 창, 성공이면 on_ok 콜백을 실행한다. 이것이 비동기 요청-응답(correlation id) 패턴이다.
 *   상태의 '주인'은 UI 가 아니다: 보정·사냥 여부는 판단 계층, 사망·귓속말 표시는 상태 계층이 가진다. UI 는 명령만 보내고
 *   결과를 UiView 로 다시 받아 보여 준다(단방향 데이터 흐름). 그래서 UI 가 꺼져도 엔진 상태는 일관된다.
 */
// 메인 창의 화면 모델입니다(Python ui.Application·SequenceButtons·BattleInputEditor 의 ImGui 없는 부분).
// 받은 메시지로 표시 값을 만들고 버튼 동작을 명령 메시지로 바꾸는 일을 그리기 코드와 떼어, ImGui·SDL 없이 버스만으로 테스트하려고 둡니다.
// 메인(렌더) 스레드 전용이다. 메시지는 Inbox 가 엔진 스레드에서 복사해 두고 렌더 루프가 apply 로 넘긴다.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/common.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"
#include "common/input_settings.hpp"
#include "common/reconnect_settings.hpp"
#include "common/sequence_buttons.hpp"
#include "ui/inbox.hpp"
#include "ui/sequence_editor_model.hpp"

namespace pi::ui {

// kLogLimit·kLogTrim 은 로그 창 줄 수 한계와 넘었을 때 앞에서 지우는 줄 수입니다.
// Python 이 Text 위젯이 끝없이 커져 느려지지 않게 600줄을 넘으면 앞 99줄을 지우던 것과 같다.
inline constexpr std::size_t kLogLimit = 600;
inline constexpr std::size_t kLogTrim = 99;

// kPendingLimit 은 답을 기다리는 명령을 기억할 최대 개수입니다.
// 처리할 계층이 붙지 않은 조립(예: 시퀀스 만들기 단독 실행)에서는 답이 오지 않으므로, 오래된 것부터 잊어 메모리가 늘지 않게 한다.
inline constexpr std::size_t kPendingLimit = 1000;

// Popup 은 사용자에게 띄울 알림 창 하나입니다(Python messagebox.showerror/showinfo 대신).
// (앱으로서 설명) 오류/안내 대화상자 하나. popups 큐에 쌓여 views.cpp 가 하나씩 모달 창으로 보여 준다.
struct Popup {
    std::string title;
    std::string text;
    bool error = true;
};

// InterfaceChoice 는 어댑터 선택 목록 한 줄입니다(name 은 캡처에 넘길 이름, label 은 보일 문구).
struct InterfaceChoice {
    std::string name;
    std::string label;
};

// SequenceButton 은 시퀀스 탭 버튼 하나입니다(sequence_buttons.json 의 {"name", "steps"}).
// 휴대폰 패널도 같은 목록을 읽으므로 모양과 검사는 common 에 하나만 둔다.
using SequenceButton = common::SequenceButton;

// ButtonEditSession 은 시퀀스 버튼 편집 창 하나의 상태입니다(Python SequenceButtons.edit 의 Toplevel).
// index 가 목록 길이와 같으면 새 버튼이다. 저장 요청을 보낸 뒤 ConfigSaved 가 올 때까지 save_request 를 기억한다.
// (개발지식을 위한 설명) 편집 '세션'을 값으로 표현해 std::optional 에 담는다. 값이 있으면 창이 열린 것, 없으면 닫힌 것 — 창 열림 상태와 데이터가 따로 놀 수 없다.
struct ButtonEditSession {
    int index = 0;
    std::string name;
    SequenceEditorModel editor;
    std::uint64_t save_request = 0;
    std::vector<SequenceButton> pending_items;
    std::string renamed_from;  // 저장 중인 이름 바꾸기의 옛 이름(휴대폰 배정도 새 이름으로 옮기려고 기억한다)
};

// BattleEditSession 은 전투 시퀀스 편집 창 하나의 상태입니다(Python BattleInputEditor.edit 의 Toplevel).
// pointer 는 설정 안의 시퀀스 위치(예: /targets/0/attack)다.
struct BattleEditSession {
    std::string title;
    nlohmann::json::json_pointer pointer;  // (언어/문법 설명) JSON Pointer(RFC 6901): "/targets/0/attack" 같은 경로로 JSON 안의 한 위치를 가리키는 표준 표기.
    bool attack_note = false;
    SequenceEditorModel editor;
    std::uint64_t save_request = 0;
};

// BattleTargetFields 는 전투 대상 한 줄의 입력칸(앞쪽 거리·속도 측정 화살표)입니다.
// InputEditSession 은 입력 설정 탭의 시퀀스 편집 창 하나입니다.
// 어느 입력(재접속이면 몇 번째 파일)을 고치는지에 따라 저장 경로(입력 설정·포만감.json·재접속 파일)가 달라 함께 기억한다.
struct InputEditSession {
    common::InputKind kind;
    int file_index = 0;
    std::string title;
    SequenceEditorModel editor;
    std::uint64_t save_request = 0;
};

struct BattleTargetFields {
    std::string lead_px;
    std::string pan_ms;
};

// UiModel 은 메인 창 전체의 화면 모델입니다.
// 표시 값은 public 필드와 *_text() 함수로 보이고, 버튼은 같은 이름의 메서드를 부른다. 명령은 모두 버스로 보낸다.
/*
 * (앱으로서 설명) 화면의 단일 진실 원천(single source of truth). views.cpp 는 이 객체의 public 필드를 읽고 쓰며 메서드를 부를 뿐이다.
 * (개발지식을 위한 설명) 스레드: 메인(렌더) 스레드 전용이라 락이 없다. 엔진 스레드 메시지는 Inbox 를 거쳐서만 들어온다.
 *   테스트(tests/ui/test_ui_model.cpp)는 Bus 와 UiModel 만 만들어 apply 로 메시지를 넣고, bus::Recorder 로 나간 명령을 확인한다.
 * (언어/문법 설명) apply 를 메시지 타입별로 여러 개 선언한 것은 함수 오버로딩(overloading): 인자 타입으로 어느 함수가 불릴지 컴파일러가 고른다.
 *   apply(const InboxItem&) 는 std::visit 으로 variant 안의 실제 타입에 맞는 오버로드로 넘긴다.
 */
class UiModel {
public:
    // ClockText 는 로그 줄 앞에 붙일 시각 문자열을 만드는 함수입니다(테스트가 고정값을 넣는다).
    using ClockText = std::function<std::string()>;  // (개발지식을 위한 설명) 시계를 주입 가능하게 해 테스트가 고정 시각을 넣는다(결정적 테스트). 실제로는 local_clock_text.

    // 생성자는 명령을 보낼 버스와 시퀀스 파일 기본 폴더(pi/)를 받습니다.
    // sequence_dir 은 편집기 경로 입력칸의 기본값이자 상대 경로의 기준이다.
    UiModel(bus::Bus& bus, std::string sequence_dir, ClockText clock = {});
    UiModel(const UiModel&) = delete;
    UiModel& operator=(const UiModel&) = delete;

    // ---------------------------------------------------------------- 받은 메시지 반영

    // apply 는 받은 메시지 하나를 화면 모델에 반영합니다(우편함에서 꺼낸 순서대로 렌더 스레드가 부른다).
    // 메시지 종류마다 오버로드를 두어, 테스트가 Inbox 없이 메시지를 바로 넣어 볼 수 있게 한다.
    // UiView 는 안내 문구·선택 상태를 맞춘다('캐릭터 상태 →' 로그는 판단 계층이 남긴다).
    // (앱으로서 설명) 아래 apply 가 Inbox 의 메시지 종류와 1:1 이다.
    void apply(const InboxItem& item);
    void apply(const msg::UiView& view);
    void apply(const msg::LogLine& line);
    void apply(const msg::InterfacesListed& listed);
    void apply(const msg::CommandReply& reply);
    void apply(const msg::FeedStatus& feed);
    void apply(const msg::HidStatus& status);
    void apply(const msg::BattleInputsView& view);
    void apply(const msg::InputSettingsView& view);
    void apply(const msg::ReconnectSettingsView& view);
    void apply(const msg::CameraProfilesView& view);
    void apply(const msg::ConfigLoaded& loaded);
    void apply(const msg::JsonFileRead& read);
    void apply(const msg::JsonFileWritten& written);
    void apply(const msg::ConfigSaved& saved);
    void apply(const msg::MobilePanelStatus& status);
    void apply(const msg::Shutdown& shutdown);

    // ---------------------------------------------------------------- 시작·종료

    // start 는 창을 띄운 직후 한 번 부릅니다: 어댑터 목록과 현재 영상 모드를 요청한다.
    // Python 이 시작할 때 capture.adapters() 를 부르던 것과, 판단 계층이 UI 의 영상 모드를 처음부터 알게 하려는 것이다.
    void start();

    // request_close 는 창 닫기에서 Shutdown 을 보냅니다. 두 번 불려도 한 번만 보낸다.
    void request_close();
    // shutdown_received 는 버스에서 Shutdown 을 받았는지입니다(렌더 루프가 끝낼지 판단한다).
    // 다른 곳(신호 처리 등)에서 앱을 끝낼 때 UI 도 함께 끝나게 하려는 것이다.
    bool shutdown_received() const { return shutdown_received_; }

    // ---------------------------------------------------------------- 상단

    // toggle_hunt 는 '자동 우클릭 켜기/끄기' 입니다: 사냥 중이면 StopInputs, 아니면 최소 포만감을 읽어 StartHunting.
    // 켤 수 있는지(캡처·BLE·보정)는 판단 계층이 정하고, 실패 사유는 CommandReply 로 받아 오류 창에 보인다.
    // (앱으로서 설명) '자동 우클릭' = 필드 자동 사냥(decide/hunter.cpp). 화면의 몬스터를 골라 HID 우클릭을 보낸다.
    void toggle_hunt();
    // stop_inputs 는 '전체 입력 중단' 입니다(StopInputs, 안내 문구 '입력 중단').
    // 캡처 중지·블루투스 해제·실행 중단 버튼이 모두 이 한 경로로 입력을 멈춘다(Python 과 같다).
    void stop_inputs();
    void test_rejection14();
    void toggle_shuffle();

    // ---------------------------------------------------------------- 연결 탭

    // list_interfaces·start_capture·stop_capture·save_recent_packets 는 연결 탭 어댑터 버튼입니다(캡처 adapter 명령).
    // start_capture 는 어댑터가 없으면 '어댑터를 선택하세요.' 오류를 띄우고 보내지 않는다.
    // stop_capture 는 Python 처럼 보정 기록 취소 → 입력 중단 → 캡처 중지 순서로 보낸다(낡은 좌표로 입력하지 않게).
    void list_interfaces();
    void start_capture();
    void stop_capture();
    void save_recent_packets();
    // ble_start·ble_disconnect·test_mouse 는 블루투스 버튼입니다(HidControl, 마우스 테스트는 (960,540) goto 한 단계).
    // 해제는 입력을 먼저 멈춰, 중지가 끝나기 전에 새 입력이 나가지 않게 한다.
    void ble_start();
    void ble_disconnect();
    void test_mouse();

    // ---------------------------------------------------------------- 보정 탭

    // corner_* 는 보정 탭 좌상단 기록 버튼입니다(Corner* 명령). 성공하면 Python 과 같은 안내 로그를 남긴다.
    // 보정 상태의 주인은 판단 계층이라 UI 는 명령만 보내고, 결과는 UiView 의 corner_* 로 다시 받는다.
    // corner_delete_selected 는 표에서 고른 기록 번호를, corner_clear 는 진행 중 기록 취소 뒤 전체 삭제를 보낸다.
    // (앱으로서 설명) 좌표 보정: 캐릭터를 게임 화면 좌상단(240,0)으로 직접 우클릭해 이동시키고, 패킷의 게임 좌표 변화로 '게임 타일 → 화면 픽셀' 변환을 맞춘다(ARCHITECTURE §9.2).
    void corner_begin();
    void corner_finish();
    void corner_apply();
    void corner_cancel();
    void corner_delete_selected();
    void corner_clear();
    // save_click_offset 은 우클릭 Y 보정을 실수로 읽어 SetClickOffset 으로 보냅니다.
    // NaN·무한대가 저장되면 이후 모든 클릭 좌표 계산이 깨지므로 보내기 전에 거부한다.
    void save_click_offset();
    // reset_mapping 은 보정을 지우고(ResetMapping) Y 보정 입력칸을 기본값 -80 으로 되돌립니다.
    // 완료된 이동 기록은 지우지 않아 같은 기록으로 다시 보정할 수 있다(판단 계층 몫).
    void reset_mapping();
    // preview_selected 는 객체 목록에서 고른 객체로 커서만 옮기라고 보냅니다(PreviewTarget, 클릭 없음).
    // 자동 우클릭을 켜기 전에 보정이 맞는지 눈으로 확인하는 기능이다. 선택이 없으면 오류 창.
    void preview_selected();

    // ---------------------------------------------------------------- 전투 탭

    // save_battle_numbers 는 '거리·시간 저장' 입니다: 세 대상의 거리·시간과 퇴각 간격을 정수로 읽어 SaveBattleInputs.
    // 사본을 고쳐 화면 쪽 검사를 먼저 하고 보내므로, 실패해도 받은 설정(battle_data)은 그대로다.
    // (앱으로서 설명) 전투 탭: 전투 중 화면을 판독(미니맵·체력바)해 적 부대를 조준·공격·퇴각하는 자동 입력(decide/battle_camera.cpp)의 설정을 고친다.
    void save_battle_numbers();
    // set_battle_mode 는 전투 모드 버튼입니다(false = 1번 HP바 식별, true = 2번 색상 식별). 바로 저장하고 다음 전투부터 적용된다.
    // 두 모드가 한 전투 안에서 섞이면 기준점이 어긋나므로, 진행 중인 전투는 시작할 때의 모드로 끝난다(판단 계층이 고정).
    void set_battle_mode(bool color);
    // save_color_settings 는 '색상 설정 저장' 입니다: 색상 식별 입력칸을 표의 형식(정수·실수·켜기)으로 읽어 SaveBattleInputs.
    // 저장 전에 공용 검사를 먼저 해, 틀린 값은 판단 계층에 보내기 전에 칸 이름과 범위로 알려 준다.
    void save_color_settings();
    // reset_color_fields 는 '기본값 복원' 입니다: 입력칸만 기본값으로 바꾸고 저장은 하지 않는다.
    // 실험값을 고치다 처음 값으로 돌아갈 때 저장 전에 확인할 수 있게 한다.
    void reset_color_fields();
    // load_profile_fields 는 고른 (아군·대상·순번) 칸의 이동 시간을 입력칸에 채웁니다(없으면 비움).
    // 콤보를 바꿀 때마다 불러, 화면이 항상 고른 칸의 값을 보여 주게 한다.
    void load_profile_fields();
    // save_camera_profile 은 '현재 값 저장' 입니다: 고른 칸의 화살표·시간을 SaveCameraProfile 로 보낸다.
    // 학습 전에도 사용자가 맞춘 시간으로 첫 이동을 보내게 한다.
    void save_camera_profile();
    // reset_camera_profiles 는 '이 칸 초기화'(all=false)·'학습 데이터 초기화'(all=true) 입니다.
    // 사냥터가 바뀌어 배운 시간이 맞지 않을 때 다시 배우게 한다.
    void reset_camera_profiles(bool all);
    // profile_stats_text 는 고른 칸의 학습 표본·성공·실패·성공률·평균 추가 이동 문구입니다.
    // 표의 값을 믿어도 되는지 화면에서 바로 판단하게 한다.
    std::string profile_stats_text() const;
    // open_battle_edit 는 전투 시퀀스 편집 창을 엽니다. pointer 예: "/start", "/targets/0/attack", "/retreat/open".
    // 편집기 검사는 그 자리에 끼운 전체 설정을 검사해, 시퀀스만 보면 맞아도 결합 후 틀리는 경우(공격+복귀)를 잡는다.
    void open_battle_edit(const std::string& title, const std::string& pointer);
    // save_battle_edit 는 '시퀀스 적용 및 저장' 입니다. 성공 답이 오면 창을 닫고, 실패하면 창을 열어 둔 채 오류를 보인다.
    // 사용자가 편집 내용을 잃지 않고 고칠 수 있게 하려는 것이다(Python 과 같다).
    void save_battle_edit();
    // close_battle_edit 는 저장하지 않고 편집 창을 닫습니다(창의 X).
    // 편집기는 사본을 고치므로 닫아도 설정이 바뀌지 않는다.
    void close_battle_edit();

    // save_input_priorities 는 입력 설정 탭의 '우선순위 저장' 입니다(SaveInputSettings, 시퀀스는 받은 값 그대로).
    // 우선순위만 고쳐도 판단 계층이 전체 설정을 다시 검사하게 하려고 설정 전체를 보낸다.
    void save_input_priorities();
    // reset_input_priorities 는 화면의 우선순위를 기본값으로 되돌립니다(저장은 '우선순위 저장' 을 눌러야 한다).
    // 실수로 누른 기본값이 바로 사냥에 적용되지 않게 저장을 따로 둔다.
    void reset_input_priorities();
    // open_input_edit 는 입력의 시퀀스 편집 창을 엽니다. 재접속이면 file_index 번째 파일을 읽어 채운다.
    // 출처마다 처음 값을 가져오는 곳이 달라(받은 설정·포만감·파일) 여기서 나눈다.
    void open_input_edit(common::InputKind kind, int file_index = 0);
    // save_input_edit 는 편집 창의 '적용 및 저장' 입니다. 입력 설정·포만감은 판단 계층에, 재접속 파일은 저장 adapter 에 보낸다.
    // 성공 답이 오면 창을 닫고, 실패하면 열어 둔 채 오류를 보여 편집 내용을 잃지 않게 한다.
    void save_input_edit();
    // reset_input_edit 는 편집 중인 시퀀스를 기본값으로 바꿉니다(입력 설정 출처만, 저장은 따로).
    // 고치다 엉킨 시퀀스를 처음 값으로 되돌리는 길을 둔다.
    void reset_input_edit();
    // close_input_edit 는 저장하지 않고 편집 창을 닫습니다.
    void close_input_edit();

    // save_reconnect_settings 는 재접속 탭의 '재접속 설정 저장' 입니다(SaveReconnectSettings).
    // 입력칸 문자열을 숫자·목록으로 바꾸고 공용 검사를 먼저 거쳐, 틀린 값은 보내기 전에 이유를 보인다.
    void save_reconnect_settings();
    // toggle_flag 는 '귓속말 확인 시작/완료'·'본캐 사망/부활' 입니다(SetManualFlag, 값 없이 뒤집기).
    // 패킷으로 확정할 수 없는 상태라 사람이 바꾸지만, 상태의 주인은 상태 계층이므로 명령으로 보낸다.
    void toggle_flag(msg::SetManualFlag::Flag flag);

    // ---------------------------------------------------------------- 시퀀스 탭

    // run_button 은 시퀀스 버튼을 눌렀을 때 그 단계를 실행합니다(RunSequence). 누르는 시점의 목록을 읽는다.
    // 자동 입력·보정과 동시에 실행되지 않게 하는 검사는 판단 계층 한 곳에 있다.
    // (앱으로서 설명) 시퀀스 탭: 사용자가 만든 '키·마우스 입력 순서(JSON)'를 버튼 하나로 실행한다(예: 포만감 회복, 거상 실행).
    void run_button(int index);
    // add_button 은 목록 끝에 새 버튼을 만드는 편집 창을 엽니다.
    // 파일 읽기에 실패했거나 아직 못 읽었으면, 저장이 기존 파일을 새 목록으로 덮어쓰므로 막는다.
    void add_button();
    // edit_button 은 index 번째 버튼(목록 길이면 새 버튼)의 편집 창을 엽니다. 편집기에는 사본을 넣는다.
    // 저장하지 않고 닫으면 원래 목록이 바뀌지 않게 하려는 것이다. 다른 편집 창이 열려 있으면 열지 않는다.
    void edit_button(int index);
    // save_button_edit 는 이름·단계를 검사해 SaveConfig(SequenceButtons)로 목록 전체를 저장합니다.
    // 화면 목록은 ConfigSaved 성공을 받은 뒤에만 바꾼다(파일 저장이 실패하면 목록이 어긋나지 않게).
    void save_button_edit();
    // close_button_edit 는 저장하지 않고 편집 창을 닫습니다(창의 X).
    // 편집기는 사본을 고치므로 닫아도 목록이 바뀌지 않는다.
    void close_button_edit();

    // ---------------------------------------------------------------- 휴대폰 탭

    // mobile_slot_of 는 index 번째 시퀀스 버튼이 휴대폰 몇 번 칸에 저장돼 있는지입니다(1~5, 없으면 0).
    // 시퀀스 탭 버튼 아래에 '휴대폰 N번' 을 보여, 어떤 버튼이 휴대폰에 올라가는지 시퀀스 탭에서도 알게 한다.
    int mobile_slot_of(std::size_t index) const;
    // mobile_slots_text 는 휴대폰 탭 배정 영역 위에 보일 안내(읽기 실패·저장 안 됨·기본 배정 중)입니다.
    // 배정 파일이 없을 때 앞 5개가 자동으로 올라간다는 사실을 화면에서 알 수 있게 한다.
    std::string mobile_slots_text() const;
    // set_mobile_slot 은 휴대폰 탭 slot 번째 칸(0~4)의 선택을 바꿉니다(빈 문자열 = 비움). 저장은 따로 누른다.
    // 여러 칸을 고친 뒤 한 번에 저장하게 해, 중간 상태가 휴대폰에 잠깐 보이지 않게 한다.
    void set_mobile_slot(int slot, const std::string& name);
    // save_mobile_slots 는 휴대폰 탭의 '휴대폰 버튼 저장' 입니다(SaveConfig(MobileSlots)).
    // 시퀀스 목록에 없는 이름은 보내기 전에 거절한다. 결과는 ConfigSaved 로 오고, 휴대폰은 다음 새로 고침 때 바뀐다.
    void save_mobile_slots();
    // revert_mobile_slots 는 고치던 선택을 버리고 저장된 배정으로 되돌립니다.
    // 실수로 바꾼 칸을 저장 전에 되돌리는 길을 둔다.
    void revert_mobile_slots();

    // ---------------------------------------------------------------- 시퀀스 편집기 버튼(어느 편집기든)

    // editor_add·editor_validate 는 '추가'·'선택 수정'·'검사' 입니다. 결과·오류를 Python 과 같은 제목의 알림 창으로 보인다.
    // 편집기 모델은 예외만 던지므로, 사용자에게 보이는 방식은 여기 한 곳에서 정한다.
    void editor_add(SequenceEditorModel& editor, bool replace);
    void editor_validate(SequenceEditorModel& editor);
    // editor_open·editor_save 는 경로 입력칸의 파일을 읽고(ReadJsonFile) 씁니다(WriteJsonFile). 파일 대화상자 대신이다.
    // 결과는 저장 adapter 가 늦게 보내므로 요청 번호로 편집기를 짝지어 둔다. 저장은 검사를 통과해야 보낸다.
    void editor_open(SequenceEditorModel& editor);
    void editor_save(SequenceEditorModel& editor);
    // editor_run 은 검사를 통과한 단계를 실행합니다(RunSequence). 실패는 '실행 오류' 창.
    // 검사를 먼저 해 반쯤 실행되는 일을 막는다(최종 검사는 판단 계층도 한다).
    void editor_run(SequenceEditorModel& editor);

    // ---------------------------------------------------------------- 표시 값

    // status_text 는 상단 상태 줄입니다('[단계] 거부표시 설명 | 캐릭터·위치·포만감·맵').
    // 판단 계층의 UiView 만으로 만들어, 엔진 내부 구조가 바뀌어도 UI 를 고치지 않게 한다.
    // (개발지식을 위한 설명) 표시 문구를 모델 함수로 만들면 그리기 없이 테스트로 문구를 고정(회귀 방지)할 수 있다.
    std::string status_text() const;
    // 아래 *_text 는 Python StringVar 하나씩에 해당하는 표시 문구입니다(문구·형식은 Python 과 같다).
    // 그리기 코드가 문구를 직접 만들지 않게 해, 문구를 테스트로 고정한다.
    std::string toggle_text() const;
    std::string capture_text() const;
    std::string ble_text() const;
    std::string screen_detail_text() const;
    std::string corner_info_text() const;
    std::string mapping_info_text() const;
    std::string battle_detail_text() const;
    std::string sequence_buttons_message() const;
    // session_open 은 편집 창(버튼·전투)이 열려 있는지입니다.
    // 열려 있는 동안 메인 창을 비활성으로 그려, 편집 중 같은 버튼을 다시 여는 일을 막는다(Python grab_set).
    // (언어/문법 설명) optional::has_value(): 값이 들어 있으면 true.
    bool session_open() const {
        return button_session.has_value() || battle_session.has_value() || input_session.has_value();
    }

    // resolve_path 는 편집기 경로 입력을 실제 경로로 바꿉니다(상대 경로는 sequence_dir 기준, 확장자가 없으면 .json).
    // Python 저장 대화상자의 defaultextension='.json' 과 같은 효과를 낸다. 빈 입력이면 빈 문자열.
    std::string resolve_path(const std::string& input) const;

    // ---------------------------------------------------------------- 그리기 코드가 읽고 쓰는 상태

    /*
     * (개발지식을 위한 설명) 여기부터는 그리기 코드가 직접 읽고 쓰는 public 필드다. ImGui 위젯(InputText, Combo, Selectable)은
     *   변수의 주소를 받아 직접 고치므로 getter/setter 보다 필드가 자연스럽다.
     *   view 는 판단 계층이 10Hz 로 보내는 화면용 요약(단계·캐릭터 위치·포만감·객체 목록·보정 정보 등).
     * (언어/문법 설명) std::deque: 앞뒤 삽입·삭제가 빠른 큐. 로그(앞에서 지움)와 팝업(앞에서 꺼냄)에 쓴다.
     */
    msg::UiView view;
    bool has_view = false;
    std::optional<msg::HidStatus> hid_status;
    std::string feed_text;
    std::string reason_text = "좌표 보정 후 자동 우클릭을 켜세요.";
    std::deque<std::string> log_lines;
    std::uint64_t log_serial = 0;        // 줄이 더해질 때마다 오른다(로그 창 자동 스크롤용)
    std::uint64_t log_drawn_serial = 0;  // 로그 창이 마지막으로 맨 아래로 내린 때의 log_serial
    std::deque<Popup> popups;

    std::vector<InterfaceChoice> interfaces;
    std::string selected_interface;   // InterfaceChoice::name

    std::string satiety_text = "0";
    std::string offset_text;
    bool offset_initialized = false;
    std::optional<std::uint16_t> selected_entity;  // (앱으로서 설명) 보정 탭 객체 목록에서 고른 게임 객체 id. 고르지 않았으면 nullopt.
    int selected_corner_record = -1;

    bool buttons_loaded = false;
    bool buttons_load_error = false;
    std::string buttons_error;
    std::vector<SequenceButton> buttons;
    std::optional<ButtonEditSession> button_session;

    // 휴대폰 탭: 패널 연결 정보, 저장된 배정(파일이 없으면 nullopt → 앞 5개), 고치는 중인 선택.
    std::optional<msg::MobilePanelStatus> mobile_status;
    bool mobile_show_key = false;
    bool mobile_slots_loaded = false;
    std::string mobile_slots_error;
    std::optional<common::MobileSlots> mobile_slots;
    common::MobileSlots mobile_slot_edits;
    bool mobile_slots_dirty = false;
    std::uint64_t mobile_slots_save_request = 0;

    std::optional<nlohmann::json> battle_data;
    std::vector<BattleTargetFields> battle_targets;
    std::string retreat_gap_text;
    std::string hp_offset_text = "100";
    // 전투 좌표 설정(미니맵 배율·흰 사각형 여유·아군 중앙 보정) 입력칸. 저장할 때 숫자로 바꿔 검증한다.
    std::string scale_x_text = "15.5";
    std::string scale_y_text = "16.0";
    std::string view_margin_text = "15";
    std::string ally_center_text = "0";
    std::optional<BattleEditSession> battle_session;
    // 전투 모드와 색상 식별 입력칸(common::kColorFields 의 키 → 문자열, 켜기 칸은 color_toggles).
    bool battle_color_mode = false;
    std::map<std::string, std::string> color_texts;
    std::map<std::string, bool> color_toggles;
    // 패턴별 이동 시간 표(camera_profiles.json 형식)와 편집 칸. 방향은 kProfileDirections 의 번호, 화살표는 0=없음·1·2.
    nlohmann::json camera_profiles = nlohmann::json{{"profiles", nlohmann::json::array()}};
    int profile_me = 1;
    int profile_target = 2;
    int profile_order = 0;
    int profile_h_arrow = 0;
    int profile_v_arrow = 0;
    std::string profile_h_ms_text = "0";
    std::string profile_v_ms_text = "0";
    // 입력 설정 탭: 받은 설정, 화면에서 고치는 우선순위, 포만감.json 시퀀스(없으면 null), 재접속 파일 경로, 편집 창.
    std::optional<common::InputSettings> input_settings;
    std::map<common::InputKind, int> input_priority_edits;
    nlohmann::json input_satiety;
    std::vector<std::string> input_reconnect_paths;
    std::optional<InputEditSession> input_session;
    // 재접속 탭: 받은 설정과 입력칸(스크립트 명령은 한 줄에 인자 하나).
    std::optional<common::ReconnectSettings> reconnect_settings;
    bool reconnect_enabled = false;
    std::string reconnect_interval_text;
    std::string reconnect_sequence_1;
    std::string reconnect_sequence_2;
    std::string reconnect_command_text;
    std::string reconnect_photo_delay_text;
    std::string reconnect_login_delay_text;

    SequenceEditorModel free_editor;   // 시퀀스 탭의 자유 편집기(실행 가능), 시퀀스 만들기 창
    std::string sequence_dir;

private:
    // Pending 은 답(CommandReply)을 기다리는 명령입니다: 실패 때 오류 창 제목과 성공 때 할 일.
    // (개발지식을 위한 설명) 보낸 명령마다 '실패하면 띄울 제목'과 '성공하면 할 일(콜백)'을 request_id 를 키로 기억한다. 답은 엔진에서 비동기로 온다.
    struct Pending {
        std::string error_title;
        std::function<void(const msg::CommandReply&)> on_ok;
    };
    // PendingFile 은 답을 기다리는 파일 읽기·쓰기입니다(어느 편집기 것인지).
    struct PendingFile {
        std::uint64_t editor_id = 0;
        bool write = false;
    };

    // send 는 request_id 를 붙여 명령을 보내고 답을 기다리는 목록에 넣습니다.
    // 답(CommandReply)을 request_id 로 짝지어 실패면 error_title 의 오류 창을, 성공이면 on_ok 를 실행한다.
    // (언어/문법 설명) 멤버 함수 템플릿. M 은 명령 메시지 타입(StartCapture 등)이고, 정의는 model.cpp 에 있다(그 .cpp 안에서만 쓰므로 헤더에 몸체가 없어도 된다).
    template <class M>
    std::uint64_t send(M message, std::string error_title = "오류",
                       std::function<void(const msg::CommandReply&)> on_ok = {});
    // next_request_id·remember 는 요청 번호를 만들고 답 기다리는 목록에 넣습니다(목록은 kPendingLimit 개까지).
    // 답이 오지 않는 조립에서도 목록이 끝없이 늘지 않게 오래된 것부터 잊는다.
    std::uint64_t next_request_id();
    void remember(std::map<std::uint64_t, Pending>::value_type entry);  // (언어/문법 설명) map 의 value_type 은 std::pair<const 키, 값>.

    // log 는 UI 가 남기는 로그 한 줄을 LogLine 으로 보냅니다(저장 adapter 가 application.log 에, 이 모델이 로그 창에 쓴다).
    void log(const std::string& text);
    // guarded 는 action 의 예외를 로그와 '오류' 창으로 보여 줍니다(Python Application.guarded).
    void guarded(const std::function<void()>& action);
    // popup 은 알림 창 하나를 줄 세웁니다(한 번에 하나씩 보인다).
    // 여러 오류가 한꺼번에 나도 사용자가 차례로 확인하게 한다.
    void popup(std::string title, std::string text, bool error = true);
    // refresh_battle_fields 는 받은 전투 입력 설정으로 입력칸을 다시 채웁니다(저장·다시 읽기 때마다).
    // 저장이 끝난 값이 화면에 그대로 보이게 하려는 것이다.
    void refresh_battle_fields();
    // battle_updated 는 받은 설정의 사본에서 pointer 자리를 steps 로 바꾼 전체 설정입니다.
    // 검사와 저장이 같은 결합 결과를 보게 하고 원본을 건드리지 않기 위해서다.
    nlohmann::json battle_updated(const nlohmann::json::json_pointer& pointer, const nlohmann::json& steps) const;
    // find_editor 는 번호로 살아 있는 편집기를 찾습니다(닫힌 창이면 nullptr).
    // 늦게 온 파일 결과가 닫힌 창이나 다른 창에 들어가지 않게 한다.
    SequenceEditorModel* find_editor(std::uint64_t id);
    // apply_buttons·apply_mobile_slots 는 ConfigLoaded 를 버튼 목록·휴대폰 배정에 반영합니다.
    // 한 apply 안에서 두 파일을 나눠, 파일마다 오류 표시가 따로 가게 한다.
    void apply_buttons(const msg::ConfigLoaded& loaded);
    void apply_mobile_slots(const msg::ConfigLoaded& loaded);
    // saved_mobile_slots 는 지금 휴대폰에 보이는 배정입니다(파일이 없으면 버튼 목록 앞 5개).
    // 고치는 중이 아닐 때 선택 칸을 이 값으로 맞춘다.
    common::MobileSlots saved_mobile_slots() const;
    // sync_mobile_slot_edits 는 고치는 중이 아니면 선택 칸을 저장된 배정으로 맞춥니다.
    // 휴대폰에서 바꾼 배정이 Pi 화면에도 바로 보이게 하되, Pi 에서 고치던 선택은 덮어쓰지 않는다.
    void sync_mobile_slot_edits();
    // buttons_json 은 버튼 목록을 sequence_buttons.json 형식([{"name", "steps"}])으로 바꿉니다.
    // 저장 형식이 Python 판과 같아야 기존 파일을 그대로 읽고 쓴다.
    nlohmann::json buttons_json(const std::vector<SequenceButton>& items) const;

    // (언어/문법 설명) 끝에 _ 가 붙은 이름은 private 멤버라는 이 코드베이스의 관습. std::map 은 키 순서로 정렬된 트리라 가장 오래된(가장 작은) id 를 begin() 으로 찾을 수 있다.
    bus::Bus& bus_;
    ClockText clock_;
    std::uint64_t next_request_ = 1;
    std::map<std::uint64_t, Pending> pending_;
    std::map<std::uint64_t, PendingFile> pending_files_;
    bool last_hunting_ = false;
    bool close_requested_ = false;
    bool shutdown_received_ = false;
};

}  // namespace pi::ui
