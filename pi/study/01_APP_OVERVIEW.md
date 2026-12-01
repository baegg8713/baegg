# 01. 앱 한눈에 보기 — pi_app 은 무엇을, 어떻게 하는가

> 이 문서는 코드를 열기 전에 읽는다. "이 앱이 현실에서 무엇을 하는지" 를 머리에 그려 두면 코드의 모든 이름이 제자리를 찾는다.
> 원본 문서: [PI_APP_README.md](../PI_APP_README.md)(사용자용), [ARCHITECTURE.md](../ARCHITECTURE.md)(개발자용). 여기서는 학습 순서대로 풀어 쓴다.

---

## 1. 한 문장 요약

Raspberry Pi 5 가 **노트북에서 돌아가는 게임 "거상" 을 (1) 네트워크 패킷과 (2) 화면으로 관찰하고, (3) 블루투스 키보드·마우스인 척 입력을 보내** 필드 사냥과 전투를 자동으로 진행하는 C++ 실행 파일(`pi_app`) 하나다.

## 2. 물리적 구성 — 선이 어떻게 연결되어 있나

```
 ┌─────────── 노트북(Windows, 1920×1080, 배율 100%) ───────────┐
 │  거상 클라이언트                    send_gersang.py(화면 송신기) │
 │     │ ▲ 게임 TCP(8000·4011)            │ JPEG ▲ 'F'/'R'/'X' 요청 │
 └─────┼─┼─────────────────────────────────┼──────┼──────────────────┘
       │ │  Ethernet (노트북 인터넷이 Pi 를 지나감)   │      │       Bluetooth LE
       ▼ │                                  ▼      │          (Pi 가 HID 장치)
 ┌─────────────────────────── Raspberry Pi 5 : pi_app ───────────────────────┐
 │  libpcap 으로 지나가는 패킷 엿보기 ─→ 패킷 해석 ─→ 게임 상태 ─┐              │
 │                                                            ├─→ 판단 ─→ HID ─┼──→ 노트북에 키·클릭
 │  TCP 9001 서버 ← 노트북 화면 JPEG ─→ 화면 판독 ────────────┘     ▲         │
 │                                              ImGui 화면(사람) ───┘         │
 └────────────────────────────────────────────────────────────────────────────┘
```

| 방향 | 무엇 | 왜 이 방법인가 |
|---|---|---|
| 입력 1: 게임 패킷 | 노트북의 인터넷이 Pi 를 지나가게(라우팅/NAT) 해 두고, Pi 가 libpcap 으로 TCP 8000(게임 본 연결)·4011(말하기 등)을 복사해 읽는다 | 캐릭터·몬스터 좌표, 전투 시작/끝, 포만감 같은 **정확한 숫자** 는 화면보다 패킷이 확실하다 |
| 입력 2: 노트북 화면 | 노트북의 송신기가 Pi(10.42.1.1:9001)에 접속해 있다가, Pi 가 요청할 때만 JPEG 한 장을 보낸다 | 전투 중 미니맵 배치·체력바·퇴각 창처럼 **패킷으로 알 수 없는 것** 은 화면에서 읽는다 |
| 출력: HID 입력 | Pi 가 BLE HID 장치 `Pi5-ABS-HID`(키보드 + 절대좌표 마우스)로 페어링되어 키·클릭을 보낸다 | 노트북 입장에서는 그냥 블루투스 키보드·마우스다. 노트북에 입력용 프로그램을 깔 필요가 없다 |

## 3. 사용자가 보는 앱 (화면 탭)

| 탭 | 하는 일 | 관련 코드 |
|---|---|---|
| 상단 | 상태 줄(단계·사유·캐릭터·위치·포만감·맵), 자동 우클릭 켜기/끄기, 전체 입력 중단, 14번 거절 테스트 | `ui/views.cpp`, `decide/status_view.*` |
| 연결 | 네트워크 어댑터 고르기·캡처 시작/중지·패킷 저장, 블루투스 연결·마우스 테스트, 노트북 연결 상태 | `adapters/capture`, `adapters/hid`, `adapters/screen` |
| 보정 | 게임 좌표 ↔ 화면 픽셀 보정(좌상단 이동 기록), 객체 목록과 "자동 클릭 판정" | `decide/corner_calibration.*`, `decide/screen_mapping.*`, `decide/targeting.*` |
| 시퀀스 | 저장한 입력 시퀀스(JSON) 버튼 실행·편집 | `common/sequence.*`, `ui/sequence_editor_model.*` |
| 전투 | 전투 진행 문구, 전투 입력 설정, 최소 포만감, 귓속말 확인·사망 수동 표시 | `decide/battle_camera.*`, `decide/battle_inputs.*` |
| 입력 설정 | 입력 종류별 우선순위(1~8, 퇴각 9 고정)와 짧은 시퀀스(A·F·Tab·사냥 우클릭 등) 편집 | `common/input_settings.*`, `decide/input_arbiter.*` |
| 재접속 | 주기적 재접속 사용·주기·시퀀스 1·2 파일·스크립트·단계 사이 대기 | `common/reconnect_settings.*`, `decide/decision_engine.cpp`(`advance_reconnect`) |

사용 순서(README §5): 연결 탭에서 어댑터 선택 → `캡처 시작` → 게임 접속(이미 접속 중이면 재접속: SYN 을 봐야 해석 가능) → 노트북에서 `Pi5-ABS-HID` 페어링(앱이 뜨면 BLE 광고가 자동으로 시작된다, 최초 1회) → 보정 탭에서 좌표 보정 → 전투 탭에서 최소 포만감 → `자동 우클릭 켜기`.

## 4. 앱이 자동으로 하는 일 4가지

### 4.1 필드 자동 사냥 (`decide/hunter.cpp`)
한 Tick(10ms)에 최대 한 건만 입력을 낸다. 우선순위:
1. 지난 입력의 결과를 거둔다(실패면 사냥 끄기, 커서 미확인이면 1초 뒤 재시도).
2. 초상화 확인: 처음에는 `포만감.json` 으로 모두 살린 뒤 12칸 초상화 밝기를 기준으로 저장하고, 이후(전투 종료 등) 기준의 80% 아래로 어두워진 칸을 사망으로 본다. 본캐면 4초 대기 → Enter → 포만감, 일반 캐릭터면 포만감.
3. 5분 동안 전투가 없으면 정체 복구(Esc → Esc → 포만감.json).
4. 포만감이 낮으면 확률적으로 `포만감.json` 시퀀스 실행.
5. 전투모드가 아니면 A, 확인되면 F.
6. 가장 가까운 "최근 0.5초 안에 실제로 움직인, 같은 유형의 몬스터" 를 우클릭(0.9~1.1초 간격).

### 4.2 좌표 보정 (`decide/corner_calibration.cpp`, `decide/screen_mapping.cpp`)
게임은 등각(isometric) 타일 좌표를 쓰고 마우스는 화면 픽셀을 쓴다. 사용자가 "화면 좌상단 (240,0)을 우클릭해 캐릭터가 이동한 거리" 를 3~4번 기록하면, 그 이동량으로 게임 좌표 → 화면 픽셀 변환식(배율)을 최소제곱으로 구한다. 캐릭터는 항상 화면 중앙 (960,540)에 있다.

### 4.3 전투 (`decide/battle_camera.cpp`, `interpret/vision/*`)
전투에 들어가면 화면을 10 FPS 로 요청해 미니맵에서 부대 배치(내 방향 + 상대 두 방향)를 읽고 → 시작 시퀀스 → 대상 부대마다 화살표로 시점을 옮겨 체력바가 보이면 → 발밑을 겨냥해 공격 → 모든 대상을 처리하거나 16초·6초 감시에 걸리면 Esc 메뉴로 퇴각한다. 판독 알고리즘은 [BATTLE_VISION.md](../BATTLE_VISION.md).

### 4.4 안전장치
- **거절 14**: 서버가 전투 거절 코드 14 를 보내면 모든 자동 입력을 멈추고, 커서를 옮겨 화면 사진을 `logs/14/reason.png` 에 저장한 뒤 외부 후처리·공지글 스크립트를 돌리고 그 결과(`결과.txt`)를 게임 공지로 입력한다. 이 처리가 끝나거나 실패할 때까지 다른 입력을 내지 않고, 끝나면 거절 전에 켜져 있던 자동 사냥을 다시 켠다.
- **한 번에 하나**: HID 는 시퀀스 하나를 실행하는 동안 다른 요청을 `busy` 로 거절한다(줄 세우지 않음). 겹침은 판단 계층이 입력 종류별 우선순위로 미리 푼다: 높은 입력은 실행 중인 낮은 입력을 취소하고 이어서 실행되고, 같거나 낮은 입력은 거절된다.
- **항상 키를 뗀다**: 완료·취소·실패 어떤 경로든 눌린 키·버튼을 해제한다.
- **실행 전 전부 검증**: 시퀀스는 첫 입력 전에 끝까지 검사한다.

## 5. 게임 상태 단계(Phase)

상태 계층이 패킷으로 정하는 내 캐릭터의 단계다(`state/character_state.hpp`). 판단·UI·화면 요청 속도가 모두 이것을 기준으로 움직인다.

```
Offline(캡처 꺼짐·연결 종료)
   ↓ 게임 접속
Unknown(확인 중) → FieldUnconfirmed(전투모드 미수신) → FieldReady(전투 가능) ⇄ FieldBlocked(전투 불가: 사망·포만감0·거부)
                                                        ↓ 몬스터 우클릭
                                                     Waiting(전투 대기) → Battle(전투) → (전투종료 1초 표시) → FieldReady
```
우선순위(위가 이긴다): Offline > 사망 > Battle > 전투 불가 사유 > Waiting > Unknown > FieldUnconfirmed > FieldReady/FieldBlocked.

## 6. 이야기로 따라가는 데이터 흐름 (코드 읽기 전 필수)

### 6.1 "몬스터 한 마리가 움직였다" 패킷의 여정
1. 게임 서버가 노트북으로 위치 패킷(S2C opcode `0x03EE`)을 보낸다. 이 패킷이 Pi 를 지나간다.
2. **캡처 스레드** `adapters/capture/capture_adapter.cpp`: `pcap_next_ex` 로 받아 이더넷/IP/TCP 헤더를 벗기고(`frame_parse.cpp`) `CapturedPacket` 메시지로 버스에 `publish`.
3. **엔진 스레드** `interpret/packet/packet_interpreter.cpp` → `MonitorDecoder`: TCP 조각을 순서대로 이어 붙이고(재조립) 앞 2바이트 길이로 메시지를 자른 뒤 `decode.cpp` 가 opcode 별로 해석 → `PacketEvent` publish.
4. **엔진 스레드** `state/state_model.cpp` → `CharacterState::apply` → `GameState::position`: 몬스터 좌표·`moved_at` 갱신 → 불변 `StateSnapshot` 을 만들어 `StateChanged` publish.
5. **엔진 스레드** `decide/decision_engine.cpp`: 다음 Tick 에 `Hunter::tick` 이 이 스냅숏으로 "가장 가까운 움직인 몬스터" 를 고른다.

### 6.2 "그 몬스터를 우클릭한다" 입력의 여정
1. `Hunter` 가 게임 좌표를 `ScreenMapping::click_target` 으로 화면 픽셀(1920×1080)로 바꾸고, 입력 설정의 사냥 우클릭 시퀀스(기본 `[goto target, wait 80, click 1]`)의 `target` 을 그 좌표로 바꾼다(`common::resolve_target`).
2. `common::validate_sequence` 로 전부 검증 → `DecisionEngine::request_input` 이 우선순위를 확인 → `SubmitSequence` publish.
3. `adapters/hid/hid_adapter.cpp` 가 받아 `HidWorker` 에 넘긴다(실행 중이면 `busy`).
4. **HID 실행 스레드**(전용 CPU 고정) `hid_worker.cpp`: 마우스 이동 보고서 → `CursorCheckRequest` 로 노트북에 "커서 도착했니?" 질의(`adapters/screen` 이 'X' 요청) → 확인되면 버튼 누름/뗌 보고서 → `bluez_transport.cpp` 가 BLE notify 로 전송.
5. 끝나면 `SequenceFinished` publish → 판단 계층이 결과를 주인(Hunter)에게 돌려준다.

### 6.3 "전투 화면 한 장" 의 여정
1. 판단 계층의 `VideoPolicy` 가 "전투니까 10 FPS, 판독 모드 Pattern" 을 정해 `FramePolicy` publish.
2. **화면 리슨 스레드** `adapters/screen/screen_adapter.cpp`: 시간에 맞춰 노트북에 `F` 를 보내고 헤더+JPEG 를 받아 `FrameReceived` publish.
3. **판독 스레드** `interpret/vision/frame_interpreter.cpp`: OpenCV 로 미니맵·체력바 판독 → 두 프레임 연속 같아야 배치 확정 → `FrameReading` publish.
4. 판단 계층 `BattleCamera` 가 다음 Tick 에 판독 결과로 화살표·공격·퇴각을 정한다.

## 7. 앱을 이루는 "계층" 한 장 요약

```
 adapters/capture ─CapturedPacket→ interpret/packet ─PacketEvent→ state ─StateChanged→ decide
 adapters/screen  ─FrameReceived─→ interpret/vision ─FrameReading─────────────────────→ decide
 decide ─SubmitSequence→ adapters/hid ─SequenceFinished→ decide
 decide·ui ─SaveConfig/LogLine…→ adapters/storage ─ConfigLoaded→ decide·ui
 ui ─버튼 명령→ 각 계층      decide ─UiView(10Hz)→ ui
 app = 이 모든 것을 만들고 하나의 Bus 에 붙이고 Tick(10ms)을 만드는 조립 지점
```
- 계층끼리는 서로의 헤더를 include 하지 않는다. **오직 `messages/` 의 값 struct 를 `bus/` 로 주고받는다.**
- 모든 handler 는 "엔진 스레드" 하나에서 돈다 → 계층 내부 상태에 락이 필요 없다.
- 무거운 일(OpenCV, 소켓, 파일, BLE)은 각 adapter·판독기의 전용 스레드가 하고 결과만 publish 한다.

## 8. 용어 미니 사전

| 용어 | 뜻 |
|---|---|
| S2C / C2S | 서버→클라이언트 / 클라이언트→서버 패킷 |
| opcode | 게임 메시지 종류 번호(예: `0x03EE` 위치 갱신) |
| `*_candidate` | "관찰로 추정한 해석" 이라는 표시. 확정이 아니다 |
| 본캐(player) | 내가 조작하는 캐릭터 |
| Tick | 엔진이 10ms 마다 보내는 시계 메시지. 판단은 이 시각만 쓴다 |
| 스냅숏 | 상태 계층이 매 입력마다 내는 불변 `StateSnapshot` |
| 시퀀스 | HID 입력 단계 목록(JSON). 예: `포만감.json` |
| 세대 번호 | `capture_epoch`·`policy_id`·`connection` 등. 늦게 도착한 옛 결과를 버리는 데 쓴다 |
| 거절 14 | 서버의 전투 거절 코드 14. 모든 자동 입력 정지 |
| HOGP | HID over GATT Profile. BLE 로 키보드·마우스를 구현하는 표준 |
| 골든 데이터 | 옛 Python 판으로 만든 기대값(`tests/data`). C++ 결과와 비교한다 |

---

### ✅ 이 문서 체크리스트
- [ ] 입력 2개(패킷·화면)와 출력 1개(BLE HID)를 그림 없이 설명할 수 있다.
- [ ] 왜 좌표·전투 시작은 패킷으로, 미니맵·체력바는 화면으로 읽는지 말할 수 있다.
- [ ] 6.1~6.3 의 세 여정을 각각 "어느 스레드 → 어느 메시지 → 어느 계층" 으로 말할 수 있다.
- [ ] Phase 7가지와 우선순위를 안다.
- [ ] 거절 14·busy·항상 키 해제·사전 검증, 네 가지 안전장치가 왜 필요한지 안다.
- [ ] `messages/` 와 `bus/` 가 계층 사이의 유일한 통로라는 뜻을 안다.
