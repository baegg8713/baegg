# 06. 실습 과제 — 읽은 것을 손으로 확인하기

> 모든 실습은 개발 PC 에서 게임·Pi·블루투스 없이 할 수 있다. 명령은 `pi/` 디렉터리 기준이다.
> 코드를 바꾸는 실습은 **끝나면 반드시 되돌린다**(바꾸기 전에 `cp 파일 /tmp/파일.bak` 으로 복사해 두고 끝나면 되돌려 놓는다. pi/ 는 git 으로 추적되므로 커밋된 파일이면 `git checkout -- 파일` 로도 되돌릴 수 있다). 되돌린 뒤 `ctest` 가 다시 모두 통과하는지 확인한다.

---

## 실습 0. 준비 (02 문서를 마친 뒤)
```bash
cmake -S . -B build -G Ninja -DPI_BUILD_TESTS=ON    # 이미 build/ 가 있으면 생략
cmake --build build -j6
ctest --test-dir build -j4 --output-on-failure       # 전부 통과하는지 확인(기준선)
```
- [ ] 전체 테스트 통과를 확인했다.

## 실습 1. 버스를 직접 만져 보기 — 단계 1 뒤
1. `tests/bus/test_bus.cpp` 를 읽는다.
2. `build/test_bus --list-tests` 로 이름을 보고 하나만 실행한다.
3. "구독자가 없는 메시지" 테스트가 왜 오류가 아닌지 `bus.hpp` `publish` 주석으로 설명한다.
- [ ] 버스 테스트의 기본 모양(Bus 생성 → subscribe/Recorder → publish → dispatch → 확인)을 말할 수 있다.

## 실습 2. 패킷 해석 결과 읽기 — 단계 3 뒤
```bash
build/decode_pcap tests/data/packet/capture.pcapng --lookup gersang_lookup.json > /tmp/records.jsonl
wc -l /tmp/records.jsonl
head -3 /tmp/records.jsonl
grep -o '"kind":"[a-z_]*"' /tmp/records.jsonl | sort | uniq -c   # 어떤 kind 가 몇 번 나왔나
```
1. 각 줄의 `direction`·`server_port`·`opcode`·`decoded.kind` 를 확인한다.
2. 나온 kind 하나(예: `character_selection_candidate`)를 `src/interpret/packet/decode.cpp` 에서 찾아 어떤 바이트를 읽는지 따라간다.
3. `--live` 를 붙여 다시 돌리고 결과가 달라지는지 본다. 달라진다면 왜인지(`MonitorDecoder` 의 live 설명) 말한다.
- [ ] 레코드 한 줄을 보고 "어느 방향의 어떤 메시지이고 앱이 그걸로 무엇을 하는지" 설명할 수 있다.

## 실습 3. 상태 계층의 규칙을 테스트로 확인 — 단계 4 뒤
```bash
build/test_state --list-tests
build/test_state "first sighting and unchanged refresh are not movement"
build/test_state "[state][bus]"     # 태그로 묶어 실행
```
- 테스트 코드를 "준비(사건 넣기) → 실행(dispatch) → 확인(REQUIRE/CHECK)" 세 부분으로 나눠 읽으며 `GameState::position` 의 `moved_at` 규칙을 설명한다.
- [ ] 테스트 이름만 보고 어떤 앱 규칙을 지키는지 말할 수 있다.

## 실습 4. 일부러 깨 보기 (방어 코드의 의미 확인) — 단계 4~5 뒤
아래 중 하나를 골라 **한 줄만** 바꾸고, 어떤 테스트가 실패하는지 본 뒤 되돌린다.
| 바꿀 곳 | 예상(1·2행은 추정이니 직접 확인, 3행은 실제로 확인함) |
|---|---|
| `src/state/constants.hpp` 의 시간 상수 하나 | 교전 신호/대기 신호 관련 state 테스트 실패 |
| `src/decide/targeting.cpp` 의 제외 조건 하나 | Hunter/엔진 테스트 실패 |
| `src/decide/pyfmt.cpp` `py_round_int` 의 `std::nearbyint` 를 `std::round` 로 | test_decide 4개 실패(실제 확인함: x.5 에서 Python 과 반올림이 달라짐) |
```bash
cmake --build build -j6 --target test_state test_decide && build/test_state && build/test_decide   # 실패한 테스트 이름·값이 출력된다
```
- [ ] 실패 메시지를 읽고 "이 코드가 없으면 앱에서 무슨 일이 생기는지" 를 한 문장으로 적었다.
- [ ] 되돌린 뒤 전체 테스트 통과를 다시 확인했다.

## 실습 5. 계층 규칙 위반을 직접 만들어 보기 — 02 문서 뒤
1. `src/decide/hunter.cpp` 맨 위 include 아래에 `#include "state/world.hpp"` 한 줄을 넣는다.
2. `cmake -DSOURCE_DIR=. -P tools/check_layers.cmake` 실행 → 위반 메시지를 읽는다.
3. 그 줄을 지우고 다시 실행해 통과를 확인한다.
- [ ] 판단 계층이 상태 계층 헤더를 왜 include 하면 안 되는지(그럼 무엇으로 상태를 받는지) 말할 수 있다.

## 실습 6. 시퀀스 검증 — 단계 10 뒤
1. `포만감.json` 을 열어 단계들을 읽는다(README §11 의 명령 표와 대조).
2. `tests/common/test_sequence.cpp` 에서 "거부되는 시퀀스" 테스트를 찾아, 어떤 규칙(wait 필수, 좌표 범위 등) 때문에 거부되는지 `common/sequence.cpp` `validate_sequence` 에서 확인한다.
- [ ] 버튼 번호(1=오른쪽) → HID 비트(1=왼쪽) 변환 위치를 찾았다.

## 실습 7. 판단 계층을 시간으로 움직이기 — 단계 5 뒤
1. `tests/decide/engine_fixture.hpp` 의 `tick`·`finish` 를 읽는다.
2. `tests/decide/test_hunter.cpp` 에서 우클릭이 제출되는 테스트 하나를 골라, 몇 번의 Tick 뒤에 `SubmitSequence` 가 나오는지 따라간다.
3. Debug 빌드로 그 테스트를 gdb 에서 실행하고 `Hunter::tick` 에 중단점을 건다(02 문서 §5.5).
- [ ] 실제로 기다리지 않고 Tick 만으로 0.9~1.1초 간격을 테스트하는 방법을 설명할 수 있다.

## 실습 8. 끝-끝 통합 테스트 읽기 — 단계 11 뒤
```bash
build/test_app --list-tests
build/test_app "a live capture*"
```
- `tests/app/test_app.cpp` 에서 FIFO 로 실시간 캡처를 흉내 내는 부분과 가짜 송신기 `Sender` 를 찾는다.
- [ ] 이 테스트가 운영 조립(`App`)을 그대로 쓴다는 것의 의미를 설명할 수 있다.

## 실습 9. 확장 설계 읽기 (졸업 과제)
거절 14 처리(패킷 신호 → 사진 → 후처리 → 공지 시퀀스 입력)는 "패킷으로 시퀀스를 실행하는" 기능의 실제 예다.
1. `DecisionEngine::handle_rejected`·`advance_rejection_workflow` 를 읽고 "어느 계층에 무엇이 있는지" 를 [ARCHITECTURE.md §14](../ARCHITECTURE.md) 확장 가이드와 대조한다.
2. 이 흐름이 쓰는 메시지가 어느 `messages/*.hpp` 에 있고, 누가 publish/subscribe 하는지 표로 적는다.
3. ARCHITECTURE.md §14 "입력을 추가할 때 지킬 것" 이 이 흐름에서 어떻게 지켜지는지(`InputKind`·`request_input`) 확인한다.
- [ ] 코드를 쓰지 않고도 새 기능이 어느 파일들을 건드릴지 목록으로 만들 수 있다.

---

### ✅ 실습 체크리스트 요약
- [ ] 0 준비  - [ ] 1 버스  - [ ] 2 패킷  - [ ] 3 상태  - [ ] 4 깨 보기  - [ ] 5 계층 규칙
- [ ] 6 시퀀스  - [ ] 7 판단·시간  - [ ] 8 통합  - [ ] 9 확장 설계
