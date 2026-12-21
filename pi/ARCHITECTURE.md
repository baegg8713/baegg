# Pi 앱 구조와 설계 (개발자용)

`pi/` 의 C++ 코드를 처음 고치는 개발자를 위한 지도다. 설치·실행·사용법은 [PI_APP_README.md](PI_APP_README.md), 전투 화면 판독은 [BATTLE_VISION.md](BATTLE_VISION.md) 에 있다. 함수마다의 수치와 이유는 코드 주석이 원본이고, 여기서는 그 주석들을 잇는 구조와 규칙만 적는다.

목차
1. 시스템 개요
2. 디렉터리와 빌드 대상
3. 계층과 의존 규칙
4. 메시지 버스 규칙
5. 메시지 계약
6. 스레드와 동시성
7. 데이터 흐름 (패킷 / 영상 / 입력 / 기동·종료)
8. 상태 모델
9. 기능별 설계 (필드 사냥, 좌표 보정, 전투, 전투 거절 14, 영상 요청 정책, 시퀀스, 주기적 재접속)
10. HID
11. 외부 프로토콜과 파일 형식
12. 환경 변수
13. 빌드·테스트·골든 데이터
14. 확장 가이드
15. Python 판과 알려진 차이
16. 남은 결정과 위험
17. 용어

---

## 1. 시스템 개요

Raspberry Pi 5 가 노트북(Windows, 1920×1080, 배율 100%)에서 돌아가는 게임 거상을 관찰하고 입력한다.

```
            ┌──────────────── 노트북 ─────────────────┐
            │  거상 클라이언트      send_gersang.py    │
            │   │  ▲ (TCP 8000/4011)  │ JPEG ▲ 커서    │
            └───┼──┼──────────────────┼──────┼────────┘
     Ethernet   │  │                  │      │         Bluetooth LE (HOGP)
 (Pi 가 라우팅)  ▼  │                  ▼      │               ▲
            ┌────────────────────── Pi: pi_app ─────────────┼──┐
            │ libpcap ─→ 패킷 해석 ─→ 상태 ─┐                │  │
            │                              ├─→ 판단 ─→ HID ─┘  │
            │ :9001  ─→ 영상 판독 ─────────┘     ▲             │
            │                          ImGui UI ─┘             │
            └──────────────────────────────────────────────────┘
```

- 입력 1 — 게임 패킷: 노트북 트래픽이 Pi 를 지나가므로 libpcap 으로 TCP 8000(게임 본 연결)과 4011(말하기·보조 연결)을 캡처해 해석한다. 캐릭터·몬스터 좌표, 전투 시작·종료, 포만감 같은 정확한 상태는 여기서 얻는다.
- 입력 2 — 노트북 화면: 노트북 송신기가 Pi(10.42.1.1:9001)에 접속하고, Pi 가 요청할 때만 JPEG 를 보낸다. 패킷으로 알 수 없는 전투 중 미니맵, 체력바, 퇴각 창과 일반 필드의 초상화 밝기는 화면에서 읽는다.
- 출력 — HID 입력: Pi 가 BLE HID 장치 `Pi5-ABS-HID`(키보드 + 절대좌표 마우스)로 노트북에 키와 클릭을 보낸다.

설계 원칙:
- 판단은 한 곳에서 한다. 입력을 제출하는 곳은 판단 계층(`DecisionEngine` 과 그 부품 `Hunter`·`BattleCamera`)뿐이다.
- 입력은 한 번에 하나만 실행한다. HID 실행기는 시퀀스 하나를 실행하는 동안 다른 제출에 `busy` 를 돌려준다. 줄을 세우지 않는다. 겹침은 판단 계층이 미리 푼다: 입력 종류(`common::InputKind`)마다 우선순위(1~8, 퇴각 9 고정, UI 입력 설정 탭·`input_settings.json` 에서 바꾼다)가 있고, 높은 입력은 실행 중인 낮은 입력을 id 로 지정해 취소한 뒤 그 결과가 오자마자 실행된다(대기 칸 하나, 1초 넘게 기다리면 버린다). 같거나 낮은 입력은 거절된다(`InputArbiter::admit`, `DecisionEngine::request_input`).
- 실행 전에 전부 검증한다. 시퀀스는 첫 입력을 보내기 전에 끝까지 검사한다(`common::validate_sequence`).
- 어떻게 끝나든 키를 뗀다. 완료·취소·실패 어느 경로로 끝나도 눌린 키와 버튼을 해제한다.
- 패킷은 해석 후보로 다룬다. 디코더가 붙이는 `*_candidate` 는 관찰로 추정한 해석이라는 뜻이다.
- 계층은 버스로만 연결한다. 계층끼리 서로의 객체·헤더를 모른다(§3·§4).

## 2. 디렉터리와 빌드 대상

```
pi/
  CMakeLists.txt         계층마다 정적 라이브러리 하나(pi_layer). 디렉터리의 .cpp 를 모두 넣는다.
  start_pi.sh            빌드(build/) → setcap → pi_app 실행
  src/
    bus/                 Bus(타입별 메시지 큐), Recorder(테스트용)
    messages/            계층 사이 계약(값 struct). clock, common, packet, state, frame, hid, storage, ui
    common/              여러 계층이 쓰는 순수 함수·상수: sequence(시퀀스 검증·인코딩), input_settings(입력 우선순위·편집 시퀀스), reconnect_settings(재접속 설정), battle_color(전투 모드·색상 식별 설정 표), screen_geometry, game_types, py_json
    interpret/packet/    TCP 재조립·메시지 해석(MonitorDecoder, decode, PacketEvidence), PacketInterpreter, pcapng 읽기
    interpret/vision/    미니맵·체력바·퇴각 창·초상화 판독, 색상 식별(색 묶음·테두리 매칭·배경 이동량)(OpenCV), FrameInterpreter(판독 스레드)
    state/               GameState(월드), CharacterState(내 캐릭터), StateModel(버스 연결)
    decide/              DecisionEngine(버스 연결), Hunter, BattleCamera, CornerCalibration, ScreenMapping,
                         BattleInputs, InputArbiter, VideoPolicy, BattleTraceRecorder, targeting, geometry, status_view,
                         CameraTracker·color_aim·CameraProfiles(색상 식별 모드)
    adapters/capture/    libpcap 캡처, 최근 패킷 저장
    adapters/screen/     노트북 화면 TCP 수신, 커서 확인
    adapters/hid/        HidAdapter, HidWorker(고정 CPU 실행), BlueZ GATT 전송, 모의 전송
    adapters/storage/    설정·로그·진단 기록·거절 14 후처리
    ui/                  Dear ImGui + SDL2 화면(Application, UiModel, Inbox, 시퀀스 편집기)
    app/                 조립 지점(App), 설정(AppOptions), 휴대폰 원격 패널(mobile_panel: HTTP, mobile_notifier: 알림, mobile_config: mobile.json.
                         HTTP·알림은 cpp-httplib·libcurl 이 있을 때만), main
  tools/                 check_layers.cmake(계층 규칙 테스트), decode_pcap.cpp(오프라인 pcapng 해석)
  tests/<계층>/          Catch2 테스트. tests/app 은 운영과 같은 조립의 통합 테스트
  tests/golden/          Python 원본으로 골든 데이터를 만드는 스크립트, tests/data/ 는 그 결과
  legacy/                옛 Python 판(실행 경로 밖, 골든 기준용)
  *.json                 사용자가 만든 시퀀스(포만감, 거상실행, 캐릭터선택, 파워쉘오픈)
  gersang_lookup.json    맵·아이템·포털 이름표
```

| 타깃 | 내용 |
|---|---|
| `pi_bus`, `pi_messages`, `pi_common` | 기반 |
| `pi_interpret`, `pi_state`, `pi_decide` | 내부 3계층. 서로 링크하지 않는다 |
| `pi_adapter_capture`·`_screen`·`_hid`·`_storage` | 외부 경계. 서로 링크하지 않는다 |
| `pi_ui` | `PI_BUILD_UI=ON`(기본)일 때만 |
| `pi_app_core` | `src/app/*.cpp`(main 제외). 통합 테스트도 이것을 링크한다 |
| `pi_app` | 실행 파일. UI 빌드면 `PI_WITH_UI=1` 로 UI 를 붙인다 |
| `decode_pcap` | 도구 |
| `test_<계층>`, `test_app`, `architecture_layers` | `PI_BUILD_TESTS=ON`(기본)일 때만 |

빌드 디렉터리는 `build/` 하나를 쓴다(`start_pi.sh` 와 같다). `pi_app_core` 는 `PI_APP_ROOT_DEFAULT` 로 소스 디렉터리 경로를 컴파일해 넣는다(§12).

## 3. 계층과 의존 규칙

```
   adapters/capture ─CapturedPacket─→ interpret/packet ─PacketEvent─→ state ─StateChanged─→ decide
   adapters/screen  ─FrameReceived──→ interpret/vision ─FrameReading─────────────────────→ decide
   decide ─SubmitSequence─→ adapters/hid ─SequenceFinished─→ decide
   decide ─FramePolicy───→ adapters/screen, interpret/vision
   decide·ui ─SaveConfig/Trace*/LogLine─→ adapters/storage ─ConfigLoaded─→ decide·ui
   ui ─명령─→ capture·decide·state·hid      decide ─UiView─→ ui
```

| 계층 | 책임 | 시계 |
|---|---|---|
| interpret | 바이트를 의미 있는 사건과 판독 결과로 바꾼다. 상태를 갖지 않는다(재조립·두 프레임 확인 같은 해석 상태만). | Tick 만 |
| state | 사건으로 월드와 내 캐릭터 상태를 갱신하고 불변 스냅숏을 낸다. 입력을 내지 않는다. | Tick 만 |
| decide | 스냅숏·판독·HID 결과·UI 명령으로 다음 입력과 영상 요청 조건을 정한다. 파일을 읽고 쓰지 않는다. | Tick 만 |
| adapters | 외부 경계(pcap, TCP, BlueZ, 파일, 외부 프로세스). 계층 판단을 하지 않는다. | 외부 시각 기록용으로 읽어도 된다 |
| ui | 버스 메시지로 그리고, 버튼을 명령 메시지로 바꾼다. 다른 계층 객체를 모른다. | — |
| app | 조립 지점. 모든 부품을 만들고 Tick 을 만든다. | 여기서만 읽는다(`App::make_tick`) |

include 규칙(`tools/check_layers.cmake`, ctest `architecture_layers`): 각 디렉터리는 자기 자신과 `messages/`·`bus/`·`common/` 만 include 한다. `adapters/X` 는 다른 adapter 도 include 하지 않는다. `bus` 는 아무것도, `messages`·`common` 은 자기 자신만 include 한다. `app` 은 제한이 없다. 목록에 없는 새 디렉터리는 계층으로 본다(닫힌 쪽 기본값). `tests/X` 는 X 의 규칙 + messages·bus·common 이다.

계층 안의 규칙:
- 버스에 붙는 클래스는 계층마다 하나다(`PacketInterpreter`, `FrameInterpreter`, `StateModel`, `DecisionEngine`, adapter 들). 그 아래 부품(`Hunter`, `BattleCamera`, `MonitorDecoder` 등)은 버스를 모르는 순수 클래스라 버스 없이 테스트한다.
- 예외는 계층 경계를 넘기지 않는다. handler 안에서 잡아 `LogLine` 이나 `CommandReply(ok=false)` 로 바꾼다. 판단 계층의 사용자 오류는 `DecisionError`(문구가 그대로 사용자에게 보인다). 놓친 예외는 `App::dispatch_safely` 가 마지막으로 잡아 로그로 남긴다.
- 무거운 일(OpenCV, 소켓, 파일, BLE, 외부 프로세스)은 엔진 스레드에서 하지 않는다. 그 부품의 작업 스레드에 넘기고 결과를 `publish` 한다.
- 계층이 쓰는 상수가 두 계층에 필요하면 `common/` 에 한 벌만 둔다(예: 화면 좌표계 `screen_geometry.hpp`, 몬스터 유형 `game_types.hpp`).

## 4. 메시지 버스 규칙

`src/bus/bus.hpp`:
- `subscribe<M>` 는 조립 단계(App·UI 생성자)에서만 부른다. dispatch 가 시작된 뒤 구독을 바꾸지 않는다(락 없이 handler 표를 읽는다). 그래서 UI 는 `App` 생성 뒤·`start()` 전에 만든다.
- `publish` 는 어느 스레드에서 불러도 된다. 메시지는 값으로 복사되어 큐에 들어간다. 받는 쪽이 없어도 오류가 아니다.
- handler 는 `dispatch` 를 부른 스레드(엔진 스레드 하나)에서만 실행된다. 그래서 계층 내부 상태에는 락이 없다. adapter 의 handler 는 오래 막지 말고 자기 스레드의 큐로 넘긴다.
- 처리 순서는 publish 순서(FIFO)다. handler 안에서 publish 한 메시지는 큐 뒤에 붙고 같은 dispatch 안에서 처리된다. 같은 메시지의 handler 는 구독 순서(=조립 순서)대로 불린다.
- `dispatch` 는 한 번에 최대 100000개만 처리한다(handler 가 서로를 끝없이 부르는 실수가 엔진을 멈추지 않게).
- 버스 큐 자체에는 상한이 없다. 가장 많이 들어오는 `CapturedPacket` 은 캡처 adapter 가 `PacketsInterpreted` 확인으로 앞서 보낸 수를 4096 개로 묶는다(§7.1 역압). 다른 메시지는 생산 속도가 정해져 있어(Tick 10ms, 프레임은 요청한 만큼) 묶지 않는다.

메시지 규칙(`messages/common.hpp`):
- 메시지는 만든 뒤 바꾸지 않는 값 struct 다. 큰 바이트열은 `Bytes`(`shared_ptr<const vector<uint8_t>>`), 큰 스냅숏은 `shared_ptr<const StateSnapshot>` 으로 공유한다.
- 시간 이름: `*_wall` 은 epoch 초, `*_mono` 는 steady 초. 좌표계는 이름에 드러낸다: desktop(1920×1080), frame(1280×720), minimap(219×110 ROI), game(게임 타일).
- 계층 사이 순서가 중요한 사건은 같은 입력의 `StateChanged` 보다 먼저 온다(상태 계층). 판단 계층은 `BattleEnded`·`BattleRejected`·`RejectionNoticeSeen` 을 모아 두었다가 다음 `StateChanged`(또는 Tick)에서 반영 뒤 상태로 처리한다(`DecisionEngine::flush_deferred`).
- UI 명령은 `request_id` 를 갖고, 처리한 계층이 `CommandReply` 로 답한다. UI 의 id 는 `0x5549…`('UI')부터다. 판단 계층이 저장 adapter 에 보내는 `SaveConfig` 는 id 0(답 없음)이다.

## 5. 메시지 계약

`src/messages/` 의 메시지마다 보내는 곳과 받는 곳이다(코드의 `publish`·`subscribe` 기준).

### 5.1 시간·생명주기 (`clock.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `Tick` | app(엔진 스레드, 10ms) | state, decide, interpret/vision(판독 끝 시각) |
| `Shutdown` | ui(창 닫기), app(시그널·`stop()`) | app, decide, interpret/vision(stop), screen, hid(Quit), storage(기록 닫기), ui |

### 5.2 패킷 (`packet.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `CaptureStarted` | capture | interpret/packet(새 디코더), state(상태 새로 만들기) |
| `CapturedPacket` | capture(캡처 스레드) | interpret/packet |
| `CaptureEnded` | capture | interpret/packet(남은 버퍼 흘려보내기), state(두 번 미룬 뒤 OFFLINE) |
| `PacketEvent` | interpret/packet | state, capture(현재 패킷저장 목록) |
| `ConnectionClosed` | interpret/packet(서버 포트 8000 FIN/RST) | state |
| `PacketDecodeFailed` | interpret/packet | capture(캡처 중지) |
| `PacketsInterpreted` | interpret/packet(현재 캡처 패킷 256개마다 누적 개수) | capture(역압 풀기) |

### 5.3 상태 (`state.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `StateChanged` | state(입력 하나마다) | decide |
| `CharacterOrMapChanged` | state | decide(진행 중 보정 기록 취소) |
| `BattleEnded`, `BattleRejected`, `RejectionNoticeSeen` | state | decide(미뤄서 처리) |
| `SetManualFlag` | ui | state |
| `AcknowledgeRejection` | decide(`start_hunting`) | state |

### 5.4 화면 (`frame.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `FramePolicy` | decide(조건이 바뀔 때만) | screen(요청 속도), interpret/vision(판독 종류, 색상 식별 모드면 `color` 판독 조건) |
| `RequestReasonFrame` | decide(거절 14) | screen |
| `RequestReconnectFrame` | decide(재접속 로그인 화면 사진) | screen |
| `FrameReceived` | screen | interpret/vision, storage(거절 사진·영상 기록), decide(재접속 사진), app(휴대폰 패널) |
| `FeedStatus` | screen(바뀔 때) | interpret/vision, decide, ui |
| `FrameReading` | interpret/vision | decide |
| `LatestPreview` | screen(최대 10Hz) | (받는 곳 없음. UI 의 화면 보기 창을 없앴다) |
| `CursorCheckRequest` | hid(실행 스레드) | screen |
| `CursorCheckResult` | screen | hid |

### 5.5 HID (`hid.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `SubmitSequence` | decide(`Hunter`, 수동·전투 `run_sequence`) | hid |
| `CancelSequence` | decide(`id` 가 있으면 그 제출만, 없으면 실행 중인 것) | hid(`HidWorker::cancel(id)`) |
| `SequenceFinished` | hid(제출마다 정확히 한 번, busy 포함) | decide |
| `HidControl` | ui | hid |
| `HidStatus` | hid(0.5초마다·시작·중지 뒤) | decide, ui |

### 5.6 저장 (`storage.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `LogLine` | 모든 계층 | storage(`application.log`), ui(로그 창), app(UI 없는 빌드면 stdout) |
| `ReloadConfigs` | app(`start()`) | storage |
| `ConfigLoaded` | storage(시작 때, 포만감.json 이 바뀔 때, `SequenceButtons`·`MobileSlots` 를 저장했을 때) | decide(InputSettings·Reconnect·CameraProfiles 포함), ui·app(휴대폰 패널)(`SequenceButtons`·`MobileSlots` 만) |
| `SaveConfig` | decide(Mapping·CornerRecords·BattleInputs·InputSettings·SatietySequence·Reconnect·CameraProfiles), ui(SequenceButtons·MobileSlots), app(휴대폰 패널, MobileSlots) | storage |
| `ConfigSaved` | storage(`request_id` 가 0 이 아닐 때) | ui, app(휴대폰 패널, MobileSlots) |
| `ReadJsonFile`·`WriteJsonFile` | ui(시퀀스 편집기) | storage |
| `JsonFileRead`·`JsonFileWritten` | storage | ui |
| `TraceOpen`·`TraceEvent`·`TraceClose` | decide | storage |
| `TraceOpened`, `TraceStats` | storage | decide |
| `ReasonFrameProcessed` | storage(거절 14 사진·후처리 끝) | decide |
| `ProcessReconnectFrame` | decide(재접속 사진 + 스크립트 명령) | storage |
| `ReconnectScriptFinished` | storage | decide |
| `HuntingSessionEnded` | decide(접속 종료) | storage(`전투집계_YY.MM.DD.log`) |

### 5.7 UI (`ui.hpp`)

| 메시지 | 보내는 곳 | 받는 곳 |
|---|---|---|
| `ListInterfaces`, `StartCapture`, `SaveRecentPackets` | ui | capture |
| `StopCapture` | ui | capture, decide(보정 기록·입력 중단) |
| `InterfacesListed` | capture | ui |
| `StartHunting`, `StopInputs`, `TestRejection14`, `Corner*`, `SetClickOffset`, `ResetMapping`, `PreviewTarget`, `RunSequence`, `SaveBattleInputs`, `SaveCameraProfile`, `ResetCameraProfiles`, `SaveInputSettings`, `SaveReconnectSettings` | ui | decide |
| `SetVideoMode` | (보내는 곳 없음. UI 의 영상 모드 선택을 없앴다) | decide |
| `MobileCommand`, `MobileViewing` | app(휴대폰 패널) | decide |
| `MobilePanelStatus` | app(휴대폰 패널 시작·휴대폰 접속, 꺼져 있으면 그 이유) | ui(휴대폰 탭) |
| `CommandReply` | capture, decide | ui, app(휴대폰 패널, 자기 `request_id` 만) |
| `UiView` | decide(10Hz) | ui |
| `BattleInputsView` | decide(로드·저장 때) | ui |
| `CameraProfilesView` | decide(이동 시간 표 로드·학습·저장 때) | ui |
| `InputSettingsView` | decide(입력 설정·포만감.json 로드, 저장, 재접속 설정 때) | ui |
| `ReconnectSettingsView` | decide(재접속 설정 로드·저장 때) | ui |
| `RejectionAlarm` | decide(거절·전투 진입 지연 알림) | ui, app(휴대폰 패널) |

`InputOwner::Trigger` 는 거절 14 커서 이동·공지 입력(`RejectionMove`·`RejectionNotice`)의 주인이다. `FrameReading.analyzed=false`(판독 전에 밀린 프레임)는 보내지만 판단 계층이 버리고 아무도 기록하지 않는다.

## 6. 스레드와 동시성

| 스레드 | 만드는 곳 | 하는 일 |
|---|---|---|
| main | `main.cpp` | UI 빌드: SDL·ImGui 렌더 루프(`ui::Application::run`, 약 30Hz 로 `Inbox` 를 비운다). UI 없는 빌드: `App::wait_shutdown` |
| 엔진 | `App::start` | 10ms 마다 `Tick` 을 보내고 그 사이에는 메시지가 오면 깨어 `bus.dispatch`. 모든 handler 가 여기서 돈다 |
| 시그널 감시 | `main.cpp` `SignalWatcher` | SIGINT·SIGTERM 을 파이프로 받아 `Shutdown` 을 한 번 보낸다 |
| 캡처 | `CaptureAdapter::run_capture` | `pcap_next_ex`(timeout 100ms) → `CapturedPacket`. 해석된 `PacketEvent` 중 이동 메시지를 뺀 최근 100개 보관(현재 패킷저장). 해석 확인보다 4096 개 앞서면 보내기 전에 기다린다(역압) |
| 캡처 작업 | `CaptureAdapter` | 인터페이스 목록, 최근 패킷 파일 저장 |
| 화면 리슨 | `ScreenAdapter::listen_loop` | 연결 하나씩 받아 요청·수신·커서 질의를 순서대로 |
| 커서 마감 | `ScreenAdapter::cursor_deadlines` | 송신기가 답하지 않아도 커서 확인 결과를 마감 시각에 낸다 |
| 판독 | `FrameInterpreter::run` | OpenCV 판독. 대기 슬롯은 하나(최신 프레임으로 교체) |
| HID 서비스 | `HidAdapter::service_main` | BlueZ 등록·해제, 0.5초마다 `HidStatus` |
| HID 실행 | `HidWorker::run` | 고정 CPU 에서 시퀀스 실행(대기·누름·해제) |
| BlueZ GLib | BlueZ 전송 | D-Bus 메서드 호출(ReadValue·StartNotify 등) 처리 |
| 저장 작업 | `StorageAdapter::work` | 설정·JSON 파일, `application.log`, 1초마다 포만감.json 감시 |
| 진단 기록 ×2 | `TraceWriter` | `trace.jsonl`(큐 64), `frames.jsonl`(큐 128) + JPEG. 큐가 차면 버리고 센다 |
| 거절 후처리 | `StorageAdapter::reason_work` | `14/reason.png` 저장과 사진 후처리 프로세스(60초 제한)·공지글 스크립트, 재접속 사진(`logs/reconnect/`) 저장과 재접속 스크립트(시간 제한 없음) |
| UI 우편함 | — | 스레드가 아니다. `Inbox` 가 엔진 스레드에서 메시지를 복사해 두고 렌더 루프가 꺼낸다(최대 5000개) |

동시성 규칙:
- 계층 상태는 엔진 스레드만 만진다. 다른 스레드는 `publish` 만 한다. adapter 안에서 엔진 handler 와 작업 스레드가 함께 쓰는 값만 adapter 가 락으로 지킨다.
- 세대 번호로 늦은 결과를 버린다(Python 의 generation·객체 identity 대신):
  - `capture`(캡처 adapter 가 캡처마다 올림): 해석 계층이 이전 캡처의 늦은 패킷을, 상태 계층이 늦은 종료 알림을 버린다.
  - `capture_epoch`(상태 계층이 `CaptureStarted` 마다 올림): `BattleKey`·`CharacterKey`·`FrameKey` 에 들어가 이전 캡처의 전투 계획·사냥 기준·프레임을 버린다.
  - `policy_id`(판단 계층이 요청 조건이 바뀔 때만 올림): 화면 adapter·해석 계층·판단 계층이 이전 조건의 프레임을 버린다.
  - `connection`(화면 adapter 가 연결·끊김마다 올림): 끊긴 연결의 프레임을 버린다.
  - 제출 id(`InputArbiter::next_id`): `SequenceFinished` 를 수동·사냥·전투 중 주인에게 짝짓는다.
- 상태 계층은 `CaptureEnded` 를 두 번 미뤄 반영한다(`CaptureEndPending`). 캡처 adapter 가 종료를 바로 알리므로, 큐에 먼저 들어온 패킷의 `PacketEvent` 가 OFFLINE 뒤에 반영되지 않게 하기 위해서다.
- CPU: `main` 이 스레드를 만들기 전에 `reserve_input_cpu()` 로 HID CPU 를 프로세스 affinity 에서 뺀다. 이후 스레드는 이를 물려받고, HID 실행 스레드만 그 CPU 에 고정한다. main 전에 생긴 OpenBLAS 스레드는 물려받지 않으므로 `start_pi.sh` 가 `OPENBLAS_NUM_THREADS=1` 로 막는다.
- Tick 주기는 10ms 하나다(`app/app_options.hpp` `kDefaultTickPeriod`). Python 은 전투 12ms·사냥 25ms·그 외 100ms 였고, 가장 빠른 전투 주기보다 조금 빠르게 한 주기로 묶었다. 판단은 Tick 의 시각만 쓰므로 처리가 밀려도 Tick 을 몰아 보내지 않는다. Pi 에서 부담이 보이면 `AppOptions::tick_period` 를 상황별로 바꾸는 방식으로 늘릴 수 있다(지금은 바꾸지 않는다).

## 7. 데이터 흐름

### 7.1 패킷

```
[캡처] pcap_next_ex → parse_tcp_frame(EN10MB·LINUX_SLL·LINUX_SLL2·IPV4) → CapturedPacket
   └ [엔진] PacketInterpreter::on_packet → MonitorDecoder::feed → push(재조립) → drain(길이 헤더) → decode → Record
        ├ PacketEvent{meta, kind, decoded(타입 있는 사건), fields(JSON)}
        └ 서버 포트 8000 의 FIN/RST → ConnectionClosed
   └ [엔진] StateModel::on_packet → CharacterState::apply → GameState::apply
        └ CharacterOrMapChanged → BattleEnded/BattleRejected/RejectionNoticeSeen → StateChanged
   └ [엔진] DecisionEngine::on_state_changed → flush_deferred, CornerCalibration::observe
```

- 캡처 필터 `ip and tcp and (port 8000 or port 4011)`(`StartCapture.server` 가 있으면 + `host <서버>`. 지금 UI 에는 서버 입력 칸이 없다), snaplen 262144, promisc 끔, immediate mode. 인터페이스 이름이 `file:<경로>` 면 pcap 파일을 오프라인으로 읽는다(테스트·재생).
- 재조립(`MonitorDecoder::push`): 연결마다 `Stream` 이 있다. 실시간 모드에서는 SYN 을 못 본 연결을 해석하지 않고 `tcp_fragment` 로만 기록한다(이미 접속 중이면 재접속해야 하는 이유). seq 는 next_seq 기준으로 펼쳐 32비트 감김을 처리한다. 대기 세그먼트가 1024개를 넘으면 그 연결의 재조립을 포기한다.
- 메시지 경계(`drain`): 앞 2바이트가 길이(LE)다. S2C 8000 은 7바이트 헤더(`raw[2]==0`, `raw[3:7]` opcode)이고 나머지는 2바이트 헤더다. 헤더가 맞지 않으면 경계를 잃은 것으로 보고 남은 바이트를 조각으로 흘려보낸다.
- 해석(`decode`): C2S 8000 은 `raw[3:]` 에 17바이트 키 `SHORT_CLIENT_MASK` 가 반복 XOR 되어 있어 풀어서 읽는다. S2C 8000 은 opcode 로 분기하고, 모르는 opcode 는 `decode_message`(오프라인 해석기의 최소 구조 해석)로 넘긴다. 무시 opcode `0x2713`·`0x1F82`(`is_ignored_opcode`)는 레코드를 만들지 않는다. 구조가 맞지 않으면 `decode_error` 레코드가 된다.
- 교차 확인(`PacketEvidence`): 메시지 하나로 확정할 수 없는 사건을 연결 단위로 판정한다. 예: "전투 요청 → 0.1초 안의 `0x3239` → 바로 이어지는 `0x03F0` 코드 14" = 전투 거절. `PlayerIdentity` 는 4011 연결의 캐릭터 이름과 5초 안의 게임 진입을 이어 본캐 ID 를 찾는다. `track_battle_experience` 는 전투 전후 경험치를 비교한다.
- `PacketEvent.decoded` 는 상태 계층이 쓰는 kind 만 struct 로 바꾼 것(`typed_event.cpp`)이고, 나머지는 `OtherKind` 다. 상태 계층은 `fields` 를 읽지 않는다. `fields` 는 Python 과 같은 키의 전체 해석(진단·골든 비교용)이다.
- 해석 예외(DecodeError 가 아닌 것)가 나면 디코더 상태가 깨졌을 수 있어 그 캡처의 이후 패킷을 버리고 `PacketDecodeFailed` 로 캡처를 멈춘다.
- 역압(Python 캡처→해석 큐 `maxsize=4096` 과 같은 의미): 캡처와 해석은 서로를 include 할 수 없어 버스 메시지로 잇는다.
  - 해석 계층은 현재 캡처의 `CapturedPacket` 을 처리할 때마다 세고(해석 오류 뒤 버린 패킷 포함, 이전 캡처의 늦은 패킷 제외) 256개(`msg::kPacketsInterpretedEvery`)마다 `PacketsInterpreted{capture, 누적 개수}` 를 보낸다. 패킷마다 보내지 않아 버스 부하는 1/256 이다.
  - 캡처 스레드는 `CapturedPacket` 을 보내기 전에 "보낸 수 − 확인된 누적 수 < 4096"(`msg::kCaptureBacklogLimit`)이 될 때까지 condition_variable 로 기다린다. 기다리는 동안 커널 버퍼가 차면 커널이 패킷을 버린다(Python 에서 tshark 파이프가 막힐 때와 같다).
  - 확인은 누적 값이라 늦게 오거나 하나를 건너뛰어도 다음 알림으로 맞춰지고, 캡처 adapter 는 다른 세대의 알림과 이미 받은 값보다 작은 값을 버린다. 두 카운터는 `StartCapture` 마다 0 이 된다.
  - 확인은 버스 큐 뒤에 붙으므로 실제 처리보다 늦게 도착한다. 그래서 확인 값은 실제 처리 수 이하이고, 묶인 패킷 수는 4096 을 넘지 않는다. 간격(256)이 상한보다 작으므로, 엔진이 쌓인 패킷을 다 처리하면 미확인 수가 255 이하가 되어 반드시 풀린다(`static_assert`).
  - 중지·해석 오류·종료(`request_stop`)는 중지 표시를 세우고 기다림을 바로 깨운다. `App::stop` 은 엔진 루프가 끝난 뒤 캡처를 멈추므로 확인이 다시 오지 않아도 이것으로 풀린다. 기다리던 패킷은 보내지 않는다.
  - 해석 계층 없이 캡처 adapter 만 붙이면 4096 개 뒤에 멈춘다(adapter 단위 테스트가 이것을 확인한다).

판단에 쓰는 주요 kind:

| kind | opcode | 쓰는 곳 |
|---|---|---|
| `player_id_candidate` | S2C 0x061B | 본캐 ID |
| 위치 갱신(`EntityPositionUpdates`) | S2C 0x03EE | `GameState::position` |
| `entity_update_candidate` | S2C 0x03FA | 좌표·유형·교전 신호 무효화 |
| `entity_detail_candidate` | S2C 0x03F9 | 엔티티 유형 |
| `combat_mode` | S2C 0x0619 | 전투모드 확인 |
| `battle_wait_signal_candidate` | S2C 0x0622 | 전투 대기, 클릭 제외 |
| `battle_entry_candidate` | S2C 0x03F0 | 전투 진입 |
| `battle_end_candidate` | S2C 0x308C | 전투 종료 |
| `battle_end_notice_candidate` | S2C 0x32DF | 전투 종료 |
| `battle_result_snapshot_candidate` | S2C 0x0FA4 | 전투 종료, 종료 후 좌표 |
| `satiety_candidate` | S2C 0x1772 | 포만감 |
| `map_transition_candidate` | S2C 0x0709 / 0x0407 | 맵 변경 |
| `character_selection_candidate` | S2C 0x753A | 캐릭터 선택 화면 |
| `battle_rejection_notice_candidate` | C2S 0x30DE | 전투 불가 알림 |
| `battle_rejection_response` | (교차 확인) | 거절 14 처리 |
| `entity_id_candidate` | — | 유저-몬스터 교전 짝 |

레코드 JSON(`record_to_json`, 스키마 `gersang.monitor/1`): `schema, source, time, unix_s, frame_first_byte, direction, server_port, src, sport, dst, dport, session, tcp_seq, boundary, length, raw_hex, status(decoded|partial|unknown), unit(message|tcp_fragment), opcode("0x%04X") 또는 reason, decoded{kind, ...}`.

### 7.2 영상

```
[엔진] DecisionEngine::advance_video → VideoPolicy::update → (바뀌면) FramePolicy
[화면 리슨] ScreenAdapter::serve: 조건 읽기 → 'F' 또는 'R'+기록ID → 헤더+JPEG → FrameReceived
[엔진] FrameInterpreter::on_frame: 지금 policy_id·연결이면 대기 슬롯에 넣는다(밀린 것은 analyzed=false)
[판독] classify_battle_frame(jpeg, mode) → 배치는 같은 조건·연결에서 두 프레임 연속 같아야 pattern 에 싣는다
[엔진] DecisionEngine::on_frame_reading → latest_, 전투 판독은 최근 8개까지 모았다가 다음 Tick 에 BattleCamera 로
```

화면 좌표계 세 가지가 섞이므로 변환 함수를 거친다(`common/screen_geometry.hpp`, `decide/geometry.hpp`).
- frame: 1280×720(노트북이 1920×1080 을 축소한 것)
- minimap ROI: `frame[610:720, 160:379]` = 219×110
- desktop: 1920×1080. `goto` 좌표와 HID 절대좌표의 기준

### 7.3 입력

```
판단 (Hunter::tick → EnginePort::submit / DecisionEngine::run_sequence)
  ├ common::validate_sequence(steps, 1920, 1080)   ← 실패하면 아무것도 보내지 않음(DecisionError)
  ├ DecisionEngine::request_input(kind) → InputArbiter::admit(우선순위)
  │    └ AfterCancel 이면 CancelSequence{실행 중 id} → 그 결과가 오면 대기 칸의 입력을 제출
  └ SubmitSequence{id, owner, steps, jitter}
[엔진] HidAdapter::on_submit: 다시 검증 → 서비스가 없으면 failed → HidWorker::submit(실행 중이면 busy)
[HID 실행, 고정 CPU] HidWorker::execute
   ├ goto 뒤 첫 누름 전: CursorCheckRequest → [화면] 'X' 질의 → CursorCheckResult → cursor_result
   ├ 보고서: Transport::keyboard / mouse → BlueZ PropertiesChanged(notify)
   └ 끝: 해제 → SequenceFinished{id, owner, result}
[엔진] DecisionEngine::on_sequence_finished → InputArbiter / Hunter / BattleCamera 중 주인에게 전달 → 다음 Tick 에 거둔다
```

### 7.4 기동과 종료

- 기동(`main`): HID CPU 예약 → `AppOptions`(환경 변수) → 시그널 감시 → `App` 생성(저장 → 캡처 → 패킷 해석 → 상태 → 프레임 해석 → 판단 → 화면 → HID, 구독 등록) → UI 생성 → `App::start`(시작 로그, `ReloadConfigs`, 엔진 스레드) → UI 루프. 각 계층은 기본값으로 시작했다가 `ConfigLoaded` 로 저장된 값을 받는다. HID 는 `HidControl Start` 를 받을 때 BlueZ 에 등록한다. `App::start` 가 이것을 한 번 보내므로 앱이 뜨면 광고가 시작된다. 이후 `Stop` 전까지는 전송이 죽으면(bluetoothd 재시작 등) 서비스 스레드가 5초 간격으로 다시 등록한다(`HidAdapter::service_main`).
- 종료: `Shutdown`(창 닫기·시그널·`App::stop`)을 받으면 판단은 보정 기록·입력을 멈추고 진단을 닫는다. HID 는 Quit 을 받는다. 엔진 루프가 남은 메시지를 마저 처리하고 끝나면 `App::stop` 이 캡처 → HID(실행 중 시퀀스 취소, 키 해제, BlueZ 해제를 기다림) → 화면 → 프레임 해석 → 저장(로그를 다 쓴 뒤) 순서로 스레드를 멈춘다. 30초 안에 끝나지 않으면 `_Exit(1)`.

## 8. 상태 모델

### 8.1 GameState / Entity (`state/world.hpp`)

- 세션 단위: `session`, `server_ip`. 캐릭터 단위(`reset_character` 로 지움): `player`(본캐 ID), `map_name`, `battle`, `entities`(처음 본 순서를 지키는 `EntityTable`), 포만감, 경험치, 교전 신호.
- `Entity`: `x, y, seen, moved_at, type_code, subtype, name`.
- `position(id, x, y, stamp)`: `seen` 보다 이른 패킷은 무시한다. 좌표가 실제로 바뀔 때만 `moved_at` 을 갱신한다. 처음 보이거나 같은 좌표를 다시 받은 것은 이동이 아니다.
- 필드 몬스터 유형 기억: 같은 맵에서 120초 안이면 위치 패킷만 받은 객체의 유형을 ID 로 복원한다. 또 이름(0x03FD)별 유형을 기억해, 상세 패킷 없이 이름만 받은 몬스터에 같은 이름 몬스터의 유형을 붙인다. 맵이 바뀌면 둘 다 지우고, `0x03FA` 가 오면 그 ID 의 유형·이름을 지운다(ID 가 재사용될 수 있다).
- `0x03F8` 컨테이너의 22바이트 압축 레코드는 레코드마다 type 이 몬스터·유저인 것만 읽는다(예전에는 하나라도 몬스터가 아니면 전부 버렸다).
- 교전 신호: `entity_id_candidate` 는 유저 ID 뒤 20ms 안에 오는 몬스터 ID 와 짝지어 11초 동안 교전으로 둔다. 직접 대기 신호(0x0622)는 2초 유지한다. 수치는 `state/constants.hpp`.
- 다른 세션의 패킷은 로그인·캐릭터 전환 신호일 때만 받아들인다.

### 8.2 CharacterState / Phase (`state/character_state.hpp`)

`phase()` 우선순위: `Offline`(캡처 꺼짐·연결 종료) > 사망(`FieldBlocked`) > `Battle` > 전투 불가 사유(`FieldBlocked`) > `Waiting` > `Unknown`(필드 미확정) > `FieldUnconfirmed`(전투모드 미수신) > `FieldReady` / `FieldBlocked`(전투모드 꺼짐).

| Phase | 문구(`msg::phase_text`) |
|---|---|
| `Unknown` | 확인 중 |
| `Offline` | 캡처 중지 / 연결 종료 |
| `FieldReady` | 일반 필드 · 전투 가능 |
| `FieldUnconfirmed` | 일반 필드 · 전투모드 미수신 |
| `FieldBlocked` | 일반 필드 · 전투 불가 |
| `Waiting` | 전투 대기 |
| `Battle` | 전투 |

- 전투 불가 사유(`blocked_reason`): 본캐릭터 사망, 포만감 0, 전투 거부 패킷.
- 전투 주기: 진입할 때 `battle_number` 를 올리고 진입 패킷의 steady 시각(`battle_entered_monotonic`)을 기록한다. 16초 감시의 기준이다. 종료는 종료 kind 나 같은 세션의 새 일반 필드 몬스터 패킷(`field_return_signal`)으로 판정한다. `finish_battle` 은 한 주기에 한 번만 엔티티를 비우고 전투 전 필드 좌표를 복원하며 '전투종료' 를 1초 표시한다.
- `dead`, `checking_whisper` 는 UI 가 `SetManualFlag` 로 바꾼다(패킷으로 확정할 수 없다). `rejected` 는 `AcknowledgeRejection` 으로 푼다.

### 8.3 StateSnapshot

상태 계층은 입력 하나를 처리할 때마다 불변 `StateSnapshot`(version 이 1씩 오름)을 `StateChanged` 로 보낸다. 판단·UI 는 이것으로만 상태를 읽는다. `cause` 는 그 스냅숏을 만든 입력의 요약이다(패킷 kind·방향·시각 등. 좌상단 보정이 패킷 사건을 따로 구독하지 않게). 전투 배치(Python `CharacterState.pattern`)는 영상 판독 결과라 판단 계층이 `BattleKey` 와 함께 가진다.

### 8.4 표시 단계 (`decide/status_view.hpp`)

`display()` 는 Phase 와 판단 계층의 배치 문구로 화면 단계(`DisplayStage`)를 정한다: 게임 접속 시도 중 / 전투 패턴 읽기 / 전투 / 전투 대기 / 전투 불가 / 전투종료 / 전투 가능 상태 대기중(귓속말 확인) / 전투 가능. 영상 요청 속도(§9.5)는 문구가 아니라 이 enum 으로 정한다.

### 8.5 DecisionEngine 의 입력 소유권

| 값 | 의미 |
|---|---|
| `arbiter_.active` | HID 에 제출해 결과를 기다리는 입력(id·주인·`InputKind`·제출 때 우선순위). 사냥 입력 포함 |
| `arbiter_.pending` | `active` 의 취소를 기다리는 선점 입력 한 칸(`kPendingInputMaxSeconds` 1초를 넘기면 버린다) |
| `arbiter_.manual` | 사냥이 아닌 입력(수동 시퀀스·미리보기·마우스 테스트·재접속·거절 14·전투 입력)의 결과를 거두는 칸 |
| `hunter_` 의 제출 | 필드 자동 입력 |
| `battle_camera_` | 지금 전투 계획(입력 id 는 `manual` 칸과 같다) |
| `rejection_paused_` | 거절 14 이후 모든 입력 차단. 거절 처리(`rejection_workflow_active_`)가 끝나거나 실패하면 `finish_rejection_workflow` 가 푼다(처리 중이 아니면 `start_hunting` 도 푼다) |
| `battle_handled_` | 사용자가 멈춘 전투의 키. 같은 전투에 자동 입력을 다시 붙이지 않는다 |

한 순간에 실행 중인 시퀀스는 최대 하나다. 모든 제출은 `DecisionEngine::request_input(kind, steps, jitter)` 을 거친다. `InputArbiter::admit` 이 우선순위를 비교해 바로 제출(`Now`), 실행 중인 낮은 입력을 `cancel_input(id)` 로 취소한 뒤 대기 칸에서 제출(`AfterCancel`), 거절(`Rejected`) 중 하나를 정한다. 수동 시퀀스는 그 전에 `InputArbiter::check_run` 이 종료 중·거절 14·보정 중·자동 사냥 켜짐(전투 입력은 예외)·BLE 미연결이면 거부하고, 시퀀스가 쓰는 장치(마우스·키보드)의 구독만 요구한다(다른 입력이 실행 중인지는 `admit` 이 본다). `advance` 는 `manual` 칸이 비어 있고 사냥 외 입력이 실행 중이 아닐 때만 `Hunter::tick` 을 부른다.

## 9. 기능별 설계

### 9.1 필드 자동 사냥 (`decide/hunter.cpp`)

`Hunter::tick` 은 한 틱에 최대 한 건만 제출한다. 순서:
1. 캐릭터 키(`capture_epoch, session, player`)가 바뀌면 유형 기준과 타이머를 버린다.
2. 지난 제출 결과 거두기: `cursor_unconfirmed`(클릭 전) → 그 건만 건너뛰고 1초 뒤 다시 고른다. `cancelled` → 사냥 유지. 그 밖의 실패(`busy` 포함) → 사냥을 끈다. 마우스 누름 보고서가 수락됐으면 유형 기준을 갱신한다.
3. 수동 전투의 상대 유형(`battle_target`)을 전투마다 한 번 기준으로 삼는다.
4. 진행 중 우클릭 대상이 사라지거나 유형이 바뀌거나 전투/대기 신호가 걸리면 취소한다.
5. 초상화 확인(`checking_portraits`, 자동 사냥 시작·캐릭터 변경·전투 종료·귓속말 확인 완료·본캐 부활 표시 뒤. 기준은 시작·접속·캐릭터 변경 때 버린다): 기준(`portrait_baseline`)이 없으면 포만감 시퀀스를 한 번 실행하고 `kPortraitSettleSeconds`(1초) 뒤 12칸 회색조 밝기(`msg::PortraitReading`)를 기준으로 저장한다. 기준이 있으면 `darkened_portraits`(기준의 80% 미만, 기준 30 미만 칸 제외)로 사망을 본다. 본캐(0번 칸)면 `LeaderRevive`(기본 `좌클릭 두 번 → Enter`), 일반 캐릭터만이면 포만감. 초상화가 안 보이면 F 를 한 번 누르고, 그래도 안 보이면 사냥을 끈다.
6. 필드 정체 복구: 활동 없이 20초이면 `IdleRecovery`(`좌클릭 두 번 → Enter`).
7. 포만감 회복: 2000 이하 75%, 1500 이하 90%, 1000 이하 100%. 더 높은 확률 구간에 처음 들어설 때 한 번 추첨한다.
8. 전투모드 준비: 미확인이면 A(3초 간격), 확인되면 전투모드 epoch 마다 F 한 번.
9. 우클릭: 후보는 `targeting::exclusion_reason` 이 비어 있는 몬스터(내 캐릭터·유저·좌표 없음·교전/대기 신호·최근 0.5초 무이동 제외)이고 유형 기준과 같은 것(`MonsterType::matches`: 이름이 같거나, 유형 코드가 같고 하위 유형이 같거나 한쪽이 모름). `nearest_index` 로 가장 가까운 것을 고르고 `ScreenMapping::click_target`(Y 보정 포함)이 `kMonsterClickBounds`(X 400~1600, Y 75~890) 안이어야 한다. 제출 간격 0.9~1.1초 균등 추첨(`kClickIntervalSeconds`·`kClickJitterSeconds`, `Random` 주입).

A·F·정체 복구 앞부분·본캐 사망 회복 앞부분·우클릭 형태는 입력 설정(`common::InputSettings`)에서 읽는다. 사냥 입력은 지터 없이 보낸다. `reason` 이 지금 대기 사유이고, `entity_rows` 가 같은 제외 규칙으로 객체 목록의 판정 열을 만든다.

### 9.2 좌표 보정 (`decide/corner_calibration.cpp`, `decide/screen_mapping.cpp`)

- 화면 기준: 캐릭터는 (960,540), 게임 영역은 (240,0)~(1680,1080)(`kGameViewport`).
- 기록 한 회: `begin` → 사용자가 (240,0)을 직접 우클릭 → 도착 후 `finish`. S2C 로 받은 내 좌표만 쓴다. 관찰(`observe`)은 `StateChanged.cause` 로 패킷마다 불린다.
- `apply`: 등각 투영 `u = dx - dy`, `v = dx + dy` 로 회차마다 `sx = -720/u`, `sy = -540/v` 를 구하고, 중앙값에서 25% 넘게 벗어난 회차가 있으면 거부한다. 합성 기준점 3개로 `ScreenMapping::fit`.
- `ScreenMapping::fit`: 정규방정식 최소제곱(3×3 가우스-조르당). `project` 는 절편을 무시하고 원점을 (960,540)에 고정한다. `y_offset` 은 `click_target` 에서만 더한다.
- 저장은 판단 계층이 `SaveConfig`(Mapping·CornerRecords)로 보내고 저장 adapter 가 원자적으로 쓴다. 시작 때 `viewport` 가 `kGameViewport` 가 아닌 옛 보정은 버리고 Y 보정만 이어받는다.

### 9.3 전투 (`decide/battle_camera.cpp`)

```
배치 확정 (FrameInterpreter 가 두 프레임 연속 확인, 상대가 2~3부대가 아니면 퇴각 사유)
  → 중앙 방향키 100ms + 시작 시퀀스를 한 번에 제출 (resolve_start: {"goto":"inward"} → 내 방향 좌표)
  → 대상마다 (내 방향에서 시계 방향, 정반대 부대는 마지막):
       시점 이동: 대상 체력바가 안 보이면 plan_view_move 가 대상 점이 흰 사각형 안에 들 만큼 화살표(대각선 가능)·시간을 계산 → 누른 뒤 새 프레임 확인
                  measure_movement 가 흰 사각형 이동으로 속도(px/ms)를 배움(화살표별 최근 3개 중앙값)
       조준 공격: visible_enemy_group(대상 부대 체력바) → 발밑 평균 → attack_cursor(내 쪽으로 lead_px) → 공격 시퀀스
       시점 복귀: 다음 대상이 있으면 공격 뒤에 이어 붙임
  → 퇴각: open(Esc) → 메뉴 확인 → click(중앙 좌클릭) → 확인창 확인 → confirm(Enter) → 종료 패킷 대기
```

- 퇴각 조건(`retreat_trigger`): 이미 정한 사유(상대 2~3부대 조건 불충족 등), 진입 패킷부터 16초, 6초 동안 진척 없음. 모든 대상 처리도 퇴각이다. 감시가 걸리면 실행 중인 어떤 입력이든 취소한다.
- 입력 하나를 보낸 뒤에는 그 입력이 끝난 다음에 요청된 프레임만 보고 다음을 정한다(`after`). 프레임 나이 제한: 판단 0.6초, 조준 0.2초.
- 공격이 중간에 실패하면 `remaining_attack_steps` 로 남은 단계만 다시 보낸다(공격 키가 두 번 나가지 않게, 2회까지).
- 미니맵 부대 추적(`observe`): 점을 각 부대의 직전 점들에 거리로 다시 배정한다(반경 18px, 애매하면 방향 구역으로). 방향 구역을 넘는 부대도 따라간다.
- 퇴각은 단계마다 화면(`RetreatOverlay`)으로 확인하고 한 번 재시도한다. 화면이 없으면 감시 퇴각일 때만 직전 HID 성공을 근거로 넘어간다. 실패하면 16초 시각에 한 번 더 퇴각한다.
- 전투 입력은 `InputOwner::Battle`, 지터 없이 `manual` 칸으로 보낸다. 우선순위는 `Battle`(기본 5), 퇴각 단계는 `Retreat`(9 고정)다. 사망(UI 수동)이면 퇴각 외 입력을 끊는다.
- Tab이 이미 켜져 있다고 가정해 첫 전투부터 패턴을 즉시 읽는다.
- 전투 모드: `battle_inputs.json` 의 `battle_mode` 가 `color` 면 2번 색상 식별 모드다. `BattleCamera` 를 만들 때 정해 그 전투 동안 고정하고, 대상 연관·조준·시점 이동의 차이는 `color_attack` 한 곳에 있다(HP바 경로는 그대로). 판독·판단 방법은 [BATTLE_VISION.md §9](BATTLE_VISION.md#9-색상-식별-모드-전투-모드-2번).
- 진단(`BattleTraceRecorder`): `logs/battle_diagnostics/<전투>/trace.jsonl` 에 `start`·`frame_rate`·`frame`·`candidates_locked`, 판단(`input`·`wait`·`busy`·`ble_wait`·`watchdog`·`error`·`retreat_unconfirmed`, 같은 판단이 되풀이되면 한 번만), `input_result`·`camera_feedback`·`camera_after_return`·`battle_end_packet`·`stop_inputs`·`end` 를 남긴다. 판독 알고리즘은 [BATTLE_VISION.md](BATTLE_VISION.md).

### 9.4 전투 거절 14 와 전투 불가 영상 기록

- S2C 거절 14(현재 세션, 8000, `BattleRejected.code == 14`, `handle_rejected`): 휴대폰 수동 입력 중이 아니면 재접속을 멈추고 `rejection_paused_`·`rejection_workflow_active_` 를 세운 뒤 입력을 즉시 멈춘다(`stop_inputs`). 처리(`advance_rejection_workflow`)는 차례로:
  1. 패킷 수신 단조 시각에서 1초가 지난 첫 Tick 에 `RejectionMove`(기본 (1400,200) 이동 → 100ms)를 낸다. 이 입력과 아래 공지 입력만 차단 중에 허용한다.
  2. Windows에서 확인한 커서가 마지막 이동 목표의 각 축 ±3px 안에 들어오면 `RequestReasonFrame`을 보낸다. 좌표 확인에 실패하면 촬영을 중단한다. 화면 adapter 는 다음 요청을 이 사진으로 쓰고, 저장 adapter 가 `logs/14/reason.png` 에 원자적으로 저장한 뒤 자기 스레드에서 사진 후처리(`reason_command`, 60초 넘으면 프로세스 그룹을 SIGKILL)와 공지글 스크립트(`notice_command`, 제한 없음)를 실행하고 `ReasonFrameProcessed` 로 알린다.
  3. `RejectionNotice`(`notification_sequence`: `/home/pi/stprocess/결과.txt` 첫 줄을 `keyboard_string` `us` 로 입력)를 낸다.
  - 끝나거나 어느 단계든 실패하면 `finish_rejection_workflow` 가 차단을 풀고 `AcknowledgeRejection` 으로 상태 계층의 거부 표시도 푼 뒤, 거절 전에 사냥 중이었으면 사냥을 다시 켠다. 처리 중에는 `start_hunting` 이 거부된다.
- 14번 공지 픽셀의 그레이스케일 값이 100 이하이면 판정 JPEG의 수신 시각(ns)을 기록 ID로 사용한다. 판정 JPEG를 먼저 보관하고 셔플과 동시에 18초 동안 `FramePolicy.recording` 을 실어 20 FPS 로 요청한다. 화면 adapter 는 송신기가 `R` 을 지원하면 `R`+ID 로 노트북도 같은 프레임을 저장하게 하고, 저장 adapter 는 기록 구간 프레임을 `logs/video_rx/rejection_<ID>/` 에 쓴다.

### 9.5 영상 요청 정책 (`decide/video_policy.cpp`)

| 상황 | FPS | 판독(`ReadingMode`) |
|---|---|---|
| `자동`: 게임 접속 시도 중, 귓속말 확인, 전투 대기 | 20 | None |
| `자동`: 전투종료 | 1장 | None |
| `자동`: 전투 가능 / 전투 불가 | 0(쉼) | None |
| `20 FPS` / `사진 한 장` / `무시` | 20 / 1장(누를 때마다) / 0 | None |
| 전투: 배치 확정 전 | 10(`kBattleFps`) | Pattern |
| 전투: 배치 확정 뒤 | 10 | Camera(미니맵 + 체력바) |
| 전투: 퇴각 중 | 10 | Retreat(미니맵 + 퇴각 창) |
| 전투 밖: 초상화 확인 중(`Hunter::awaiting_portraits`) | 2 | Portraits(12칸 밝기) |
| 14번 공지 픽셀 100 이하 판정 뒤 18초 | 20(우선) | 위와 같음 |
| 휴대폰 패널이 보는 중 | 최소 20 | 위와 같음 |

영상 모드는 `SetVideoMode` 로 바꾸게 되어 있지만 지금 UI 에는 모드 선택이 없어 항상 `자동` 이다.

조건(키·FPS·판독·기록)이 바뀔 때만 `policy_id` 를 올려 `FramePolicy` 를 보낸다. 화면 adapter 는 늦어진 만큼 따라잡되 최대 반 간격만 당긴다. 거절 사진 요청이 걸려 있는 동안은 그 사진을 받을 때까지 일반 요청을 하지 않는다.

### 9.6 시퀀스 (`common/sequence.cpp`)

명령 표와 사용자 규칙은 [PI_APP_README.md §11](PI_APP_README.md#11-시퀀스). 구현 규칙:
- `validate_sequence` 가 JSON 전체를 `CompiledStep` 목록으로 바꾼다(좌표·usage·버튼 비트·글자별 타건). 판단 계층(제출 전)과 HID adapter(실행 전)가 같은 함수를 쓴다. 오류 문구는 Python 과 같은 영어다.
- 버튼 번호는 시퀀스에서 1=오른쪽, 2=왼쪽, 3=가운데이고, HID 비트로는 1=왼쪽, 2=오른쪽, 4=가운데다. 변환은 `validate_sequence` 한 곳에서만 한다.
- `keyboard_string` 의 `us` 는 출력 가능한 ASCII 와 `\n`(Enter)만, `ko_2set` 은 한글 음절·자모를 두벌식 자모 키로 바꾼다(숫자·일부 기호는 US 인코딩).
- 지터: `jitter=true` 면 각 대기를 +1~10% 늘린다(seed 는 결과에 남는다). 뗀 뒤 다음 동작까지 35ms(`kReleaseGapMs`). 키 100ms·클릭 120ms 누름.
- 전투 입력 설정(`decide/battle_inputs.cpp`)은 시작·대상 3개(공격·복귀·`lead_px`·`pan_ms`)·퇴각(open/click/confirm)·`retreat_gap_ms` 를 가진다. `validate_battle_inputs` 는 실제 실행 형태(`at_aim`·`join_steps` 로 결합한 결과)로 검증한다.

### 9.7 주기적 재접속 (`DecisionEngine::advance_reconnect`)

- 설정은 `common::ReconnectSettings`(`pi/reconnect.json`, `ConfigName::Reconnect`)다. 판단 계층은 `ConfigLoaded`·`SaveReconnectSettings` 로 받고(`apply_reconnect_settings`, 다음 재접속 시각을 새 주기로 다시 잡는다), 시퀀스 파일은 `set_reconnect_reader` 로 받은 함수로 쓸 때마다 다시 읽는다. 상대 경로는 `resolve_reconnect_path` 로 pi 디렉터리 기준이 된다.
- 단계(`ReconnectPhase`): `Idle` → `Logout`(시퀀스 1) → `PhotoWait`(`photo_delay_seconds`) → `Photo`(`RequestReconnectFrame`, 15초 안에 화면이 없으면 중단) → `Script`(`ProcessReconnectFrame` → 저장 adapter 가 `logs/reconnect/` 에 JPEG 저장 후 명령 실행 → `ReconnectScriptFinished`) → `LoginReady`(`login_delay_seconds`) → `Login`(시퀀스 2) → `Idle`.
- 시작 조건: 켜져 있고, 접속 집계가 시작됐고, 자동 사냥 중 필드(전투·대기·사망·귓속말 확인 아님)이며, 주기가 지났고, 수동·사냥 입력·거절 14 처리·보정이 없을 때. 시작하면 사냥을 끄고 `InputKind::Reconnect` 로 제출한다. 진행 중에는 전투 입력을 내지 않는다.
- 설정을 꺼도 진행 중인 재접속은 끝까지 간다. 단계 문구는 `reconnect_status` 가 만든다.

## 10. HID

- `reserve_input_cpu`(`adapters/hid/hid_adapter.cpp`): `PI_HID_CPU`(없으면 허용 CPU 중 최대 번호)를 고르고 환경 변수에 다시 적은 뒤 프로세스 affinity 에서 뺀다. 허용 목록 밖이면 시작하지 않는다. CPU 가 하나면 빼지 않는다.
- `HidWorker`: 실행 스레드를 그 CPU 에 고정하고 `sched_getcpu` 로 확인한다(실패하면 HID 시작 실패). `submit` 은 큐에 넣지 않고 실행 중이면 `busy`. `wait` 는 조건 변수로 자므로 `cancel` 이 바로 깨운다. `cancel(id)` 는 그 제출이 실행 중일 때만 취소한다(id 가 없으면 무엇이든). 어떤 경로로 끝나도 해제 뒤 결과를 한 번 낸다. 결과: `completed` / `cancelled` / `cursor_unconfirmed` / `failed` (+ adapter 의 `busy`).
  - 커서 확인: `goto` 뒤 첫 누름 전에 `CursorCheckRequest` 를 내고 `(id, step)` 이 맞는 답만 받는다. 상한 1200ms. 도착하면 40ms 뒤 다음 입력을 보낸다. 화면 adapter 는 15ms 간격으로 `X` 를 물어 ±3px 이내면 확인으로 본다.
  - 좌표 변환: `픽셀 × 32767 / (크기 - 1)` 반올림(`absolute_axis`).
  - 결과에는 `io_cpu`, `queue_ms`, `completed_mono` 와 보고서마다 `step`(끝난 뒤 해제는 null), `cpu`, `start_ms`, `end_ms`, `accepted`, `waits[].measured_ms` 가 있다. `accepted` 는 로컬 D-Bus 가 신호를 받았다는 뜻이고 Windows 수신 확인이 아니다.
- BlueZ 전송(`adapters/hid/bluez_transport.cpp`): GIO 시스템 버스에 GATT 객체(HID 0x1812, Device Information 0x180A, Battery 0x180F), 광고(Appearance 0x03C0, LocalName·Alias `Pi5-ABS-HID`), DisplayOnly 에이전트를 등록한다. 보고서는 특성의 `PropertiesChanged(Value)` 로 보내고 BlueZ 가 notify 로 바꾼다. 현재 bluetoothd(`owner_`)가 부른 호출만 받는다. 정리 때 등록을 역순으로 풀고 어댑터 속성(Powered·Pairable·Discoverable·Alias)을 원래대로 돌린다(호출마다 800ms 제한).
- Report Map: ID 1 키보드 8바이트(수정키, 예약, 키 6개), ID 3 절대 마우스 5바이트(버튼, X 16bit, Y 16bit, 0..32767). Protocol Mode 가 boot 면 boot 키보드 특성으로 보내고, 절대 마우스 버튼 보고서는 보내지 못한다.
- 서비스·특성 경로, Report Map, Report ID, 장치 이름은 옛 판과 한 글자도 다르지 않다. 바꾸면 Windows 쪽 GATT 캐시 초기화·재페어링이 필요하다.
- `PI_HID_SIMULATE=1` 이면 `SimulatedTransport`(모든 보고서 수락, `reports_sent` 를 센다)로 BlueZ 없이 같은 실행 흐름을 돈다. 서비스는 BlueZ 때와 같이 앱 시작 때 켜진다.

## 11. 외부 프로토콜과 파일 형식

### 11.1 노트북 화면 TCP (`adapters/screen`, big-endian)

| 방향 | 바이트 | 의미 |
|---|---|---|
| Pi → 노트북 | `P` | 접속 직후 1회 |
| Pi → 노트북 | `F` | 프레임 한 장 요청 |
| Pi → 노트북 | `R` + u64 | 프레임 요청 + 노트북도 저장(기록 ID) |
| Pi → 노트북 | `X` | 커서 위치 질의 |
| 노트북 → Pi | `!4sQQI` + JPEG | magic, sequence, sender_ns, size. magic = `GSC1`(게임 창) / `DNON`(창 없이 바탕화면) / `NONE` / `FAIL`(본문 없음) |
| 노트북 → Pi | `!Bii` | 커서 응답(valid, x, y) |

- sequence 62번 비트(`kDesktopControlFlag`)를 본 뒤에만 `R`·`X` 를 보낸다(구버전 송신기의 스트림이 깨지지 않게). 63번 비트는 지우기만 한다.
- JPEG 최대 16 MiB. 알 수 없는 magic·크기면 연결을 끊는다.
- 커서 확인 대기열은 4개, 질의 응답 타임아웃 0.25초, 요청자 마감 + 0.05초까지 결과를 기다린다.

### 11.2 파일

| 경로 | 형식 | 쓰는 곳 |
|---|---|---|
| `~/.config/pi-packet/mapping.json` | `ScreenMapping` 필드 | decide → storage(원자적) |
| `~/.config/pi-packet/corner_records.json` | 보정 기록 배열 | decide → storage(원자적) |
| `~/.config/pi-packet/battle_inputs.json` | 전투 입력 설정(`battle_mode`·`color` 포함, `common/battle_color.hpp`) | decide → storage(원자적, 끝에 줄바꿈) |
| `~/.config/pi-packet/camera_profiles.json` | 색상 식별 모드의 패턴별 이동 시간 표(`decide/camera_profile.hpp`) | decide → storage(원자적) |
| `~/.config/pi-packet/sequence_buttons.json` | `[{"name","steps"}]`(`common::parse_sequence_buttons`, 이름이 휴대폰 배정의 열쇠라 새 저장은 같은 이름을 막는다) | ui → storage(원자적) |
| `~/.config/pi-packet/mobile_slots.json` | `{"slots": [이름×5]}`(`common::MobileSlots`, 빈 문자열 = 빈 칸). 없으면 버튼 목록 앞 5개 | ui(휴대폰 탭)·app(휴대폰 패널 `POST /slots`) → storage(원자적) |
| `~/.config/pi-packet/mobile.json` | 휴대폰 패널 설정(`app::MobileConfig`: token·bind·port·panel_url·webpush_key·ntfy_topic) | `mobile/setup.py`(앱은 읽기만) |
| `~/.config/pi-packet/webpush.sqlite3` | Web Push 키·구독한 휴대폰 | `mobile/web_push.py` |
| `~/.config/pi-packet/input_settings.json` | `{"priorities":{키:1~8}, "sequences":{키:시퀀스}}`(`common::InputSettings`) | decide → storage(원자적) |
| `pi/포만감.json` | 시퀀스 | storage 가 1초마다 mtime·크기 확인 → `ConfigLoaded`. 입력 설정 탭에서 저장하면 decide → storage(원자적) |
| `pi/reconnect.json` | `common::ReconnectSettings`(enabled·interval·sequence_1/2·command·photo/login_delay_seconds) | decide → storage(원자적) |
| `pi/logs/application.log` | `HH:MM:SS 문구` 텍스트 | storage(`LogLine`) |
| `pi/logs/packet_snapshots/packets_<시각>.jsonl` | `gersang.record/1`(메시지 하나에 한 줄: 방향·opcode·kind·`raw_hex`·`decoded`) 최대 100줄, 이동 메시지 제외 | capture(원자적) |
| `pi/logs/battle_diagnostics/<전투>/` | `trace.jsonl` + JPEG(최대 240장) | storage(`TraceEvent`) |
| `pi/logs/video_rx/rejection_<ID>/` | `frames.jsonl`(sha256) + `<sequence>_<sender_ns>.jpg` | storage(`FrameReceived.recording`) |
| `pi/logs/14/reason.png` | PNG | storage(거절 사진) |
| `pi/logs/reconnect/<시각>.jpg` | JPEG | storage(재접속 로그인 화면 사진) |
| `pi/logs/전투집계_YY.MM.DD.log` | 접속 한 번에 한 줄 | storage(`HuntingSessionEnded`) |

설정 파일은 Python 판과 같은 형식이라 서로의 파일을 읽는다. 저장할 때 키는 이름순이다(§15). 읽기에 실패해도 앱은 기본값으로 뜨고 로그를 남긴다.

## 12. 환경 변수

| 이름 | 기본값 | 의미 |
|---|---|---|
| `PI_HID_CPU` | 허용된 CPU 중 최대 번호 | HID 실행 스레드 CPU. 다른 스레드에서는 이 CPU 를 뺀다 |
| `PI_HID_ADAPTER` | `hci0` | BlueZ 어댑터 |
| `PI_HID_SIMULATE` | (끔) | `1` 이면 BlueZ 대신 모의 전송 |
| `PI_APP_ROOT` | 빌드한 소스 디렉터리(`PI_APP_ROOT_DEFAULT`) | `gersang_lookup.json`·`포만감.json`·`reconnect.json`·`logs/` 의 기준. 시퀀스 편집기와 재접속 설정 상대 경로의 기준 |
| `PI_UI_GL` | (자동: desktop GL 3.0 → GLES 3.0) | `desktop` 또는 `gles` 로 고정 |
| `OPENBLAS_NUM_THREADS` | `start_pi.sh` 가 `1` | OpenBLAS 스레드가 HID CPU 를 쓰지 않게 |
| `HOME` | — | 설정 디렉터리 `~/.config/pi-packet`(없으면 `./.config/pi-packet`) |

옛 `PI_HID_BINARY`, `PI_DECISION_LIBRARY`, `PI_HID_TEST_BINARY` 는 없어졌다(HID 와 계산이 같은 실행 파일 안에 있다).

## 13. 빌드·테스트·골든 데이터

```sh
# 설정. start_pi.sh 가 만든 build/ 는 테스트가 꺼져 있으니 켠다(build/ 를 새로 만들 때만 -G Ninja 를 붙인다).
cmake -S . -B build -DPI_BUILD_TESTS=ON
# 빌드: 병렬도를 꼭 지정한다(RAM 7GB 개발 PC 는 -j6 이하, Pi 는 2).
cmake --build build -j6
ctest --test-dir build -j4 --output-on-failure
# 계층 규칙만
cmake -DSOURCE_DIR=. -P tools/check_layers.cmake
```

- 테스트 의존성: `catch2`(Catch2 v3). `PI_BUILD_UI=OFF` 면 UI 테스트와 `--sequence-builder` 가 빠진다.
- 테스트는 계층마다 실행 파일 하나다(`test_bus`, `test_common`, `test_interpret`, `test_state`, `test_decide`, `test_adapters`, `test_ui`, `test_app`) + `architecture_layers`. 이름은 영어 문장이다.
- 계층 테스트는 버스로 한다: `Bus` 를 만들고 그 계층만 붙여 입력 메시지를 `publish` → `bus.dispatch()` → `bus::Recorder<출력>` 으로 확인한다. 다른 계층은 붙이지 않는다. 시간은 `Tick` 으로 넣고 실제로 기다리지 않는다. 난수는 `decide::Random` 을 주입한다(`tests/decide/engine_fixture.hpp`).
- `tests/app` 은 운영과 같은 `App` 조립에 임시 디렉터리·모의 HID(`PI_HID_SIMULATE` 와 같은 `HidOptions.simulate`)·임의 포트(`ScreenOptions.port=0`)·`file:` 캡처를 넣은 통합 테스트다.
- 데이터 파일은 `PI_TEST_DATA`(`tests/data`) 매크로 경로로 읽는다.
- 표시 문구를 한국어 리터럴로 비교하는 테스트가 있다. 문구를 바꾸면 테스트도 고친다.

골든 데이터: `legacy/` 의 Python 판을 실제로 돌려 기대값을 만들고 C++ 결과와 비교한다. `legacy/` 는 실행 경로에서 빠졌고 이 용도로만 남긴다. 필요: `python3`, `python3-opencv`, `python3-numpy`. `legacy/pi_app/world.py` 가 `baegg.pi` 패키지 이름으로 import 하므로 별칭을 만든다.

```sh
mkdir -p /tmp/shim/baegg && touch /tmp/shim/baegg/__init__.py && ln -sfn "$PWD/legacy" /tmp/shim/baegg/pi
python3 tests/golden/packet_decode.py                                  # → tests/data/packet/
(cd legacy && PYTHONPATH=/tmp/shim python3 ../tests/golden/sequence.py)        # → tests/data/sequence/
(cd legacy && PYTHONPATH=/tmp/shim:. python3 ../tests/golden/state.py)         # → tests/data/state/
(cd legacy && PYTHONPATH=/tmp/shim python3 ../tests/golden/vision.py)          # → tests/data/vision/
(cd legacy && PYTHONPATH=/tmp/shim python3 ../tests/golden/decide.py)          # → tests/data/decide/
(cd legacy && PYTHONPATH=/tmp/shim:. python3 ../tests/golden/ui_battle_inputs.py)  # 문구 확인(테스트에 리터럴로 적음)
```

스크립트마다 seed·개수 인자가 있다(파일 머리 주석). 데이터는 작게(수 MB 이하) 둔다. `packet_decode.py` 는 `TZ=KST-9` 로 시각 문자열을 고정한다. `tests/data/packet/capture.pcapng` 는 인터페이스별 링크 형식이 달라 libpcap 으로 열 수 없어, `file:` 캡처 테스트는 jsonl 로 pcap 을 다시 만든다.

오프라인 해석: `build/decode_pcap <capture.pcapng> [--server IPv4] [--lookup gersang_lookup.json] [--live]` 이 레코드 JSONL 을 출력한다.

기여 규칙:
- 주석은 한국어. 클래스·함수·상수·전역 변수 위에 두 줄 이상: 첫 줄 "무엇", 둘째 줄 "왜". 수치·단위·좌표계는 셋째 줄부터. 테스트 함수는 이름이 설명하므로 생략하거나 한 줄.
- C++20, 네임스페이스 `pi::<계층>`, 헤더는 `#pragma once`.
- Python 과 같은 결과가 필요한 반올림은 짝수 반올림(`std::nearbyint`, `decide/pyfmt.hpp`). Python 의 `//`·`%` 음수 처리에 주의한다.

## 14. 확장 가이드

| 하고 싶은 일 | 고칠 곳 |
|---|---|
| 새 패킷 해석 | `interpret/packet/decode.cpp` 에 opcode 분기를 더한다(확인 전이면 kind 에 `_candidate`). 무시 opcode(`is_ignored_opcode`)를 확인한다. 상태 계층이 써야 하면 `messages/packet.hpp` 에 struct 를 더해 `Decoded` variant 에 넣고 `typed_event.cpp` 에서 채운다. 골든: `tests/golden/packet_decode.py` |
| 새 캐릭터 상태 | `state/character_state.*`(`apply`, `phase`), 필요하면 `msg::StateSnapshot` 필드와 `make_snapshot`, 표시 단계는 `decide/status_view.*`, FPS 는 `decide/video_policy.cpp` |
| 새 메시지 | `messages/<영역>.hpp` 에 값 struct(주석: 무엇·왜, 단위)를 더한다. 보내는 계층은 `publish`, 받는 계층은 버스 연결 클래스 생성자에서 `subscribe`. UI 가 받으면 `ui/inbox.*` 의 `InboxItem` 과 구독에 더한다. §5 표를 고친다 |
| 새 UI 명령 | `messages/ui.hpp`(request_id 포함) → `ui/model.*`·`ui/views.cpp` → 처리 계층에서 `reply` 로 `CommandReply` |
| 새 필드 자동 정책 | `decide/hunter.cpp` 의 우선순위 사이에 넣거나 별도 부품을 두고 `DecisionEngine::advance` 에서 부른다. 한 틱에 한 건만 제출한다 |
| 패킷으로 시퀀스 실행 | 상태 계층 사건으로 판단 계층이 조건을 보고, `common/input_settings` 에 `InputKind` 를 더해 `DecisionEngine::request_input` 으로 제출한다. 거절 14 처리(`advance_rejection_workflow`: 커서 이동·공지 입력)가 그 예다 |
| 새 입력 명령 | `common/sequence.*`(`StepKind`, `validate_sequence`)와 `adapters/hid/hid_worker.cpp`(`execute`), UI 편집기(`ui/sequence_editor_model.*`, `kSequenceCommands`). 골든 `tests/golden/sequence.py` |
| 새 화면 판독 | 순수 함수는 `interpret/vision/`, 결과 필드는 `msg::FrameReading`, 판독 종류는 `msg::ReadingMode` + `video_policy.cpp` |
| 송신기에 새 요청 | `adapters/screen/screen_adapter.*` 의 요청 바이트와 응답 형식. 지원 플래그로 구버전 송신기를 보호하고 노트북 `send_gersang.py` 도 함께 고친다 |
| 새 설정 파일 | `msg::ConfigName` 과 `storage_detail::config_file_name`, 받는 계층의 `ConfigLoaded` 처리. 저장은 `SaveConfig`(원자적). 읽기 실패에도 기본값으로 뜨게 한다 |
| 새 외부 경계 | `src/adapters/<이름>/` + `CMakeLists.txt` 의 `pi_layer`·`PI_ADAPTERS`, `App` 생성·`stop()` 순서, `check_layers.cmake` 규칙(adapter 는 자동) |

입력을 추가할 때 지킬 것:
1. 새 입력 종류는 `common::InputKind`·`kInputKinds`(설정 키·이름·기본 우선순위·시퀀스 출처, `common/input_settings.hpp`)와 `decision_engine.cpp` 의 `owner_of` 에 더하고, `request_input` 으로 제출한다(우선순위 비교는 §8.5). 코드에 시퀀스를 박지 말고 출처가 `Settings` 면 `default_input_steps` 에 기본값을 둔다. 결과를 거두는 곳(`advance`·`on_sequence_finished`)과 `UiView.input_running` 도 확인한다.
2. `rejection_paused_`, `corner_.active()`, 전투 중 여부, `closing_` 을 존중한다.
3. `stop_inputs` 가 새 입력도 멈추게 한다(`CancelSequence` 는 취소할 제출 id 를 지정한다. `stop_inputs` 는 `cancel_all_inputs` 로 실행 중 입력과 대기 칸을 모두 취소한다).
4. 결과(`SequenceStatus`)를 상태마다 처리한다: `Busy` / `Cancelled` / `CursorUnconfirmed` / `Failed`.

## 15. Python 판과 알려진 차이

| 항목 | 차이 |
|---|---|
| 프로세스 | Python Tk 앱 + `pi_hid` 프로세스(stdin/stdout JSON IPC) → 실행 파일 하나. IPC·프로세스 재시작·늦은 응답 거르기가 없다 |
| 캡처 | tshark → libpcap. wireshark 그룹 대신 실행 파일 `setcap` |
| 패킷 해석 위치 | 별도 해석 스레드 + 큐 4096(역압) → 엔진 스레드에서 바로 해석. 역압은 `PacketsInterpreted` 확인으로 같은 상한 4096 을 지킨다(§7.1). 확인이 256개 단위라 캡처가 실제보다 최대 255개 일찍 멈출 수 있다 |
| 주기 | poll 12/25/100ms → Tick 10ms 하나 |
| JSON 키 순서 | 설정 파일·진단 기록·결과 로그의 객체 키가 이름순이다(nlohmann 기본). 값은 같다 |
| `SequenceResult.seed` | 지터가 없으면 Python 은 null, C++ 는 0 |
| 판독 끝 시각 | `ready_at`·`analyzed_wall_ns` 를 마지막 Tick 으로 채워 최대 10ms 이르고, 수신 시각보다 작을 수도 있다 |
| HID 중지 | Python 은 `wait(3)` 뒤 예외 → 시간 제한 없이 기다리고 앱 전체 30초 감시만 있다 |
| 4011 빈 말하기 본문 | Python 은 IndexError 로 캡처가 멈췄다 → 길이 검사로 해석 오류 레코드 |
| 거절 14 후처리 | 판독 스레드에서 무기한 대기 → 저장 adapter 의 전용 스레드, 60초 뒤 강제 종료 |
| 설정 저장 | `mapping.json`·`corner_records.json` 덮어쓰기 → 모두 임시 파일 → rename |
| 시퀀스 검증 | Python `validate_sequence` 와 C++ `parse_steps` 두 벌 → `common::validate_sequence` 한 벌 |
| 오프라인 해석기 | 서버 IP 하드코딩·seq 감김 미처리 → `decode_pcap` 은 실시간과 같은 `MonitorDecoder` 를 쓰고 `--server` 를 받는다 |
| 세대 | 객체 identity·generation → `capture_epoch`·`policy_id`·`connection`·제출 id(§6) |
| UI | Tk → Dear ImGui + SDL2. 문구·탭 구성은 같게 옮긴 뒤, `노트북 화면` 탭·수신 화면 창·영상 모드 선택·`한 장 요청`·서버 IPv4 칸을 없애고 `입력 설정`·`재접속` 탭을 더했다 |

## 16. 남은 결정과 위험

현장 확인이 필요한 것:
- 실제 Pi 에서 확인하지 못한 것: BlueZ 등록·페어링과 Windows 입력, libpcap 실시간 캡처, Pi GPU 의 GL/GLES 선택, 10ms Tick 의 CPU 부담, `--parallel 2` 빌드 시간. Python 판과 같은 시간에 두 경로를 켜서 레코드를 비교하는 검증(옛 계획의 단계 4)은 하지 않았다.
- 실제 플레이의 재생 비교: 판단 계층은 Python 판 골든(무작위 입력)으로 비교했다. 실제 게임 기록을 재생해 제출 시퀀스·시각을 비교하는 도구(replay)는 없다.
- Pi 에서 프레임 한 장 판독 시간을 재 두지 않았다.

코드에 남은 위험(Python 판에서 넘어온 것 중 아직 유효한 것 포함):

| 위치 | 내용 |
|---|---|
| `bus` | 큐 자체에는 상한이 없다. 캡처 패킷은 역압으로 4096 개에 묶이지만(§7.1), 다른 생산자가 엔진보다 빠르게 보내는 버그가 생기면 막는 장치가 없다 |
| `decide/hunter.cpp` | HID `busy` 를 실패로 보고 사냥을 끈다 |
| `decide/geometry.cpp` `lead_cursor` | 대상이 이미 경계 밖이면 비율이 음수가 되어 커서가 반대쪽으로 밀릴 수 있다 |
| `adapters/storage/trace_writer.cpp` | 디스크 오류가 한 번 나면 기록을 영구히 멈춘다 |
| `adapters/screen` | 거절 사진 요청이 걸려 있는 동안 일반 프레임 요청이 멈춘다(노트북이 끊겨 있으면 계속) |
| `adapters/hid/bluez_transport.cpp` | 모든 페어링 요청을 자동 수락한다. bluetoothd 가 재시작되면 등록이 사라지고 5초 간격 재등록으로만 복구된다(그사이 입력은 거부된다). boot 모드에서는 마우스 버튼 보고서를 보낼 수 없다 |
| `adapters/hid` `stop` | BlueZ 해제가 D-Bus 에서 멈추면 30초 감시의 `_Exit(1)` 로만 끝난다(정리 미완료) |
| `app/main.cpp` | main 전에 생긴 라이브러리 스레드는 HID CPU 예약을 물려받지 않는다(`OPENBLAS_NUM_THREADS=1` 로 막는다) |
| `capture` | 파일 권한(capability)은 다시 빌드할 때마다 사라진다(`start_pi.sh` 가 다시 준다) |

결정 기록:
- UI 를 C++(ImGui + SDL2)로 옮겨 Python 이 실행 경로에서 완전히 빠졌다. 노트북 송신기(`send_gersang.py`, `compare_frames.py`)는 Python 그대로다.
- HID Report Map, 장치 이름, 서비스 경로, 설정·로그 파일 형식은 바꾸지 않는다.
- 전환과 기능 변경을 섞지 않았다. Python 에서 버그로 보이는 동작도 같게 옮겼고(크래시만 막음), 고치는 것은 이후 일이다.

## 17. 용어

| 용어 | 뜻 |
|---|---|
| S2C / C2S | 서버→클라이언트 / 클라이언트→서버 |
| 본캐 | 내가 조작하는 캐릭터(`player`) |
| 세션 | TCP 연결 단위 식별자. 재접속하면 바뀐다 |
| capture_epoch | 상태 계층의 캡처 세대. 늦은 결과를 버리는 데 쓴다 |
| 엔진 스레드 | Tick 을 만들고 모든 handler 를 실행하는 스레드 |
| 스냅숏 | 상태 계층이 내는 불변 `StateSnapshot` |
| 시퀀스 | HID 입력 단계 목록(JSON) |
| 지터 | 대기를 무작위로 약간 늘리는 것 |
| ROI | 화면에서 판독하는 영역 |
| lead_px | 조준점을 적 부대 중앙에서 내 쪽으로 당기는 거리(데스크톱 px) |
| 퇴각 | 전투 중 Esc 메뉴로 나가는 절차 |
| 거절 14 | 서버가 보내는 전투 거절 코드 14. 모든 자동 입력을 멈춘다 |
| 골든 데이터 | Python 판으로 만든 기대값(`tests/data`) |
