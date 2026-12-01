# 02. 디렉터리 구성과 빌드 방법

> 코드를 읽기 전에 "파일이 어디 있고, 무엇이 무엇으로 빌드되는지" 를 익힌다. 실제로 한 번 빌드·테스트를 돌려 보는 것까지가 이 문서의 목표다.
> 빌드 설정 자체의 문법 설명은 [CMakeLists.txt](../CMakeLists.txt) 의 `(개발지식을 위한 설명)` 주석에 있다.

---

## 1. 최상위 디렉터리

```
pi/
├── CMakeLists.txt          빌드 설정 전체(계층마다 정적 라이브러리 하나 → pi_app, 도구, 테스트)
├── start_pi.sh             Pi 에서: build/ 설정 → pi_app 빌드 → setcap(캡처 권한) → 실행
├── ARCHITECTURE.md         개발자용 설계 지도(계층·메시지·스레드·기능별 설계). 공부의 "정답지"
├── PI_APP_README.md        사용자용 설치·사용법·문제 해결
├── BATTLE_VISION.md        전투 화면 판독 알고리즘(OpenCV)
├── study/                  ← 지금 읽는 학습 가이드
├── src/                    C++ 소스(아래 §2)
├── tests/                  Catch2 테스트 + 골든 데이터(아래 §3)
├── tools/                  check_layers.cmake(계층 규칙 테스트), decode_pcap.cpp(오프라인 패킷 해석 도구)
├── legacy/                 옛 Python 판. 실행에는 안 쓰고 골든 데이터를 다시 만들 때만 쓴다
├── build/                  빌드 결과물(git 에 넣지 않는 생성물)
├── gersang_lookup.json     맵·아이템·포털 번호 → 이름 표(패킷 해석 때 이름 붙이기)
└── 포만감.json 거상실행.json 캐릭터선택.json 파워쉘오픈.json   사용자가 만든 입력 시퀀스
```

## 2. `src/` — 계층별 디렉터리

읽는 순서는 [03_CODE_READING_PATH.md](03_CODE_READING_PATH.md). 여기서는 "무엇이 어디 있나" 지도다.

| 디렉터리 | 계층 | 핵심 파일 | 한 줄 역할 |
|---|---|---|---|
| `bus/` | 기반 | `bus.hpp/.cpp` | 타입별 메시지 큐. 계층 사이의 유일한 통로 |
| `messages/` | 기반(계약) | `clock` `common` `packet` `state` `frame` `hid` `storage` `ui` `.hpp` | 계층끼리 주고받는 값 struct. 헤더만 있다 |
| `common/` | 기반 | `sequence.*` `input_settings.*` `reconnect_settings.*` `screen_geometry.hpp` `game_types.hpp` `py_json.hpp` | 두 계층 이상이 쓰는 순수 함수·상수(시퀀스 검증, 입력 우선순위·재접속 설정의 기본값과 검사 등) |
| `interpret/packet/` | 해석 | `monitor_decoder.*` `decode.*` `evidence.*` `packet_interpreter.*` `pcapng.*` `cp949.*` `bytes.hpp` | TCP 재조립 → 게임 메시지 해석 → `PacketEvent` |
| `interpret/vision/` | 해석 | `frame_interpreter.*` `frame_analysis.*` `minimap.*` `battle_scene.*` | OpenCV 로 JPEG 판독 → `FrameReading` |
| `state/` | 상태 | `state_model.*` `character_state.*` `world.*` `constants.hpp` | 사건으로 월드·내 캐릭터 갱신 → `StateSnapshot` |
| `decide/` | 판단 | `decision_engine.*` `hunter.*` `battle_camera.*` `corner_calibration.*` `screen_mapping.*` `video_policy.*` `input_arbiter.*` … | 다음 입력·화면 요청 결정. 입력을 내는 유일한 곳 |
| `adapters/capture/` | 외부 경계 | `capture_adapter.*` `frame_parse.*` | libpcap 캡처 |
| `adapters/screen/` | 외부 경계 | `screen_adapter.*` | 노트북 화면 TCP 서버(9001), 커서 확인 |
| `adapters/hid/` | 외부 경계 | `hid_adapter.*` `hid_worker.*` `bluez_transport.cpp` `transport.hpp` | BLE HID 장치 등록·보고서 전송 |
| `adapters/storage/` | 외부 경계 | `storage_adapter.*` `trace_writer.*` `file_util.*` | 설정·로그·진단 파일, 거절 14 후처리 |
| `ui/` | 화면 | `application.*` `model.*` `views.*` `inbox.*` `sequence_editor_model.*` | Dear ImGui + SDL2 화면 |
| `app/` | 조립 | `main.cpp` `app.*` `app_options.*` `mobile_panel.*` | 모든 부품 생성·버스 연결·엔진 루프·종료 순서 |

파일 쌍 규칙: `x.hpp` 에 선언(무엇을 하는지 주석), `x.cpp` 에 구현(어떻게 하는지 주석). **헤더부터 읽는다.**

include 규칙(`tools/check_layers.cmake` 가 테스트로 강제): 각 디렉터리는 자기 자신 + `messages/` `bus/` `common/` 만 include. adapter 끼리도 금지. `app/` 만 제한 없음.

## 3. `tests/` — 테스트와 골든 데이터

```
tests/
├── bus/ common/ state/ decide/ ui/ app/            계층별 Catch2 테스트(계층마다 실행 파일 하나)
├── interpret/packet/  interpret/vision/
├── adapters/capture/ hid/ screen/ storage/
├── golden/*.py      legacy Python 판을 실제로 돌려 기대값을 만드는 스크립트
└── data/            그 결과(골든 데이터): packet/ state/ vision/ decide/ sequence/
```
- `tests/<계층>/` 은 그 계층 라이브러리만 링크한다 → 다른 계층에 몰래 기대지 못한다.
- `tests/app/` 은 운영과 똑같은 `App` 조립 + 임시 디렉터리 + 모의 HID + 임의 포트 + `file:` 캡처로 돌리는 통합 테스트다.

## 4. 빌드 결과물 (타깃)

| 타깃 | 종류 | 만드는 것 |
|---|---|---|
| `pi_bus` `pi_messages` `pi_common` | 정적/인터페이스 라이브러리 | 기반 |
| `pi_interpret` `pi_state` `pi_decide` | 정적 라이브러리 | 내부 3계층(서로 링크하지 않음) |
| `pi_adapter_capture/_screen/_hid/_storage` | 정적 라이브러리 | 외부 경계 |
| `pi_ui` | 정적 라이브러리 | 화면(`PI_BUILD_UI=ON` 일 때) |
| `pi_app_core` | 정적 라이브러리 | `src/app/*.cpp`(main 제외) — 통합 테스트도 이것을 링크 |
| **`pi_app`** | 실행 파일 | 앱 본체 |
| `decode_pcap` | 실행 파일 | 오프라인 pcapng 해석 도구 |
| `test_bus` `test_common` `test_interpret` `test_state` `test_decide` `test_adapters` `test_ui` `test_app` | 실행 파일 | 테스트(`PI_BUILD_TESTS=ON` 일 때) |
| `architecture_layers` | ctest 항목 | 계층 include 규칙 검사 |

`build/` 를 열어 보면 `lib*.a`(정적 라이브러리), `pi_app`, `test_*`, `build.ninja`, `CMakeCache.txt`(설정값), `compile_commands.json`(편집기용) 이 있다.

## 5. 빌드 방법

### 5.1 의존 패키지 (Debian/Ubuntu/Raspberry Pi OS)
```bash
sudo apt install build-essential cmake ninja-build pkg-config \
  nlohmann-json3-dev libopencv-dev libpcap-dev libglib2.0-dev \
  libsdl2-dev libimgui-dev libgl-dev \
  bluez libcap2-bin fonts-noto-cjk
sudo apt install catch2      # 테스트까지 빌드할 때(Catch2 v3)
```
| 패키지 | 어디에 쓰나 |
|---|---|
| `nlohmann-json3-dev` | JSON(시퀀스·설정·패킷 레코드) — 거의 모든 계층 |
| `libopencv-dev` | `interpret/vision`(판독), `adapters/storage`(PNG 저장) |
| `libpcap-dev` | `adapters/capture` |
| `libglib2.0-dev`(GIO) | `adapters/hid/bluez_transport.cpp`(D-Bus) |
| `libsdl2-dev` `libimgui-dev` `libgl-dev` | `ui/` |

### 5.2 Pi 에서 앱 실행 (가장 간단)
```bash
sh start_pi.sh                     # 빌드 + 권한 + 실행
sh start_pi.sh --sequence-builder  # 시퀀스 편집기만
```
`start_pi.sh` 는 처음에만 `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DPI_BUILD_UI=ON -DPI_BUILD_TESTS=OFF` 로 설정하고, 이후 `cmake --build build --parallel 2 --target pi_app` 만 한다.

### 5.3 개발 PC 에서 전체 빌드 + 테스트 (공부할 때 기본)
```bash
cd pi
cmake -S . -B build -G Ninja -DPI_BUILD_TESTS=ON   # 1) 설정 (처음 한 번. 이미 build/ 가 있으면 -G 는 빼고)
cmake --build build -j6                             # 2) 빌드 (RAM 7GB 면 -j6 이하, Pi 는 2)
ctest --test-dir build -j4 --output-on-failure      # 3) 전체 테스트(400개 남짓 + 계층 규칙)
```
- 설정(configure)과 빌드(build)는 다른 단계다. 설정은 `build.ninja` 를 만들고, 빌드는 바뀐 파일만 다시 컴파일한다.
- `.cpp` 를 새로 만들어도 CMakeLists 를 고칠 필요 없다(`GLOB ... CONFIGURE_DEPENDS`).

### 5.4 자주 쓰는 변형
```bash
cmake --build build -j6 --target pi_app          # 앱만
cmake --build build -j6 --target test_decide     # 한 계층 테스트만
build/test_decide --list-tests                   # 테스트 이름 목록
build/test_bus "Bus delivers published messages to subscribers of that type in order"   # 테스트 하나
ctest --test-dir build -R "Hunter" --output-on-failure   # 이름에 Hunter 가 들어간 것만
cmake -DSOURCE_DIR=. -P tools/check_layers.cmake          # 계층 규칙만
build/decode_pcap tests/data/packet/capture.pcapng --lookup gersang_lookup.json | head   # 패킷 해석 도구
```

### 5.5 디버그 빌드 (한 줄씩 따라가며 공부할 때)
```bash
cmake -S . -B build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPI_BUILD_TESTS=ON
cmake --build build-debug -j6 --target test_state
gdb --args build-debug/test_state "first sighting and unchanged refresh are not movement"
#   (gdb) break pi::state::GameState::position   → run → next / step / print 변수 / bt(호출 스택)
# gdb 가 없으면: sudo apt install gdb
```
Release(-O3)는 변수가 최적화로 사라져 디버거에서 보기 어렵다. 공부용은 Debug 디렉터리를 따로 둔다(`build/` 와 섞지 않는다).

### 5.6 화면 없이 / 블루투스 없이 돌려 보기
- `-DPI_BUILD_UI=OFF` 로 설정하면 SDL/ImGui 없이 엔진만 빌드된다(로그는 stdout).
- `PI_HID_SIMULATE=1` 이면 BlueZ 대신 모의 전송(`SimulatedTransport`)으로 같은 HID 실행 흐름을 돈다.
- 캡처 인터페이스 이름을 `file:<경로>` 로 주면 pcap 파일을 재생한다(통합 테스트가 쓰는 방법).

### 5.7 편집기 설정 (코드 탐색)
`build/compile_commands.json` 이 생성된다. VS Code + clangd(또는 CLion)에서 이 파일을 쓰면 "정의로 이동", "참조 찾기" 가 정확해진다. 공부 효율이 크게 올라가므로 꼭 설정한다.

### 5.8 골든 데이터 다시 만들기 (고급, 보통은 하지 않는다)
`legacy/` Python 판을 실제로 돌려 `tests/data/` 를 다시 만든다. 명령은 [ARCHITECTURE.md §13](../ARCHITECTURE.md). `python3`, `python3-opencv`, `python3-numpy` 가 필요하다.

## 6. 환경 변수

| 이름 | 기본값 | 의미 |
|---|---|---|
| `PI_HID_CPU` | 허용 CPU 중 최대 번호 | HID 실행 스레드 전용 CPU |
| `PI_HID_ADAPTER` | `hci0` | BlueZ 어댑터 |
| `PI_HID_SIMULATE` | 끔 | `1` 이면 모의 HID |
| `PI_APP_ROOT` | 빌드한 소스 디렉터리 | `logs/`·`포만감.json`·`reconnect.json`·`gersang_lookup.json` 기준 |
| `PI_UI_GL` | 자동 | `desktop` / `gles` |
| `OPENBLAS_NUM_THREADS` | start_pi.sh 가 1 | OpenBLAS 스레드가 HID CPU 를 쓰지 않게 |

## 7. 빌드 문제 해결

| 증상 | 확인 |
|---|---|
| `Could NOT find Catch2` | `sudo apt install catch2` 또는 `-DPI_BUILD_TESTS=OFF` |
| `imgui` pkg-config 없음 | `libimgui-dev` 설치 또는 `-DPI_BUILD_UI=OFF` |
| 메모리 부족으로 컴파일러가 죽음 | `-j` 를 줄인다(`--parallel 1`) |
| 캡처 권한 오류 | `sudo setcap cap_net_raw,cap_net_admin+eip build/pi_app`(다시 링크하면 사라짐) |
| 생성기 변경 오류(`Ninja` vs `Unix Makefiles`) | 같은 build/ 에서 `-G` 를 바꿀 수 없다. build/ 를 지우거나 다른 디렉터리를 쓴다 |

---

### ✅ 이 문서 체크리스트
- [ ] `src/` 의 13개 디렉터리를 계층(기반·해석·상태·판단·외부 경계·화면·조립)으로 나눠 말할 수 있다.
- [ ] 설정(configure)·빌드(build)·테스트(ctest) 세 단계를 직접 실행해 봤다.
- [ ] `build/` 안의 `lib*.a`, `pi_app`, `test_*`, `compile_commands.json` 이 각각 무엇인지 안다.
- [ ] `pi_app_core` 를 왜 따로 라이브러리로 만드는지 설명할 수 있다.
- [ ] 테스트 하나만 골라 돌리는 방법 두 가지(`ctest -R`, 실행 파일에 이름)를 안다.
- [ ] `decode_pcap` 으로 `tests/data/packet/capture.pcapng` 를 해석해 JSON 한 줄을 읽어 봤다.
- [ ] Debug 빌드를 따로 만들어 gdb 로 함수 하나에 중단점을 걸어 봤다.
- [ ] 계층 include 규칙을 일부러 어겨 `architecture_layers` 가 실패하는 것을 봤다(확인 후 되돌림).
