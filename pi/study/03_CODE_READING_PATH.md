# 03. 코드 읽기 경로 — 어떤 파일을 어떤 순서로

> 원칙: **데이터가 흐르는 순서대로** 읽는다. 기반(버스·메시지) → 조립(app) → 입력 쪽(패킷·상태) → 판단 → 출력(HID) → 화면 입력(영상) → 저장 → UI → 테스트.
> 모든 소스 파일 맨 위에 `[파일 개요]` 블록이 있다. **파일을 열면 개요 블록부터 읽고, 그다음 `.hpp` 의 선언 블록 주석, 마지막에 `.cpp` 구현** 순서로 본다.
>
> 주석 태그 읽는 법:
> - `(앱으로서 설명)` — 이 코드가 거상 자동화에서 맡는 역할. **1회차에는 이것만 따라 읽어도 된다.**
> - `(개발지식을 위한 설명)` — 설계 이유, 패턴, 동시성, 프로토콜, 알고리즘. 2회차.
> - `(언어/문법 설명)` — C++ 문법·표준 라이브러리. 필요할 때 / 3회차.
>
> 각 단계 끝의 체크리스트는 "이 질문에 코드를 보며 답할 수 있으면 다음으로" 라는 뜻이다.
> 편집기에서 태그만 모아 보려면: `grep -rn "(앱으로서 설명)" src/decide/hunter.cpp`

---

## 단계 1. 기반 — 버스와 메시지 (반나절)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/bus/bus.hpp` → `bus.cpp` | `subscribe` / `publish` / `dispatch` / `wait`. 왜 handler 는 엔진 스레드에서만 도는가 |
| 2 | `src/messages/common.hpp` → `clock.hpp` | 메시지 규칙(불변 값 struct, `Bytes`, wall vs mono 시각), `Tick`·`Shutdown` |
| 3 | `src/messages/packet.hpp` → `state.hpp` → `frame.hpp` → `hid.hpp` → `storage.hpp` → `ui.hpp` | 데이터 흐름 순서. 각 struct 의 "보내는 곳 → 받는 곳" ([ARCHITECTURE.md §5](../ARCHITECTURE.md) 표와 함께) |

핵심 개념: 발행/구독, 단일 엔진 스레드라 계층 안에 락이 없음(`bus.cpp` `dispatch`), 템플릿 + `type_index` 로 타입 지우기(`bus.hpp` `subscribe`), `std::variant` 합 타입(`messages/packet.hpp` `Decoded`), 역압의 누적 확인(`messages/packet.hpp` `PacketsInterpreted`), 세대 번호(`messages/frame.hpp` `policy_id`), 불변 스냅숏(`messages/state.hpp` `StateSnapshot`).

- [ ] publish 는 어느 스레드에서나 불러도 되는데 handler 는 왜 엔진 스레드에서만 실행되나? 그 덕분에 무엇이 필요 없어지나?
- [ ] `dispatch` 가 락을 쥔 채 handler 를 부르면 어떤 문제가 생기나?
- [ ] 계층이 시계를 직접 읽지 않고 `Tick` 으로 시간을 받는 이유는? `*_wall` 과 `*_mono` 의 차이는?
- [ ] `CapturedPacket → PacketEvent → StateChanged → SubmitSequence → SequenceFinished` 각각을 누가 보내고 누가 받나?

## 단계 2. 조립과 생명주기 — app (반나절)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/app/main.cpp` | 기동 순서: HID CPU 예약 → 옵션 → 시그널 감시(self-pipe) → App → UI → start → UI 루프 |
| 2 | `src/app/app.hpp` → `app.cpp` | 생성자의 조립 순서(=같은 메시지 handler 호출 순서), 엔진 루프(10ms Tick + dispatch), `stop()` 의 종료 순서 |
| 3 | `src/app/app_options.*` | 환경 변수 → 옵션 |

- [ ] `App` 생성자가 부품을 만드는 순서와, 그 순서가 왜 의미가 있는지 말할 수 있다.
- [ ] `App::stop` 이 캡처 → HID → 화면 → 판독 → 저장 순으로 멈추는 이유(키 해제, 로그를 끝까지 쓰기)는?
- [ ] 시그널 handler 안에서 바로 `bus.publish` 하지 않고 파이프를 거치는 이유는?
- [ ] UI(`Application`)를 `App::start()` 보다 먼저 만들어야 하는 이유는? (힌트: subscribe 규칙)

## 단계 3. 패킷 입력 — capture → interpret/packet (1~2일, 가장 길다)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/adapters/capture/frame_parse.*` | 이더넷/SLL → IPv4 → TCP 헤더 벗기기, big-endian 읽기 |
| 2 | `src/adapters/capture/capture_adapter.*` | 캡처 스레드, BPF 필터, 해석된 `PacketEvent` 중 이동 메시지를 뺀 최근 100개 보관(`kRecentLimit`, 현재 패킷저장), **역압(4096, condition_variable)**, `file:` 재생 |
| 3 | `src/interpret/packet/packet_interpreter.*` | 버스 입구. 캡처 세대, 256개마다 `PacketsInterpreted`, 해석 예외 시 캡처 정지 |
| 4 | `src/interpret/packet/monitor_decoder.*` | `feed → push(재조립) → drain(길이 헤더로 자르기)`, seq 32비트 감김 펼치기, live 모드 SYN |
| 5 | `src/interpret/packet/bytes.hpp` | 바이트 읽기 도구(`span`, 파이썬 슬라이스 흉내) |
| 6 | `src/interpret/packet/decode.hpp` → `decode.cpp` | **파일 맨 끝 `decode()` 부터 위로** 읽는다. C2S XOR 마스크, S2C opcode 분기(`[핵심]` 표시된 가지 위주), ULEB128 |
| 7 | `src/interpret/packet/evidence.*` | 여러 메시지를 엮는 교차 확인: 거절 14 의 3단계 판정, 본캐 ID, LRU |
| 8 | `src/interpret/packet/typed_event.*` | kind 문자열 → 타입 있는 사건(variant) 변환표 |
| 9 | `cp949.*`, `game_lookup.*`, `pcapng.*` | 보조(한글 인코딩, 이름표, 파일 형식) |

실습: `build/decode_pcap tests/data/packet/capture.pcapng --lookup gersang_lookup.json | head -5` 출력의 `opcode`·`decoded.kind` 를 `decode.cpp` 에서 찾아본다.

- [ ] TCP 를 왜 재조립해야 하나? 게임 메시지 경계는 무엇으로 정하나?
- [ ] live 모드에서 SYN 을 못 본 연결을 해석하지 않는 이유는? (= 이미 접속 중이면 재접속해야 하는 이유)
- [ ] seq 펼치기는 4GB 감김을 어떻게 처리하나?
- [ ] `DecodeError` 와 다른 예외는 각각 어떻게 처리되고, 캡처는 언제 멈추나?
- [ ] 전투 거절 14 를 확정하는 세 조건(시간 창, seq 연속성)은?
- [ ] `PacketEvent.decoded` 와 `fields` 는 각각 누가 무엇에 쓰나?
- [ ] 역압 확인을 차이값이 아니라 누적값으로 보내는 이유는? 4096 과 256 의 관계는?

## 단계 4. 게임 상태 — state (1일)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/state/constants.hpp` | 시간 상수(교전 신호 11초, 대기 2초 등) |
| 2 | `src/state/world.hpp` → `world.cpp` | `GameState::apply`(사건 variant 하나씩 적용), `position`(이동 판정), `EntityTable` |
| 3 | `src/state/character_state.hpp` → `.cpp` | `phase()` 우선순위, 전투 주기(`battle_number`, `finish_battle`) |
| 4 | `src/state/state_model.hpp` → `.cpp` | 버스 연결. 사건을 먼저 보내고 `StateChanged` 를 마지막에, `CaptureEndPending` 으로 두 번 미루기 |

- [ ] `BattleEnded` 가 같은 입력의 `StateChanged` 보다 먼저 버스에 나가는 이유는?
- [ ] `CaptureEnded` 를 바로 반영하지 않고 두 번 미루는 이유는?
- [ ] `EntityTable` 이 vector 와 unordered_map 을 함께 쓰는 이유는?
- [ ] `phase()` 에서 사망 판정이 Battle 보다 먼저 오는 이유는?
- [ ] `optional<bool> combat` 에서 `combat != true` 는 언제 참인가?
- [ ] "처음 보인 것·같은 좌표 재수신은 이동이 아니다" 규칙은 어디에 있고 왜 필요한가?

## 단계 5. 판단 — decide (2일, 앱의 두뇌)

### 5-A. 뼈대
| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/decide/errors.hpp` | `DecisionError`(문구가 그대로 사용자에게 보임) |
| 2 | `src/decide/input_port.hpp` | `InputPort`/`EnginePort` — 부품이 버스를 모르고 입력을 내는 통로(의존성 역전) |
| 3 | `src/decide/random.hpp` | 난수 인터페이스(테스트에서 고정값 주입) |
| 4 | `src/decide/input_arbiter.*` | 입력 소유권: `active`(실행 중 입력)·`pending`(선점 대기 한 칸)·`manual` 칸, `admit`(우선순위 비교), `check_run` 거부 조건. 우선순위 표는 `src/common/input_settings.hpp` |
| 5 | `src/decide/decision_engine.hpp` → `.cpp` | 생성자(구독 목록) → `on_tick` → `advance` → `advance_video` → `update_battle_camera`. `request_input`/`cancel_input`/`cancel_all_inputs`(우선순위 선점), `Deferred`/`flush_deferred`, `handle_rejected`(거절 14), `advance_reconnect`(주기적 재접속), `reply()` |

### 5-B. 필드 사냥과 보정
| 순서 | 파일 | 볼 것 |
|---|---|---|
| 6 | `src/decide/targeting.*` | `exclusion_reason`(우클릭 후보 제외 규칙), `nearest_index` |
| 7 | `src/decide/hunter.*` | 파일 머리의 `[A]~[M]` 우선순위 흐름. 결과 거두기 → 초상화 확인(`[G']`, `darkened_portraits`) → 정체 복구 → 포만감 → A/F → 우클릭 |
| 8 | `src/decide/screen_mapping.*` | `solve`(가우스-조르당), `fit`(정규방정식 최소제곱), `project`, `click_target` |
| 9 | `src/decide/corner_calibration.*` | 보정 기록 절차, `apply` 의 `sx=-720/u`, `sy=-540/v`, 중앙값 25% 이상치 거부 |
| 10 | `src/decide/pyfmt.*` | Python 과 같은 반올림(은행원 반올림, Neumaier 합) |

### 5-C. 전투·화면 요청·표시
| 순서 | 파일 | 볼 것 |
|---|---|---|
| 11 | `src/decide/battle_inputs.*` | 전투 입력 설정과 검증 |
| 12 | `src/decide/geometry.*` | 좌표계 변환, `lead_cursor` |
| 13 | `src/decide/battle_camera.hpp` → `.cpp` | `next_sequence` 1)~8) 단계 → `plan_view_move` · `opening_sequence` · `observe` · `measure_movement` → `next_retreat`, `retreat_trigger`(16초/6초), `remaining_attack_steps` |
| 14 | `src/decide/status_view.*` | 화면 단계(`DisplayStage`), 객체 목록 판정 열 |
| 15 | `src/decide/video_policy.*` | 상황별 FPS·판독 모드, 바뀔 때만 `policy_id` 올리기 |
| 16 | `src/decide/trace_recorder.*` | 전투 진단 기록 |

- [ ] Hunter 가 한 틱에 최대 한 건만 내는 이유는? HID 가 busy 를 돌려주면 어떻게 되나?
- [ ] 수동 시퀀스와 전투 입력이 같은 `manual` 칸을 쓰는데, 사냥이 이 둘과 동시에 실행되지 않는 이유는?
- [ ] `BattleRejected` 를 즉시 처리하지 않고 `deferred_` 에 쌓는 이유는?
- [ ] `SequenceFinished` 의 id 로 Arbiter·Hunter·BattleCamera 중 주인을 어떻게 가려내나?
- [ ] 좌표 보정에서 (-720,-540) 은 어디서 나온 값이고, 왜 기록이 3개 이상 필요한가? 평균 대신 중앙값을 쓰는 이유는?
- [ ] `py_round_int` 가 `std::round` 대신 `nearbyint` 를 쓰는 이유는? `round(2.5)` 의 결과는?
- [ ] BattleCamera 가 입력 뒤 "그 입력이 끝난 다음에 요청된 프레임" 만 보는 이유(`after`)는?
- [ ] 공격이 중간에 실패했을 때 처음부터 다시 보내지 않는 이유는?
- [ ] VideoPolicy 가 조건이 같으면 `policy_id` 를 올리지 않는 이유는?
- [ ] `DecisionEngine` 멤버 선언 순서에서 `port_` 가 `hunter_` 보다 앞이어야 하는 이유는?

## 단계 6. 출력 — adapters/hid (1일)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/adapters/hid/transport.hpp` | 키보드 8바이트·절대 마우스 5바이트 보고서, 전송 인터페이스(모의/BlueZ) |
| 2 | `src/adapters/hid/hid_adapter.hpp` → `.cpp` | 버스 연결, 스레드 3종, `reserve_input_cpu`, 제출마다 결과 정확히 한 번(`finished`) |
| 3 | `src/adapters/hid/hid_worker.hpp` → `.cpp` | `submit`(busy), `execute`, 취소 가능한 `wait`(`wait_until`), `confirm_cursor`, 끝의 `release()` |
| 4 | `src/adapters/hid/bluez_transport.cpp` | **가장 어렵다. 마지막에.** GATT 객체 등록(`thread_main`), `report_map()`, 비동기 `call` |

- [ ] `reserve_input_cpu` 를 스레드 만들기 전에 불러야 하는 이유는? `OPENBLAS_NUM_THREADS=1` 은 왜 필요한가?
- [ ] 실행 중 들어온 `SubmitSequence` 를 쌓지 않고 busy 로 돌려주는 이유는?
- [ ] `sleep_for` 대신 `condition_variable::wait_until` 을 쓰면 무엇이 달라지나?
- [ ] 픽셀 (1919, 1079)는 절대좌표 몇이 되나? Report Map 의 어디와 맞물리나?
- [ ] catch 블록에서 `Cancelled` 를 `std::exception` 보다 먼저 둬야 하는 이유는?
- [ ] `RegisterApplication` 을 동기 호출하면 왜 교착될 수 있나?

## 단계 7. 화면 입력 — adapters/screen → interpret/vision (1~2일)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/adapters/screen/screen_adapter.hpp` | 와이어 형식(`P`/`F`/`R`/`X`, 24바이트 헤더, 62번 비트) |
| 2 | `src/adapters/screen/screen_adapter.cpp` | `serve`, `poll` 타임아웃, `read_exact`, 커서 확인과 마감 스레드, `atomic::exchange` 로 한 번만 보내기 |
| 3 | `src/interpret/vision/frame_interpreter.hpp` → `.cpp` | 판독 스레드, 대기 슬롯 하나(최신으로 교체), 두 프레임 연속 확인, 세대 번호 |
| 4 | `src/interpret/vision/frame_analysis.*` | 모드별 판독 분기(`classify_battle_frame`), 퇴각 창 |
| 5 | `src/interpret/vision/minimap.*` | 흰 시야 사각형, 진입 배치, 부대 점 묶기 |
| 6 | `src/interpret/vision/battle_scene.*` | 체력바 |
| 7 | `numpy_like.hpp` | Python numpy 흉내 도구 |

함께 읽기: [BATTLE_VISION.md](../BATTLE_VISION.md).

- [ ] 화면 프로토콜 헤더 각 필드의 위치·뜻, 62번 비트의 역할은?
- [ ] 소켓 스레드와 마감 스레드가 같은 커서 결과를 두 번 보내지 않게 막는 장치는?
- [ ] FrameInterpreter 가 큐 대신 슬롯 하나를 쓰는 이유와, `analyzed=false` 프레임은 언제 생기나?
- [ ] 배치 확정에 두 프레임 확인이 필요한 이유는?
- [ ] 빨강을 HSV 의 두 범위로 나눠 잡는 이유는?

## 단계 8. 저장 — adapters/storage (반나절)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/adapters/storage/file_util.*` | 원자적 저장(임시 파일 → fsync → rename), SHA-256 |
| 2 | `src/adapters/storage/trace_writer.*` | 큐가 차면 버리는 진단 기록(캡처의 역압과 대비) |
| 3 | `src/adapters/storage/storage_adapter.*` | 설정 읽기/쓰기, `application.log`, 포만감.json 감시, 거절 14 후처리(`kill(-pid)`, `waitpid`) |

- [ ] 원자적 저장에서 rename 전에 fsync 를 빼면 어떤 문제가 생기나?
- [ ] 진단 기록은 버리고 패킷은 기다리는(역압) 이유는?
- [ ] `kill(-pid)` 와 마지막 `waitpid` 가 각각 막는 문제는?

## 단계 9. 화면 — ui (1일)

| 순서 | 파일 | 볼 것 |
|---|---|---|
| 1 | `src/ui/application.hpp` → `.cpp` | 렌더 루프(`run_windowed`: 대기 → apply_inbox → NewFrame → draw → Render → Swap), SDL·GL·ImGui, PImpl |
| 2 | `src/ui/inbox.*` | 엔진 스레드 → 렌더 스레드 우편함(mutex + swap, 상한 5000) |
| 3 | `src/ui/model.hpp` → `.cpp` | `UiModel`: `send`, `request_id` ↔ `CommandReply` 짝짓기, `ConfigSaved` 뒤 반영 |
| 4 | `src/ui/views.cpp` | 탭별 위젯(`draw_main_window`, `draw_calibration_tab`, …) |
| 5 | `src/ui/sequence_editor_model.*`, `battle_inputs_check.*`, `text.*` | 편집기·검사·문구 |

- [ ] 버스 handler 가 `UiModel` 을 직접 바꾸면 안 되는 이유는? Inbox 는 그 문제를 어떻게 푸나?
- [ ] "캡처 시작" 버튼 → 실패 오류 창까지 메시지가 어떤 경로로 움직이나?
- [ ] ImGui 의 `"##id"` 와 `"문구###id"` 의 차이, `PushID` 가 필요한 이유는?
- [ ] 헤더에서 `~Application()` 을 선언만 하고 `.cpp` 에서 `= default` 로 정의한 이유는?

## 단계 10. 공용 함수 — common (반나절)

| 파일 | 볼 것 |
|---|---|
| `src/common/sequence.hpp` → `.cpp` | `validate_sequence`: JSON → `CompiledStep`, 버튼 번호 ↔ HID 비트 변환, `ko_2set` 두벌식 |
| `src/common/input_settings.*`, `reconnect_settings.*` | UI 와 판단 계층이 함께 쓰는 설정의 목록·기본값·검사(`InputSettings::from_json`, `ReconnectSettings::validate`) |
| `screen_geometry.hpp`, `game_types.hpp`, `py_json.hpp` | 두 계층이 함께 쓰는 상수 |

- [ ] `validate_sequence` 가 첫 입력 전에 전체를 검사하는 이유는? 판단 계층과 HID 가 같은 함수를 쓰는 이유는?
- [ ] 시퀀스의 버튼 번호(1=오른쪽)와 HID 비트(1=왼쪽)는 어디서 한 번만 바뀌나?

## 단계 11. 테스트 — tests (1일)

| 순서 | 파일 | 기법 |
|---|---|---|
| 1 | `tests/bus/test_bus.cpp` | 가장 작은 버스 테스트(기본 모양) |
| 2 | `tests/state/fixture.hpp`, `test_state.cpp` | 시간 주입, 지정 초기화, 버스 + 한 계층 + Recorder |
| 3 | `tests/interpret/packet/test_packet_interpreter.cpp` | 손으로 TCP 흉내(`Link`), 거절 14 테스트 |
| 4 | `tests/decide/engine_fixture.hpp`, `helpers.hpp` | `EngineFixture`(tick/finish), `FixedRandom`·`FakePort` 주입 |
| 5 | `tests/*/test_golden*.cpp`, `tests/interpret/packet/helpers.hpp` | Python 골든 데이터와 JSON 차분 비교 |
| 6 | `tests/adapters/*` | pcap 바이트 조립, 포트 0 루프백 송신기, promise/future 로 실패 주입 |
| 7 | `tests/ui/test_ui_model.cpp` | 창 없이 UI 로직 시험 |
| 8 | `tests/app/test_app.cpp` | 운영과 같은 조립의 끝-끝 통합 테스트(FIFO 실시간 캡처, 가짜 송신기 `Sender`, 스레드 안전 `Probe`) |

- [ ] `./build/test_state "[state][bus]"` 를 실행하고 결과를 코드와 맞춰 봤다.
- [ ] `EngineFixture` 의 `tick`·`finish` 로 시간을 흘리는 방식을 설명할 수 있다.
- [ ] `REQUIRE` 와 `CHECK` 의 차이, 태그(`[capture]`)로 골라 실행하는 법을 안다.
- [ ] 골든 데이터의 한계(Python 판의 버그도 함께 옮겨짐)를 안다.
- [ ] 판단 계층 테스트가 state 계층을 링크하지 않는 이유를 안다.
