# Pi 앱 개발 구조

## 데이터 흐름

```text
TCP 패킷 수신 ─→ 패킷 해석기 ─┐
                            ├─→ DecisionRuntime ─→ HID 입력 버퍼 ─→ C++ 입력 스레드 ─→ BlueZ
JPEG 수신 ────→ 영상 해석기 ──┘         ↕                         │
                                  순수 계산 함수         완료·실패·실행 시각

Tk 화면과 수동 조작 ↔ DecisionRuntime ← HID 실행 결과
```

| 층 | 책임 | 코드 |
| --- | --- | --- |
| 외부 수신 | TCP 캡처 레코드 또는 노트북 JPEG와 수신 시각을 해석 계층으로 넘긴다. | [services.py](pi_app/services.py), [screen.py](pi_app/screen.py) |
| 해석과 판단 | TCP 재조립, 디코딩, 최근 패킷 보관, 영상 판독·폐기 정책, 상태와 엔티티 관리, 전투 진행, 입력 제출과 취소를 담당한다. | [packet_input.py](pi_app/packet_input.py), [frame_input.py](pi_app/frame_input.py), [decision.py](pi_app/decision.py), [state.py](pi_app/state.py), [hunting.py](pi_app/hunting.py), [battle_camera.py](pi_app/battle_camera.py) |
| 순수 계산 | 넘겨받은 좌표·후보·이미지로 가장 가까운 타깃, 선행 조준점, 미니맵 패턴, 체력바 등을 반환한다. | [decision_math.cpp](native/decision_math.cpp), [algorithms.py](pi_app/algorithms.py), [frame_analysis.py](pi_app/frame_analysis.py), [battle_vision.py](pi_app/battle_vision.py) |
| HID | 전달받은 시퀀스를 검증하고 대기, 누름, 해제, 절대 좌표 보고서를 순서대로 실행한다. | [native_hid.py](pi_app/native_hid.py), [main.cpp](native/main.cpp), [hid_worker.cpp](native/hid_worker.cpp), [bluez.cpp](native/bluez.cpp) |
| UI | 설정과 사용자 입력을 `DecisionRuntime`에 전달하고 상태를 표시한다. 기존 JSON 편집 형식을 사용한다. | [ui.py](pi_app/ui.py), [battle_input_editor.py](pi_app/battle_input_editor.py) |

패킷 해석기는 전용 작업에서 원본 TCP 순서를 유지한다. 4,096개 큐가 차면 캡처 쪽에 역압이 걸린다. **현재 패킷저장**은 해석 계층이 보관한 최근 50개 원본을 저장한다. 영상 해석기는 처리 대기 슬롯 하나를 유지한다. 분석이 밀리면 대기 중인 프레임을 최신 프레임으로 교체하며, 전투 JPEG 로그에는 `frame_processing=superseded`를 기록한다. 요청 모드나 연결이 바뀐 뒤 늦게 끝난 분석은 현재 상태를 갱신할 수 없다. 노트북 JPEG 헤더와 요청 바이트는 기존 형식을 사용한다.

판단은 Tk 이벤트 루프가 주기적으로 `DecisionRuntime`을 호출할 때 진행된다. 영상과 패킷 해석은 각 작업 스레드에서 진행된다. HID 서비스에 제출하는 경로는 `DecisionRuntime`과 그 하위 전투·일반 필드 상태 머신이다. 입력 결과로 다음 결정을 내릴 때는 네이티브 완료 시각을 우선 사용한다. 패킷 해독, 상태 머신, OpenCV 판독의 흐름에는 Python을 사용한다. 가장 가까운 필드 대상과 전투 부대 중앙의 선행 조준점 좌표는 `libpi_decision`으로 계산한다.

## C++ HID 운영

시퀀스 편집기의 JSON은 Python에서 한 번 키 사용 코드와 좌표로 변환된다. `pi_hid`는 전용 프로세스의 표준입출력으로 구조화된 시퀀스와 결과를 전달한다. 입력 보고서를 보낼 때마다 Python을 호출하는 경로는 없다. 네이티브 버퍼는 한 시퀀스를 받아 순서대로 실행하고, 실행 중 들어온 제출에는 `busy`를 반환한다. 취소, 종료, 전송 오류에서는 눌린 키와 버튼을 해제하고 결과를 남긴다. 전투에서 시퀀스 지연은 기존처럼 고정값이다. `keyboard`와 `click`의 기본 누름은 각각 100ms와 120ms이며, `keydown → wait → keyup`과 `mousedown → wait → mouseup`으로 별도 유지 시간을 지정한다.

`PI_HID_CPU`에 논리 CPU 번호를 지정한다. 기본값은 앱에서 사용할 수 있는 CPU 중 번호가 가장 큰 코어다. 가능한 CPU가 둘 이상이면 앱은 지정 코어를 Python과 다른 작업의 스케줄링 목록에서 빼고, HID 실행 스레드만 해당 코어에 고정한다. affinity 설정이 실패하면 입력 서비스 시작 오류를 표시한다. BlueZ 이벤트와 IPC 처리는 각각 별도 스레드가 처리한다. OS 인터럽트와 시스템의 다른 프로세스는 일반 스케줄링 정책을 따른다. [Linux CPU affinity](https://man7.org/linux/man-pages/man3/pthread_setaffinity_np.3.html) · [GIO D-Bus 연결](https://docs.gtk.org/gio/class.DBusConnection.html)

입력 결과에는 `io_cpu`, `queue_ms`, `completed_monotonic`와 각 보고서의 `cpu`, `start_ms`, `end_ms`, `accepted`가 있다. `waits.measured_ms`는 실제로 기다린 시간을 기록한다. `accepted`는 로컬 D-Bus가 보고서를 받기 위한 신호 전송을 수락했음을 나타낸다. Windows나 게임의 입력 수신은 수신 측에서 따로 대조한다. 기존 HID 장치 이름, 서비스·특성 경로, Report Map 및 Report ID는 동일하다. [BlueZ GATT API](https://bluez.readthedocs.io/en/latest/gatt-api/)

`goto` 뒤의 클릭이나 키 입력을 실행하기 전에 C++ 스레드가 노트북 송신기에 현재 Windows 커서 좌표를 확인한다. 확인 요청은 기존 영상 TCP 연결을 사용한다. 목표 좌표에 도착하면 40ms 후 다음 입력을 보낸다. 확인에 실패하면 해당 시퀀스를 멈추고 실제 좌표 또는 응답 실패 사유를 기록한다. 일반 필드 자동 우클릭은 한 건만 건너뛰고 1초 뒤 최신 후보를 다시 판단한다. 전투·포만감·시퀀스 편집기 입력에 같은 좌표 확인을 적용하므로 Pi 앱과 노트북 송신기를 함께 업데이트한다.

## 빌드와 검증

Pi에서 처음 한 번 C++ 빌드 의존성을 설치한다. 기존 OpenCV, Tk, BlueZ, tshark 의존성은 앱 안내를 참고한다.

```sh
sudo apt install build-essential cmake pkg-config libglib2.0-dev nlohmann-json3-dev
cd pi
sh start_pi.sh
```

`start_pi.sh`는 `native/build`의 `pi_hid`와 `libpi_decision.so`를 빌드하고 Tk를 시작한다. 다른 빌드 산출물을 사용할 때는 `PI_HID_BINARY`와 `PI_DECISION_LIBRARY`를 지정한다. `PI_HID_ADAPTER` 기본값은 `hci0`이다. **연결 → 블루투스 연결 / 광고**에서 프로세스가 시작된다. 연결 탭의 BLE 상태에 선택된 입력 CPU 번호가 표시된다.

```sh
python3 -B -m unittest discover -s tests -q
PI_HID_TEST_BINARY="$PWD/native/build/pi_hid" python3 -B -m unittest discover -s tests -q
```

두 번째 명령은 네이티브 작업을 모의 전송으로 실행해 순서, 실행 CPU, 취소 후 해제를 확인한다. 실제 파이에서는 페어링과 마우스 테스트를 먼저 확인하고, 입력이 빠진 전투에서는 `input_result`의 `input_id`와 수신 화면을 짝지어 비교한다.
