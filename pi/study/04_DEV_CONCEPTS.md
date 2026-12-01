# 04. 개발 지식 — 이 앱에서 배울 수 있는 설계·기법

> 앱을 한 번 따라 읽은 뒤(01~03) 보는 문서다. 각 개념마다 **무엇 / 이 앱에서 왜 / 어디서 보나** 를 적었다.
> 코드 안의 `(개발지식을 위한 설명)` 주석이 각 항목의 자세한 설명이다. 여기서는 개념끼리 묶어 지도처럼 보여 준다.

---

## A. 구조(아키텍처)

| 개념 | 이 앱에서 | 어디서 |
|---|---|---|
| 계층 아키텍처 | 해석 → 상태 → 판단 → 출력. 각 계층의 책임과 "시계를 읽어도 되는가" 가 정해져 있다 | [ARCHITECTURE.md §3](../ARCHITECTURE.md), `CMakeLists.txt` 의 `pi_layer` |
| 포트-어댑터(헥사고날) | 외부 라이브러리(libpcap, OpenCV, GIO, SDL)를 adapter·해석 계층에 가두고, 판단 계층은 순수 C++ 로만 둔다 | `src/adapters/*`, `CMakeLists.txt` 링크 목록 |
| 메시지 버스(발행/구독) | 계층끼리 서로의 클래스를 모르고 `messages/` 의 값만 주고받는다. 한 계층을 떼어 테스트할 수 있다 | `src/bus/bus.hpp` |
| 조립 지점(Composition Root) | 모든 객체를 만들고 연결하는 곳은 `App` 한 곳. 테스트도 같은 조립을 쓴다(`pi_app_core`) | `src/app/app.cpp`, `tests/app/test_app.cpp` |
| 의존성 역전(DIP) | `Hunter` 는 버스를 모르고 `InputPort` 인터페이스로 입력을 낸다. 난수도 `Random` 인터페이스 | `src/decide/input_port.hpp`, `random.hpp` |
| 아키텍처 테스트 | include 규칙을 문서가 아니라 테스트로 강제한다. 목록에 없는 디렉터리는 가장 엄격하게(fail-closed) | `tools/check_layers.cmake` |
| 단일 판단 지점 | 입력을 제출하는 곳은 판단 계층뿐. 입력 소유권과 우선순위 선점(높은 입력이 실행 중인 낮은 입력을 취소하고 이어서 실행)을 한 곳(`InputArbiter`, `DecisionEngine::request_input`)에서 정한다 | `src/decide/input_arbiter.*`, `src/common/input_settings.hpp` |

## B. 동시성

| 개념 | 이 앱에서 | 어디서 |
|---|---|---|
| 단일 엔진 스레드 + 무거운 일은 작업 스레드 | 모든 handler 가 엔진 스레드 하나에서 돌아 계층 상태에 락이 없다. OpenCV·소켓·파일·BLE 는 각자 스레드가 하고 결과만 publish | [ARCHITECTURE.md §6](../ARCHITECTURE.md), `src/app/app.cpp` 엔진 루프 |
| 생산자-소비자 큐 | `Bus` 의 큐(mutex + condition_variable). 락은 짧게, 락을 푼 뒤 notify | `src/bus/bus.hpp` `publish` |
| 역압(backpressure) | 캡처가 해석보다 4096개 이상 앞서면 캡처 스레드가 기다린다. 확인은 256개마다 "누적값" 으로 | `src/adapters/capture/capture_adapter.cpp`, `src/interpret/packet/packet_interpreter.cpp` |
| 버리기 정책(drop) | 진단 기록 큐가 차면 기다리지 않고 버리고 센다. "잃어도 되는 데이터" 와 "잃으면 안 되는 데이터" 의 구분 | `src/adapters/storage/trace_writer.cpp` |
| 최신값 슬롯(latest-wins) | 판독 대기열은 하나뿐이고 새 프레임이 오면 교체. 밀린 옛 프레임은 판독하지 않는다 | `src/interpret/vision/frame_interpreter.*` |
| 세대 번호(generation) | `capture`·`capture_epoch`·`policy_id`·`connection`·제출 id 로 늦게 도착한 옛 결과를 버린다 | `src/messages/frame.hpp`, `state/state_model.cpp`, `decide/video_policy.cpp` |
| 우편함(mailbox) | 엔진 스레드의 메시지를 UI 렌더 스레드로 옮기는 Inbox(mutex + swap) | `src/ui/inbox.*` |
| 취소 가능한 대기 | `sleep_for` 대신 `condition_variable::wait_until` — 취소가 즉시 깨운다 | `src/adapters/hid/hid_worker.cpp` `wait` |
| 정확히 한 번 | 소켓 스레드와 마감 스레드 중 먼저 온 쪽만 결과를 보낸다(`atomic::exchange`). HID 는 제출마다 결과를 정확히 한 번 | `src/adapters/screen/screen_adapter.cpp`, `src/adapters/hid/hid_adapter.cpp` |
| CPU 고정(affinity) | HID 실행 스레드만 전용 CPU 에 고정해 입력 타이밍 흔들림을 줄인다 | `src/adapters/hid/hid_adapter.cpp` `reserve_input_cpu`, `hid_worker.cpp` |
| self-pipe 시그널 처리 | 시그널 handler 안에서는 거의 아무것도 못 하므로 파이프에 1바이트 쓰고 감시 스레드가 Shutdown 을 보낸다 | `src/app/main.cpp` `SignalWatcher` |
| 종료 순서 | 엔진 루프 종료 → 캡처 → HID(키 해제) → 화면 → 판독 → 저장(로그 끝까지). 30초 감시 | `src/app/app.cpp` `stop` |

## C. 상태와 이벤트

| 개념 | 이 앱에서 | 어디서 |
|---|---|---|
| 불변 스냅숏 | 상태 계층은 입력마다 `shared_ptr<const StateSnapshot>` 을 낸다. 받는 쪽이 동시에 읽어도 안전 | `src/state/state_model.*`, `messages/state.hpp` |
| 상태 기계 + 우선순위 | `phase()` 가 여러 조건을 우선순위로 하나의 단계로 접는다 | `src/state/character_state.cpp` |
| 사건 순서 보장 | 사건(`BattleEnded` 등)을 같은 입력의 `StateChanged` 보다 먼저 보내고, 판단은 미뤄 두었다가(`Deferred`) 반영 뒤 상태로 처리 | `state_model.cpp`, `decide/decision_engine.cpp` `flush_deferred` |
| 자기 메시지로 미루기 | `CaptureEnded` 를 버스에 두 번 되돌려 보내, 큐에 먼저 들어온 패킷이 다 처리된 뒤 OFFLINE 반영 | `state/state_model.hpp` `CaptureEndPending` |
| 시계 주입 | 계층은 시계를 읽지 않고 `Tick` 의 시각만 쓴다 → 테스트에서 시간을 마음대로 흘린다 | `messages/clock.hpp`, `tests/decide/engine_fixture.hpp` |
| 변화 감지 | 화면 요청 조건이 실제로 바뀔 때만 `FramePolicy` 를 보낸다 | `decide/video_policy.cpp` |

## D. 네트워크·프로토콜·파일

| 개념 | 이 앱에서 | 어디서 |
|---|---|---|
| 패킷 캡처 / BPF 필터 | `ip and tcp and (port 8000 or port 4011)`, immediate mode, 링크 형식별 헤더 길이 | `adapters/capture/*` |
| TCP 재조립 | 순서가 뒤섞인 세그먼트를 seq 로 정렬해 이어 붙이고, 32비트 감김을 펼친다 | `interpret/packet/monitor_decoder.cpp` |
| 길이 접두 프레이밍 | 앞 2바이트(LE)가 메시지 길이. 경계를 잃으면 남은 바이트를 조각으로 흘려보낸다 | `monitor_decoder.cpp` `drain` |
| 엔디언 | 게임 패킷은 리틀엔디언, 화면 프로토콜·IP 헤더는 빅엔디언 | `interpret/packet/bytes.hpp`, `adapters/screen/screen_adapter.*` |
| XOR 마스크 | C2S 본문을 17바이트 키로 반복 XOR 해 가려 둔 것을 푼다 | `interpret/packet/decode.cpp` |
| 가변 길이 정수(ULEB128), CP949 | 게임 문자열·숫자 형식 | `decode.cpp`, `cp949.*` |
| 교차 확인(증거 결합) | 메시지 하나로 확정할 수 없는 사건을 시간 창 안의 여러 메시지로 판정(거절 14) | `interpret/packet/evidence.*` |
| 요청-응답(pull) 프로토콜 | Pi 가 필요할 때만 `F`/`R`/`X` 를 보내고 노트북이 답한다. 기능 플래그 비트로 구버전 보호 | `adapters/screen/screen_adapter.*` |
| `poll` 타임아웃, `read_exact` | 소켓을 막지 않고 기다리기, TCP 에서 정확히 N 바이트 읽기 | `screen_adapter.cpp` |
| BLE HID(HOGP), GATT, D-Bus | BlueZ 에 GATT 서비스·특성·광고·에이전트를 D-Bus 객체로 등록. Report Map 으로 보고서 형식 선언 | `adapters/hid/bluez_transport.cpp`, `transport.hpp` |
| 원자적 파일 저장 | 임시 파일 → fsync → rename. 중간에 꺼져도 반쯤 쓴 파일이 남지 않는다 | `adapters/storage/file_util.cpp` |
| 자식 프로세스 관리 | 프로세스 그룹 kill(`kill(-pid)`), `waitpid` 로 좀비 회수, 60초 제한 | `adapters/storage/storage_adapter.cpp` |
| 파일 형식 pcapng | 블록 구조의 캡처 파일 읽기 | `interpret/packet/pcapng.cpp`, `tools/decode_pcap.cpp` |

## E. 알고리즘·수치

| 개념 | 이 앱에서 | 어디서 |
|---|---|---|
| 등각 투영 | 게임 타일 좌표 (dx, dy) → 화면 `u = dx - dy`, `v = dx + dy` | `decide/corner_calibration.cpp`, `screen_mapping.cpp` |
| 최소제곱(정규방정식) + 가우스-조르당 | 보정 기준점으로 변환 계수를 맞춘다(부분 피벗) | `decide/screen_mapping.cpp` `fit`, `solve` |
| 중앙값 이상치 거부 | 중앙값에서 25% 넘게 벗어난 회차가 있으면 보정 거부 | `corner_calibration.cpp` `apply` |
| 최근접 탐색 | 후보 중 가장 가까운 몬스터 | `decide/targeting.cpp` `nearest_index` |
| 폐루프 제어 + 온라인 학습 | 화살표를 누르고 새 프레임으로 결과를 본 뒤, 화살표별 이동 속도(px/ms)를 최근 3개 중앙값으로 배움 | `decide/battle_camera.cpp` `measure_movement` |
| 워치독 | 전투 16초, 6초 무진척이면 퇴각 | `battle_camera.cpp` `retreat_trigger` |
| 부분 재시도 | 이미 나간 공격 키는 빼고 남은 단계만 다시 보낸다 | `battle_camera.cpp` `remaining_attack_steps` |
| 컴퓨터 비전 파이프라인 | ROI 자르기 → HSV 변환 → `inRange` 마스크 → 열림/닫힘(모폴로지) → 연결 성분 | `interpret/vision/minimap.cpp`, `battle_scene.cpp`, [BATTLE_VISION.md](../BATTLE_VISION.md) |
| 두 프레임 확인(디바운스) | 판독 잡음으로 배치가 흔들리지 않게 연속 두 번 같아야 확정 | `interpret/vision/frame_interpreter.cpp` |
| 확률적 결정 | 포만감 구간에 처음 들어갈 때 한 번 추첨, 제출 간격 균등 추첨, 지터 | `decide/hunter.cpp`, `common/sequence.cpp` |
| 자기 기준 대비 판정 | 초상화마다 원래 밝기가 달라 고정 문턱 대신, 모두 살아 있을 때 읽은 칸별 밝기의 80% 아래를 사망으로 본다 | `decide/hunter.cpp` `darkened_portraits`, `interpret/vision/frame_analysis.cpp` `read_portraits` |
| 이식성 있는 수치 | Python 과 같은 결과를 위해 은행원 반올림, 보정 합(Neumaier), Python `//`·`%` 음수 규칙 | `decide/pyfmt.*` |

## F. 테스트

| 개념 | 이 앱에서 | 어디서 |
|---|---|---|
| 계층 단위 버스 테스트 | 버스 + 그 계층 하나 + `bus::Recorder<출력>`. 다른 계층은 붙이지 않는다 | `tests/*`, `src/bus/bus.hpp` `Recorder` |
| 골든 테스트(특성화 테스트) | 옛 Python 판을 실제로 돌려 만든 기대값과 비교 → 이식 중 동작이 바뀌지 않았음을 보장. 한계: Python 의 버그도 함께 옮겨진다 | `tests/golden/*.py`, `tests/data/`, `tests/*/test_golden*.cpp` |
| 대역(fake) 주입 | 모의 HID 전송, 고정 난수, 가짜 노트북 송신기(루프백 TCP, 포트 0), `file:` 캡처 | `tests/decide/helpers.hpp`, `tests/adapters/*`, `tests/app/test_app.cpp` |
| 통합(끝-끝) 테스트 | 운영과 같은 `App` 조립으로 캡처 → HID 까지 | `tests/app/test_app.cpp` |
| 스모크 테스트 | 창 없이 UI 를 돌려 보기만 | `tests/ui/test_application_smoke.cpp` |

## G. 운영·안전 설계

- **fail-safe 입력**: 어떻게 끝나든 키를 뗀다(`hid_worker.cpp` `execute` 끝). 실행 전 전체 검증(`common::validate_sequence`). busy 거절(줄 세우지 않음). 겹침은 판단 계층이 우선순위로 미리 푼다(대기 칸 하나, 1초 넘으면 버림).
- **사람 개입 지점**: 거절 14 이후 정해진 처리(사진·후처리·공지 입력)가 끝날 때까지 다른 입력 정지. 사망·귓속말은 패킷으로 확정할 수 없어 사람이 표시.
- **최소 권한**: 앱 전체를 root 로 돌리지 않고 실행 파일에 `cap_net_raw,cap_net_admin` 만(`start_pi.sh`).
- **관측 가능성**: `application.log`, 전투 진단(`trace.jsonl` + JPEG), 패킷 스냅숏, `decode_pcap`.
- **호환성 고정**: HID Report Map·장치 이름·설정 파일 형식은 바꾸지 않는다(바꾸면 재페어링·옛 설정 깨짐).

---

### ✅ 이 문서 체크리스트
- [ ] A~G 각 표에서 2개씩 골라, 그 개념이 없으면 이 앱에 어떤 버그가 생길지 말할 수 있다.
- [ ] "역압" 과 "버리기" 를 각각 어떤 데이터에 쓰는지, 왜 다른지 설명할 수 있다.
- [ ] 세대 번호 5가지가 각각 어떤 "늦은 결과" 를 버리는지 말할 수 있다.
- [ ] 골든 테스트의 장점과 한계를 말할 수 있다.
