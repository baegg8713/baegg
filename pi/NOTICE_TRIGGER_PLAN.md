# 패킷 트리거 → 공지.txt → 상단 공지 자동 설정: 구현 방법 (C++ 판)

상단원이 상단창에서 특정 행동을 하면 오는 패킷을 받았을 때, 외부 앱이 저장한 `공지.txt` 를 읽어 게임의 상단 공지를 그 내용으로 바꾸는 기능의 구현 방법이다. 코드는 아직 없다. 계층·버스 규칙은 [ARCHITECTURE.md](ARCHITECTURE.md) §3~§5 를 따른다.

전제:
- 공지 내용은 영어(출력 가능한 ASCII)만 쓴다. 그래서 `keyboard_string` 의 `layout: "us"` 로 칠 수 있다(§5).
- `공지.txt` 는 Pi 의 로컬 경로에 있다. 노트북에 있다면 §10.
- 입력을 내는 곳은 지금처럼 판단 계층(`DecisionEngine`) 하나다.

## 1. 어느 계층에 무엇을 두는가

| 계층 | 할 일 | 바꿀 파일 |
|---|---|---|
| interpret | 바꾸지 않는다. 트리거 패킷도 다른 패킷처럼 `PacketEvent`(meta.opcode, meta.raw, meta.session, direction, server_port)로 나온다 | — |
| state | 바꾸지 않는다. 트리거는 캐릭터 상태가 아니다 | — |
| decide | 트리거 규칙 매칭, 중복·반복 방지, 실행 대기, 파일 내용 정규화, `${notice}` 치환, 제출 조건 판단, 결과 처리 | 새 `decide/notice_trigger.{hpp,cpp}`(버스 모름), `decide/decision_engine.{hpp,cpp}` |
| adapters/storage | `triggers.json` 읽기, 공지 텍스트 파일 읽기(내용·수정 시각), 시퀀스 JSON 읽기(기존 `ReadJsonFile`) | `adapters/storage/storage_adapter.*` |
| adapters/hid | 바꾸지 않는다. `InputOwner::Trigger` 가 이미 있다 | — |
| ui (선택) | 상태 표시, 켜기/끄기, 지금 실행 | `ui/model.*`, `ui/views.cpp`, `ui/inbox.*` |
| messages | 새 계약(§3) | `messages/storage.hpp`, `messages/ui.hpp` |

판단 계층이 `PacketEvent` 를 직접 구독하는 이유: 트리거 규칙은 opcode·본문 바이트로 정해지는데, 상태 계층은 이 규칙(판단 계층의 설정)을 모르고 몰라야 한다. 해석 계층에 트리거 전용 사건을 만들게 하면 규칙을 해석 계층까지 내려보내야 한다. 판단 계층은 `meta` 와 `raw` 만 읽고 `fields`(디코더 JSON)는 읽지 않는다.

## 2. 전체 흐름

```
[엔진] PacketEvent ─→ StateModel(상태 반영, StateChanged 는 큐 뒤)
                  └→ DecisionEngine::on_packet → NoticeTrigger::match(meta, raw, now_mono)
                        → 일치하면 pending(그 패킷의 session 기억)만 세운다. 여기서 제출하지 않는다.
[엔진] Tick → DecisionEngine::advance
   ├ manual 칸 결과 거두기 (기존)
   ├ 공지 입력 결과 거두기 → NoticeTrigger::finished
   ├ 공지 입력 실행 중이면 Hunter::tick 을 건너뛴다
   ├ pending 이고 제출 조건(§6)이 맞고 읽기 전이면 → ReadJsonFile(시퀀스) + ReadTextFile(공지.txt)
   └ Hunter::tick (기존)
[저장 작업 스레드] → JsonFileRead, TextFileRead
[엔진] 둘 다 오면 → 정규화·검사 → fill_variables → validate_sequence
   → 제출 조건을 다시 확인 → SubmitSequence{owner=Trigger, jitter=true}
[HID] → SequenceFinished{owner=Trigger} → 다음 Tick 에 거둔다
```

`PacketEvent` 를 받는 자리에서 바로 제출하지 않는 이유: 패킷은 사냥 클릭이나 전투 입력이 실행되는 도중에 온다. HID 실행기는 한 번에 시퀀스 하나만 받고 실행 중이면 `busy` 를 돌려준다. 또 같은 `PacketEvent` 의 `StateChanged` 는 아직 큐 뒤에 있어 이 순간의 스냅숏은 한 패킷 늦다. 그래서 표시만 하고, 세션 확인과 제출은 Tick 에서 지금 스냅숏으로 한다.

## 3. 새 메시지 계약

`messages/storage.hpp`:

| 메시지 | 보내는 곳 → 받는 곳 | 필드 |
|---|---|---|
| `ConfigName::Triggers` (enum 값 추가) | storage → decide (`ConfigLoaded`) | `~/.config/pi-packet/triggers.json` |
| `ReadTextFile` | decide → storage | `request_id`, `path`, `max_bytes` |
| `TextFileRead` | storage → decide | `request_id`, `path`, `ok`, `text`(UTF-8 원문), `mtime_ns`, `size`, `error` |
| `ReadJsonFile` / `JsonFileRead` (기존) | decide → storage → decide | 시퀀스 파일. UI 도 받지만 모르는 `request_id` 는 버린다 |

`messages/ui.hpp`(선택):

| 메시지 | 보내는 곳 → 받는 곳 | 필드 |
|---|---|---|
| `SetTriggerEnabled` | ui → decide | `request_id`, `enabled` |
| `RunTriggerNow` | ui → decide | `request_id`(패킷 없이 pending 을 세운다) |
| `UiView.trigger_status` (필드 추가) | decide → ui | `꺼짐 / 대기 / 실행 대기 / 입력 중 / 마지막 결과` |

규칙:
- 판단 계층의 `request_id` 는 UI(`0x5549…`)와 겹치지 않게 따로 시작값을 둔다(예: `0x4445…` 'DE').
- 상대 경로는 저장 adapter 가 pi 디렉터리(`PI_APP_ROOT`) 기준으로 푼다. 지금 저장 adapter 는 경로를 그대로 열므로 실행 디렉터리에 따라 달라진다. `StoragePaths` 에 root 를 더하고 `ReadTextFile`·`ReadJsonFile` 에서 상대 경로만 root 로 붙인다(UI 는 이미 절대 경로를 보낸다).
- `ReadTextFile` 은 `max_bytes` 를 넘으면 읽지 않고 오류로 답한다. 텍스트 해석(인코딩·정규화)은 하지 않는다(판단 계층의 순수 함수에서 테스트하려고).
- 새 메시지를 더하면 ARCHITECTURE.md §5 표를 고친다.

## 4. 설정 파일

`~/.config/pi-packet/triggers.json`(저장 adapter 가 `ReloadConfigs` 때 읽는다):

```json
{
  "triggers": [
    {
      "name": "guild_notice",
      "match": {
        "direction": "S2C",
        "server_port": 8000,
        "opcode": "0x0000",
        "body_length": null,
        "body_hex_at": null
      },
      "sequence": "공지설정.json",
      "variables": {
        "notice": {"file": "/home/pi/notice/공지.txt", "max_chars": 300}
      },
      "cooldown_s": 15,
      "skip_if_unchanged": true
    }
  ]
}
```

- `opcode` 는 `meta.opcode`(16비트, S2C 8000 에만 있다)와 비교한다. 파일에는 기존 기록과 같은 `"0x%04X"` 문자열로 적는다.
- `body_length` 는 `meta.raw->size() - 7` 과 비교한다. `body_hex_at` 은 `{"offset": n, "hex": "..."}` 로 본문 n 번째 바이트부터가 이 hex 와 같은지 본다. null 이면 검사하지 않는다.
- 세션: pending 에 기억한 `meta.session` 이 제출 때 `snapshot_->session` 과 같아야 한다. 거절 14 와 같은 규칙이다.
- `sequence` 는 상대 경로(pi 기준)나 절대 경로다. 실행할 때마다 새로 읽으므로 앱을 다시 띄우지 않고 시퀀스를 고칠 수 있다.
- 읽기 실패·형식 오류면 트리거를 끄고 로그를 남긴다. 앱은 그대로 뜬다.
- 실행 중 `triggers.json` 을 바꿔도 다시 읽지 않는다. 필요하면 포만감.json 처럼 저장 adapter 가 mtime 을 감시하게 한다.

## 5. 시퀀스 파일과 변수 치환

`pi/공지설정.json` 은 시퀀스 편집기(`sh start_pi.sh --sequence-builder`)로 만든다. 텍스트 자리에 `${notice}` 를 넣는다.

```json
[
  {"goto": {"x": 0, "y": 0}}, {"wait": 200}, {"click": 2},
  {"wait": 600},
  {"keyboard": "ctrl+a"}, {"wait": 100}, {"keyboard": "backspace"},
  {"wait": 200},
  {"keyboard_string": {"text": "${notice}", "interval_ms": 60, "layout": "us"}},
  {"wait": 300},
  {"goto": {"x": 0, "y": 0}}, {"wait": 200}, {"click": 2},
  {"wait": 500}
]
```

- 버튼 번호는 `1=오른쪽`, `2=왼쪽` 이다(`common/sequence.cpp`).
- 좌표는 1920×1080 노트북 픽셀이다. 순서대로 "공지설정하기" 버튼과 "공지로 저장하기" 버튼 좌표를 넣는다. 노트북 화면 탭이나 `선택 객체로 마우스 이동` 으로 확인한다.
- 동작 사이에는 `wait` 가 있어야 한다(`validate_sequence` 의 `require_wait`). 편집기는 `keyboard_string` 간격을 80ms 로 넣으니 다른 값은 JSON 을 고친다.
- 기존 공지 지우기(`ctrl+a` → `backspace`)는 게임 입력칸이 지원하는지 직접 확인한다.

치환은 순수 함수로 둔다(`decide/notice_trigger.cpp`):

```cpp
// fill_variables 는 steps 를 복사해 keyboard_string.text 안의 ${이름} 을 values 로 바꿉니다.
// 외부 파일 내용이 좌표·키 이름에 들어가 엉뚱한 입력이 나가지 않게 대상을 keyboard_string.text 로만 제한한다.
// values 에 없는 이름이 있으면 DecisionError(아무것도 보내기 전에 실패). 결과는 호출자가 validate_sequence 로 검사한다.
nlohmann::json fill_variables(const nlohmann::json& steps, const std::map<std::string, std::string>& values);
```

`${notice}` 하나에 텍스트 전체가 들어가므로 길이(1~2000자, 코드포인트 기준)와 문자 검사는 `common::validate_sequence` 가 한다.

### 5.1 `us` 배열로 칠 수 있는 문자

C++ 판에서 확인한 내용(`common/sequence.cpp` `encode_ascii_char`):
- 소문자·숫자·공백·`\n`·`-=[]\;'`,./` 는 그대로, 대문자와 Shift 기호(`!@#$%^&*()_+{}|:"~<>?`)는 Shift 와 함께 한 번에 보낸다. 그 밖(탭, `\r`, 한글, 이모지, 전각 문자, 스마트 따옴표)은 `Unsupported character` 로 거부된다. Python 판과 같다.
- 정규화는 판단 계층 순수 함수(`normalize_notice_text`)에서 한다: UTF-8 BOM 제거, `\r\n`·`\r` → `\n`, 앞뒤 공백 제거, `’‘` → `'`, `“”` → `"`, `…` → `...`, U+00A0 → 공백. 남은 비ASCII 는 거부한다(정책을 정해 로그에 남긴다). 깨진 UTF-8 도 거부한다.
- `\n` 은 `us` 에서 Enter(usage 40)로 나간다. 게임 공지 입력칸에서 Enter 가 줄바꿈이 아니라 "확인"이면 공지가 중간에 저장된다. 확인 전까지는 줄바꿈을 공백으로 바꾼다.
- 게임 입력기가 한글 모드면 `us` 로 친 글자가 한글 자모로 조합된다(`a` → ㅁ). HID 로는 입력기 모드를 알 수 없다. 둘 중 하나로 정한다.
  - 게임 채팅 입력이 항상 영문으로 시작하는지 확인하고 그대로 쓴다.
  - 텍스트를 치기 전에 화면 판독으로 모드를 확인하는 단계를 둔다(새 판독 모드가 필요해 크다).
  - 한/영 키를 한 번 누르는 방식은 현재 모드를 모르면 오히려 뒤집으므로 권하지 않는다.
- 입력 시간(`adapters/hid/hid_worker.cpp`): 글자마다 키 누름 100ms + 뗀 뒤 35ms, 글자 사이에 `interval_ms`(지터 +1~10%)다. `interval_ms=60` 이면 글자당 약 0.2초, 300자면 약 1분이다. 그동안 사냥이 멈추므로 `max_chars` 로 상한을 둔다.

## 6. 트리거 판단 (`decide/notice_trigger.{hpp,cpp}`)

```cpp
// NoticeTrigger 는 패킷 일치 판단, 중복·반복 방지, 실행 대기 상태를 가집니다(버스를 모른다).
// 엔진 스레드에서만 쓰므로 락이 없다. 시각은 Tick 의 steady 초다.
class NoticeTrigger {
public:
    void configure(const nlohmann::json& triggers_json);         // ConfigLoaded(Triggers). 실패하면 비활성 + DecisionError 문구
    bool match(const msg::RecordMeta& meta, double now_mono);    // 일치하면 pending(+session)
    std::optional<TriggerJob> take(std::int64_t session, double now_mono);  // 실행할 차례면 읽을 파일 목록
    void loaded(...);                                             // JsonFileRead·TextFileRead 를 짝지음
    void finished(const msg::SequenceResult& result, double now_mono);
    void stop();                                                  // pending·로딩 취소
};
```

반복과 중복을 막는 장치:
1. 쿨다운: 마지막 실행이 끝난 뒤 `cooldown_s` 동안 온 일치 패킷은 무시한다. 자기 공지 저장으로 생긴 패킷이 다시 트리거하는 것을 막는 1차 방어다.
2. 내용 동일 건너뛰기: 마지막으로 성공한 공지 텍스트(정규화 결과)를 기억하고 새 내용이 같으면 실행하지 않는다(`skip_if_unchanged`). 2차 방어다. 해시가 필요하면 `adapters/storage/file_util` 의 `sha256_hex` 를 `common/` 으로 옮겨 쓴다(판단 계층은 adapter 헤더를 include 할 수 없다).
3. 합치기: 실행을 기다리는 동안 패킷이 여러 번 와도 pending 은 하나다. 실행할 때 그 시점의 파일을 읽는다.
4. 결과가 `Completed` 일 때만 기억한 텍스트를 갱신한다. `Cancelled`·`Failed`·`CursorUnconfirmed`·`Busy` 면 갱신하지 않고 다음 트리거 때 다시 시도한다.

파일 읽기 정책:
- 빈 파일, `max_chars` 초과, 허용하지 않는 문자면 실행하지 않는다. 사유를 로그에 남기고 pending 을 내린다.
- 외부 앱이 쓰는 도중에 읽으면 반쪽 내용이 들어간다. 외부 앱이 임시 파일에 쓴 뒤 rename 으로 바꾸게 하는 것이 가장 확실하다. 그럴 수 없으면 `TextFileRead.mtime_ns` 가 Tick 의 `now_wall` 보다 1초 이상 이전일 때만 쓰고, 아니면 1초 뒤 다시 읽는다.

## 7. `DecisionEngine` 연결

1. 멤버: `NoticeTrigger notice_`, 공지 제출 id `std::optional<std::int64_t> notice_id_` 와 결과, 읽기 요청 id 둘.
2. 생성자: `subscribe<msg::PacketEvent>`(→ `notice_.match`), `subscribe<msg::TextFileRead>`, `subscribe<msg::JsonFileRead>`(내 request_id 만), UI 명령 둘(선택). `on_config_loaded` 에 `ConfigName::Triggers` 분기.
3. `on_sequence_finished`: `owner == InputOwner::Trigger` 이고 id 가 같으면 결과를 넣는다.
4. `advance`: manual 칸 결과를 거둔 다음, `Hunter::tick` 앞에서
   - 공지 결과가 있으면 로그를 남기고 `notice_.finished` 후 비운다.
   - 공지 입력이 실행 중이면 `Hunter::tick` 을 부르지 않는다(동시 실행 금지).
   - pending 이고 아래 조건이 모두 맞으면 파일 두 개를 읽게 요청한다. 두 답이 오면 정규화 → `fill_variables` → `validate_sequence` → 조건을 다시 확인하고 `SubmitSequence{id=arbiter_.next_id(), owner=Trigger, steps, jitter=true}` 를 보낸다. 조건이 안 맞으면 읽은 내용을 들고 다음 Tick 에 다시 본다(오래되면 버리고 다시 읽는다).
     - `snapshot_->capturing && !snapshot_->connection_closed`
     - `snapshot_->phase` 가 `FieldReady`·`FieldBlocked`·`FieldUnconfirmed` 중 하나, `!snapshot_->battle`
     - pending 의 session == `snapshot_->session`
     - `!battle_camera_`, `!arbiter_.manual`, `!hunter_.running()`
     - `!rejection_paused_`, `!corner_.active()`, `!closing_`
     - `ble_.running && ble_.keyboard && ble_.absolute_mouse`(또는 `common::needs_mouse/needs_keyboard` 로 쓰는 장치만)
5. 다른 입력이 공지 입력과 겹치지 않게:
   - `RunConditions` 에 공지 실행 중 여부를 더해 `InputArbiter::check_run` 이 거부하게 한다(수동 시퀀스·미리보기·마우스 테스트).
   - `start_hunting` 의 실행 중 검사, `update_battle_camera` 의 busy 판단과 감시 퇴각 때의 `CancelSequence` 조건에 넣는다.
   - `UiView.input_running` 에 넣는다.
6. `stop_inputs`: 실행 중 시퀀스는 `Hunter::stop` 이 보내는 `CancelSequence` 가 주인과 상관없이 취소한다. 여기에 `notice_.stop()` 을 더해 pending·로딩도 내린다(사용자의 "전체 입력 중단"은 트리거도 멈춘다).
7. 전투가 시작되면(`snapshot_->battle`) 실행 중인 공지 입력을 `CancelSequence` 로 취소한다. pending 은 남겨 필드로 돌아오면 다시 시도한다.

`Hunter` 는 고치지 않는다. `advance` 가 `Hunter::tick` 을 건너뛰는 동안 `next_click` 은 그대로라 공지 입력이 끝나면 다음 Tick 에 사냥이 이어진다. 다만 5분 무전투 복구 타이머(`field_idle_since`)는 공지 입력 시간도 정체로 센다. 빼야 하면 Hunter 에 일시정지 시각을 넘기는 방법을 따로 정한다.

## 8. 함정 (C++ 코드에서 확인)

- 무시 opcode: `interpret/packet/decode.cpp` 의 `is_ignored_opcode`(`0x2713`, `0x1F82`)는 레코드를 만들지 않아 `PacketEvent` 가 오지 않는다. `현재 패킷저장` 파일은 캡처 adapter 가 해석 전 원본을 보관한 것이라 거기에는 보이므로 헷갈리기 쉽다. 트리거 opcode 가 여기 들어 있으면 이 목록에서 빼야 한다. `0x1F82` 는 채팅 후보라 상단 알림일 수도 있다.
- C2S 8000 은 `SHORT_CLIENT_MASK` 로 가려져 있고 `meta.opcode` 가 없다. 상단원의 행동은 서버가 보내는 S2C 로 받으므로 보통 상관없다.
- 모르는 S2C opcode 도 `kind="unknown"`(구조가 안 맞으면 `decode_error`) 레코드로 나오고 `meta.opcode`·`meta.raw` 가 있다. 트리거는 kind 가 아니라 opcode·본문으로 맞춘다.
- 자기 공지 저장이 같은 패킷을 일으키면 무한 반복이 된다(§6 의 쿨다운·내용 동일).
- SYN 을 못 본 연결(앱 시작 전부터 접속 중)은 해석하지 않으므로 트리거도 오지 않는다. 캡처를 켠 뒤 접속한다.
- 패킷 시각은 `meta.unix_s`(epoch), 쿨다운은 Tick 의 `now_mono` 로 잰다. 판단 계층은 시계를 읽지 않는다.

## 9. 로그

`LogLine{source="decide"}` 로 남긴다(`logs/application.log`).
- 트리거 일치: 이름, opcode, 본문 길이, 세션
- 건너뜀: 쿨다운, 내용 동일, 세션 다름, 파일 오류(사유)
- 실행 시작: 텍스트 길이(와 해시 앞 8자). 공지 전문은 남기지 않는다.
- 실행 결과: `status`, `steps_completed`, `elapsed_ms`

## 10. `공지.txt` 가 노트북에 있는 경우

- 외부 앱이 Pi 로 복사: `scp` 나 공유 폴더로 Pi 경로에 쓴다. 이 문서 나머지가 그대로다. 가장 단순하다.
- 노트북 송신기에 요청 추가: 화면 adapter 의 TCP 연결에 새 요청 바이트(예: `T`)와 응답 형식을 더한다. `X`(커서 확인)처럼 `kDesktopControlFlag` 류의 지원 비트로 구버전 송신기를 보호한다. 결과는 새 메시지(예: `RemoteTextRead`)로 판단 계층에 보낸다. 노트북 `send_gersang.py` 도 고친다.
- 클립보드: 노트북에서 공지를 클립보드에 넣고 시퀀스는 `{"keyboard": "ctrl+v"}` 를 보낸다. 입력 시간과 문자 제한(§5.1)이 없어지지만 게임 입력칸이 붙여넣기를 받는지 먼저 확인한다.

## 11. 테스트 계획 (버스 단위 테스트)

`tests/decide/` 에 둔다. 순수 부품은 직접, 엔진 연결은 `EngineFixture`(`tests/decide/engine_fixture.hpp`)처럼 `Bus` 에 `DecisionEngine` 만 붙이고 메시지를 넣어 `bus::Recorder` 로 확인한다. 시간은 `Tick`, 파일은 `JsonFileRead`·`TextFileRead` 메시지로 넣는다. 저장 adapter 쪽은 `tests/adapters/storage/` 에서 임시 디렉터리로 확인한다.

순수 함수:
- `fill_variables`: `${notice}` 치환, 없는 변수 → DecisionError, `keyboard_string` 밖의 `${...}` 는 그대로, 원본 steps 는 바뀌지 않음.
- `normalize_notice_text`: BOM 제거, CRLF·CR 정규화, 빈 파일·길이 초과(코드포인트)·비ASCII·깨진 UTF-8 거부, 스마트 따옴표·`…`·U+00A0 정규화, 줄바꿈 정책.
- `NoticeTrigger::match`: opcode·방향·포트가 맞아야 pending, `body_length`·`body_hex_at`, 쿨다운 안의 패킷 무시, 여러 번 와도 pending 하나.

버스(엔진):
- `PacketEvent` 한 번 → 다음 Tick 에 `ReadJsonFile`·`ReadTextFile` → 두 답을 넣으면 `SubmitSequence{owner=Trigger, jitter=true}`, 치환된 텍스트 확인.
- 패킷의 session 이 지금 스냅숏 session 과 다르면 제출하지 않음.
- 전투 중(`state.battle`)·`Phase::Battle`·`Waiting`, 수동 시퀀스 실행 중, 사냥 입력 실행 중, 거절 14, 보정 중, BLE 미연결이면 제출하지 않고, 조건이 풀리면 제출.
- 공지 입력 실행 중에는 사냥이 `SubmitSequence` 를 내지 않음, 끝나면(`SequenceFinished`) 다음 Tick 에 사냥이 이어짐.
- `RunSequence` 명령이 공지 입력 중에 거부됨(`CommandReply.ok=false`).
- `StopInputs` → `CancelSequence` 와 pending 해제. 전투 진입 스냅숏 → `CancelSequence`, pending 유지.
- `Completed` 뒤 같은 내용이면 제출하지 않음, `Failed` 뒤에는 다시 제출.
- `TextFileRead.mtime_ns` 가 1초 안이면 기다렸다 다시 읽음.
- `ConfigLoaded(Triggers)` 형식 오류 → 비활성 + 로그.

## 12. 현장 확인 순서

1. 트리거 패킷 찾기: 캡처를 켠 상태에서 상단원에게 그 행동을 하게 하고 바로 `현재 패킷저장` 을 누른다(`logs/packet_snapshots/*.jsonl`, 해석 전 원본 50개). 2~3번 반복하고, 비교용으로 아무 일도 없을 때 한 번 더 저장한다. 매번 나타나는 S2C 8000 메시지를 찾는다. 원본은 `raw[0:2]` 길이(LE), `raw[2]==0`, `raw[3:7]` opcode(LE), 그 뒤가 본문이다. 같은 opcode 가 다른 상황에도 오면 본문 길이나 고정 바이트를 조건에 넣는다. §8 의 무시 opcode 를 확인한다.
2. `triggers.json` 에 넣고, "지금 실행"(또는 시퀀스 탭)으로 `공지설정.json` 을 짧은 영어 문장으로 돌려 좌표, 지우기, 입력기 모드, 저장 버튼을 확인한다.
3. 긴 공지와 줄바꿈을 넣은 공지로 다시 확인한다.
4. 사냥을 켠 상태에서 상단원에게 행동을 하게 해, 끼어드는 시점과 사냥이 다시 이어지는지 확인한다.
5. 공지 저장 직후 같은 트리거 패킷이 다시 오는지 로그로 확인하고, 쿨다운과 내용 동일 건너뛰기가 반복을 막는지 본다.
