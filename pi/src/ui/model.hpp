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
#include "ui/inbox.hpp"
#include "ui/sequence_editor_model.hpp"

namespace pi::ui {

// kVideoModes 는 영상 요청 모드 선택 목록입니다(Python Combobox values 와 같은 순서·문구).
// 판단 계층이 이 문구 그대로 FPS 정책을 정하므로 문구를 바꾸면 안 된다.
inline const std::vector<std::string> kVideoModes = {"자동", "20 FPS", "사진 한 장", "무시"};

// kLogLimit·kLogTrim 은 로그 창 줄 수 한계와 넘었을 때 앞에서 지우는 줄 수입니다.
// Python 이 Text 위젯이 끝없이 커져 느려지지 않게 600줄을 넘으면 앞 99줄을 지우던 것과 같다.
inline constexpr std::size_t kLogLimit = 600;
inline constexpr std::size_t kLogTrim = 99;

// kPendingLimit 은 답을 기다리는 명령을 기억할 최대 개수입니다.
// 처리할 계층이 붙지 않은 조립(예: 시퀀스 만들기 단독 실행)에서는 답이 오지 않으므로, 오래된 것부터 잊어 메모리가 늘지 않게 한다.
inline constexpr std::size_t kPendingLimit = 1000;

// Popup 은 사용자에게 띄울 알림 창 하나입니다(Python messagebox.showerror/showinfo 대신).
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
struct SequenceButton {
    std::string name;
    nlohmann::json steps;
};

// ButtonEditSession 은 시퀀스 버튼 편집 창 하나의 상태입니다(Python SequenceButtons.edit 의 Toplevel).
// index 가 목록 길이와 같으면 새 버튼이다. 저장 요청을 보낸 뒤 ConfigSaved 가 올 때까지 save_request 를 기억한다.
struct ButtonEditSession {
    int index = 0;
    std::string name;
    SequenceEditorModel editor;
    std::uint64_t save_request = 0;
    std::vector<SequenceButton> pending_items;
};

// BattleEditSession 은 전투 시퀀스 편집 창 하나의 상태입니다(Python BattleInputEditor.edit 의 Toplevel).
// pointer 는 설정 안의 시퀀스 위치(예: /targets/0/attack)다.
struct BattleEditSession {
    std::string title;
    nlohmann::json::json_pointer pointer;
    bool attack_note = false;
    SequenceEditorModel editor;
    std::uint64_t save_request = 0;
};

// BattleTargetFields 는 전투 대상 한 줄의 입력칸(앞쪽 거리·화살표 1회)입니다.
struct BattleTargetFields {
    std::string lead_px;
    std::string pan_ms;
};

// UiModel 은 메인 창 전체의 화면 모델입니다.
// 표시 값은 public 필드와 *_text() 함수로 보이고, 버튼은 같은 이름의 메서드를 부른다. 명령은 모두 버스로 보낸다.
class UiModel {
public:
    // ClockText 는 로그 줄 앞에 붙일 시각 문자열을 만드는 함수입니다(테스트가 고정값을 넣는다).
    using ClockText = std::function<std::string()>;

    // 생성자는 명령을 보낼 버스와 시퀀스 파일 기본 폴더(pi/)를 받습니다.
    // sequence_dir 은 편집기 경로 입력칸의 기본값이자 상대 경로의 기준이다.
    UiModel(bus::Bus& bus, std::string sequence_dir, ClockText clock = {});
    UiModel(const UiModel&) = delete;
    UiModel& operator=(const UiModel&) = delete;

    // ---------------------------------------------------------------- 받은 메시지 반영

    // apply 는 받은 메시지 하나를 화면 모델에 반영합니다(우편함에서 꺼낸 순서대로 렌더 스레드가 부른다).
    // 메시지 종류마다 오버로드를 두어, 테스트가 Inbox 없이 메시지를 바로 넣어 볼 수 있게 한다.
    // UiView 는 안내 문구·선택 상태를 맞춘다('캐릭터 상태 →' 로그는 판단 계층이 남긴다).
    void apply(const InboxItem& item);
    void apply(const msg::UiView& view);
    void apply(const msg::LogLine& line);
    void apply(const msg::InterfacesListed& listed);
    void apply(const msg::CommandReply& reply);
    void apply(const msg::LatestPreview& preview);
    void apply(const msg::FeedStatus& feed);
    void apply(const msg::HidStatus& status);
    void apply(const msg::BattleInputsView& view);
    void apply(const msg::ConfigLoaded& loaded);
    void apply(const msg::JsonFileRead& read);
    void apply(const msg::JsonFileWritten& written);
    void apply(const msg::ConfigSaved& saved);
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
    void toggle_hunt();
    // stop_inputs 는 '전체 입력 중단' 입니다(StopInputs, 안내 문구 '입력 중단').
    // 캡처 중지·블루투스 해제·실행 중단 버튼이 모두 이 한 경로로 입력을 멈춘다(Python 과 같다).
    void stop_inputs();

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
    // set_video_mode·request_shot 은 영상 요청 모드 선택과 '한 장 요청' 입니다(SetVideoMode).
    // 한 장 요청은 shot 을 올려 같은 '사진 한 장' 모드에서도 새 요청으로 구분되게 한다. 모드가 같으면 보내지 않는다.
    void set_video_mode(const std::string& mode);
    void request_shot();
    // show_frame 은 '수신 화면 보기' 입니다. 받은 화면이 없으면 오류 창을 띄우고, 있으면 미리보기 창을 연다.
    // 미리보기는 LatestPreview 로 이미 받고 있으므로 새 요청을 보내지 않는다.
    void show_frame();

    // ---------------------------------------------------------------- 보정 탭

    // corner_* 는 보정 탭 좌상단 기록 버튼입니다(Corner* 명령). 성공하면 Python 과 같은 안내 로그를 남긴다.
    // 보정 상태의 주인은 판단 계층이라 UI 는 명령만 보내고, 결과는 UiView 의 corner_* 로 다시 받는다.
    // corner_delete_selected 는 표에서 고른 기록 번호를, corner_clear 는 진행 중 기록 취소 뒤 전체 삭제를 보낸다.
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

    // save_battle_numbers 는 '거리·시간 저장' 입니다: 앞 두 대상의 거리·시간과 퇴각 간격을 정수로 읽어 SaveBattleInputs.
    // 사본을 고쳐 화면 쪽 검사를 먼저 하고 보내므로, 실패해도 받은 설정(battle_data)은 그대로다. 세 번째 대상은 기존 값을 둔다.
    void save_battle_numbers();
    // open_battle_edit 는 전투 시퀀스 편집 창을 엽니다. pointer 예: "/start", "/targets/0/attack", "/retreat/open".
    // 편집기 검사는 그 자리에 끼운 전체 설정을 검사해, 시퀀스만 보면 맞아도 결합 후 틀리는 경우(공격+복귀)를 잡는다.
    void open_battle_edit(const std::string& title, const std::string& pointer);
    // save_battle_edit 는 '시퀀스 적용 및 저장' 입니다. 성공 답이 오면 창을 닫고, 실패하면 창을 열어 둔 채 오류를 보인다.
    // 사용자가 편집 내용을 잃지 않고 고칠 수 있게 하려는 것이다(Python 과 같다).
    void save_battle_edit();
    // close_battle_edit 는 저장하지 않고 편집 창을 닫습니다(창의 X).
    // 편집기는 사본을 고치므로 닫아도 설정이 바뀌지 않는다.
    void close_battle_edit();
    // toggle_flag 는 '귓속말 확인 시작/완료'·'본캐 사망/부활' 입니다(SetManualFlag, 값 없이 뒤집기).
    // 패킷으로 확정할 수 없는 상태라 사람이 바꾸지만, 상태의 주인은 상태 계층이므로 명령으로 보낸다.
    void toggle_flag(msg::SetManualFlag::Flag flag);

    // ---------------------------------------------------------------- 시퀀스 탭

    // run_button 은 시퀀스 버튼을 눌렀을 때 그 단계를 실행합니다(RunSequence). 누르는 시점의 목록을 읽는다.
    // 자동 입력·보정과 동시에 실행되지 않게 하는 검사는 판단 계층 한 곳에 있다.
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
    bool session_open() const { return button_session.has_value() || battle_session.has_value(); }

    // resolve_path 는 편집기 경로 입력을 실제 경로로 바꿉니다(상대 경로는 sequence_dir 기준, 확장자가 없으면 .json).
    // Python 저장 대화상자의 defaultextension='.json' 과 같은 효과를 낸다. 빈 입력이면 빈 문자열.
    std::string resolve_path(const std::string& input) const;

    // ---------------------------------------------------------------- 그리기 코드가 읽고 쓰는 상태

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
    std::string server_text;
    std::string video_mode = "자동";
    int shot = 0;
    bool show_frame_window = false;
    msg::Bytes preview_jpeg;
    std::int64_t preview_frame_id = 0;
    std::uint64_t preview_serial = 0;   // 새 미리보기마다 오른다(텍스처 다시 올리기 판단용)

    std::string satiety_text = "0";
    std::string offset_text;
    bool offset_initialized = false;
    std::optional<std::uint16_t> selected_entity;
    int selected_corner_record = -1;

    bool buttons_loaded = false;
    bool buttons_load_error = false;
    std::string buttons_error;
    std::vector<SequenceButton> buttons;
    std::optional<ButtonEditSession> button_session;

    std::optional<nlohmann::json> battle_data;
    std::vector<BattleTargetFields> battle_targets;
    std::string retreat_gap_text;
    std::optional<BattleEditSession> battle_session;

    SequenceEditorModel free_editor;   // 시퀀스 탭의 자유 편집기(실행 가능), 시퀀스 만들기 창
    std::string sequence_dir;

private:
    // Pending 은 답(CommandReply)을 기다리는 명령입니다: 실패 때 오류 창 제목과 성공 때 할 일.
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
    template <class M>
    std::uint64_t send(M message, std::string error_title = "오류",
                       std::function<void(const msg::CommandReply&)> on_ok = {});
    // next_request_id·remember 는 요청 번호를 만들고 답 기다리는 목록에 넣습니다(목록은 kPendingLimit 개까지).
    // 답이 오지 않는 조립에서도 목록이 끝없이 늘지 않게 오래된 것부터 잊는다.
    std::uint64_t next_request_id();
    void remember(std::map<std::uint64_t, Pending>::value_type entry);

    // log 는 UI 가 남기는 로그 한 줄을 LogLine 으로 보냅니다(저장 adapter 가 application.log 에, 이 모델이 로그 창에 쓴다).
    void log(const std::string& text);
    // guarded 는 action 의 예외를 로그와 '오류' 창으로 보여 줍니다(Python Application.guarded).
    void guarded(const std::function<void()>& action);
    // popup 은 알림 창 하나를 줄 세웁니다(한 번에 하나씩 보인다).
    // 여러 오류가 한꺼번에 나도 사용자가 차례로 확인하게 한다.
    void popup(std::string title, std::string text, bool error = true);
    // publish_video_mode 는 지금 영상 모드·shot 을 SetVideoMode 로 보냅니다.
    // 판단 계층이 영상 요청 정책을 UI 의 선택으로 정하기 때문이다.
    void publish_video_mode();
    // refresh_battle_fields 는 받은 전투 입력 설정으로 입력칸을 다시 채웁니다(저장·다시 읽기 때마다).
    // 저장이 끝난 값이 화면에 그대로 보이게 하려는 것이다.
    void refresh_battle_fields();
    // battle_updated 는 받은 설정의 사본에서 pointer 자리를 steps 로 바꾼 전체 설정입니다.
    // 검사와 저장이 같은 결합 결과를 보게 하고 원본을 건드리지 않기 위해서다.
    nlohmann::json battle_updated(const nlohmann::json::json_pointer& pointer, const nlohmann::json& steps) const;
    // find_editor 는 번호로 살아 있는 편집기를 찾습니다(닫힌 창이면 nullptr).
    // 늦게 온 파일 결과가 닫힌 창이나 다른 창에 들어가지 않게 한다.
    SequenceEditorModel* find_editor(std::uint64_t id);
    // buttons_json 은 버튼 목록을 sequence_buttons.json 형식([{"name", "steps"}])으로 바꿉니다.
    // 저장 형식이 Python 판과 같아야 기존 파일을 그대로 읽고 쓴다.
    nlohmann::json buttons_json(const std::vector<SequenceButton>& items) const;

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
