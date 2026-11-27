# 05. C++ 문법 노트 — 이 코드에 나오는 C++ 를 "어디서 보나" 로 정리

> 우선순위가 가장 낮은 부록이다. 앱·개발 지식을 따라 읽다가 모르는 문법이 나오면 여기서 찾는다.
> 코드 안의 `(언어/문법 설명)` 주석이 실제 설명이다. 이 문서는 "그 문법이 처음 자세히 설명된 파일" 색인이다.
> 이 프로젝트는 **C++20**(`CMakeLists.txt` `CMAKE_CXX_STANDARD 20`)이다.
>
> 태그로 문법만 찾기: `grep -rn "(언어/문법 설명).*variant" src | head`

---

## 1. 기초 (먼저 알아야 할 것)

| 문법 | 한 줄 설명 | 보기 좋은 곳 |
|---|---|---|
| 헤더/소스 분리, `#pragma once` | 선언은 `.hpp`, 정의는 `.cpp`. `#pragma once` 는 같은 헤더를 두 번 include 해도 한 번만 처리 | 모든 `.hpp` |
| `namespace pi::decide { }` | 이름 충돌 방지. C++17 중첩 네임스페이스 한 줄 표기 | 모든 파일 |
| 이름 없는 `namespace { }` | 이 `.cpp` 안에서만 보이는 함수(내부 링크) | `adapters/capture/frame_parse.cpp`, `tools/decode_pcap.cpp` |
| 참조 `T&`, `const T&` | 복사 없이 넘기기 / 읽기 전용으로 넘기기 | 거의 모든 함수 |
| `struct` vs `class` | 기본 접근이 public / private 인 것만 다르다. 메시지는 `struct`(값), 동작 객체는 `class` | `src/messages/*.hpp` vs `src/bus/bus.hpp` |
| 집합체 초기화 `T{a, b}` | 멤버 선언 순서대로 채운다 | `bus/bus.hpp` `Envelope{...}` |
| 지정 초기화 `T{.x = 1}` (C++20) | 멤버 이름으로 채운다 | `tests/state/fixture.hpp` |
| `auto` | 오른쪽 식의 타입으로 추론 | `bus/bus.hpp` `publish` |
| 범위 기반 `for (const auto& x : v)` | 컨테이너 순회 | `tools/decode_pcap.cpp` |
| 기본 인자 | 선언에만 쓴다 | `bus/bus.hpp` `dispatch(limit = 100000)` |

## 2. 클래스와 객체 수명

| 문법 | 한 줄 설명 | 보기 좋은 곳 |
|---|---|---|
| `= default` / `= delete` | 컴파일러 기본 구현 사용 / 함수 금지(복사 금지 등) | `bus/bus.hpp` `Bus(const Bus&) = delete` |
| 생성자 초기화 리스트, 멤버 초기화 순서 | 멤버는 **선언 순서** 로 초기화된다(리스트 순서가 아님) | `decide/decision_engine.hpp`(`port_` 가 `hunter_` 보다 앞), `decide/hunter.hpp` |
| 참조 멤버 | 다른 객체를 소유하지 않고 가리킴. 수명은 바깥이 책임 | `decide/hunter.hpp`, `interpret/packet/monitor_decoder.hpp` `lookup_` |
| `explicit` 생성자 | 암시적 변환 금지 | `tests/app/test_app.cpp` `Probe` 등 |
| 위임 생성자 | 생성자가 다른 생성자를 부른다 | `interpret/vision/frame_interpreter.*` |
| 상속 생성자 `using Base::Base;` | 부모 생성자를 그대로 물려받기 | `decide/errors.hpp` `DecisionError` |
| 가상 함수, 순수 가상 `= 0`, `override`, 가상 소멸자 | 인터페이스와 구현 분리 | `decide/random.hpp`, `decide/input_port.hpp`, `adapters/hid/transport.hpp` |
| RAII | 생성자에서 얻고 소멸자에서 놓는다(락·파일·스레드) | `std::lock_guard` 전반, `adapters/hid/bluez_transport.cpp` |
| PImpl(`struct Impl;` + `unique_ptr<Impl>`) | 헤더에서 구현(SDL·ImGui)을 숨긴다. 소멸자는 `.cpp` 에서 `= default` | `ui/application.hpp` |
| 전방 선언 | 포인터만 쓸 때 헤더 include 없이 이름만 알린다 | `app/app.hpp` |
| C++20 기본 비교 `operator== = default` | 멤버별 비교를 자동 생성 | `decide/targeting.hpp`, `state/character_state.hpp` |

## 3. 표준 라이브러리 타입

| 타입 | 한 줄 설명 | 보기 좋은 곳 |
|---|---|---|
| `std::string`, `std::vector`, `std::deque` | 문자열·가변 배열·양끝 큐 | `bus/bus.hpp`(deque 큐) |
| `std::unordered_map`, `std::map` | 해시 맵 / 정렬 맵. `map::extract` 로 노드 꺼내기 | `bus/bus.hpp` handler 표, `interpret/packet/evidence.cpp`(`extract`) |
| `std::optional<T>` | "값이 없을 수도 있음". `nullopt`, `value_or`, `has_value` | `decide/targeting.cpp`, `adapters/capture/frame_parse.*`, `state/character_state.hpp`(`optional<bool>`) |
| `std::variant<A,B,...>` + `std::get_if` / `holds_alternative` / `std::visit` | 여러 타입 중 하나(합 타입). 사건 종류 표현 | `messages/packet.hpp` `Decoded`, `state/world.cpp`, `ui/inbox.hpp` `InboxItem` |
| `std::span` | 배열 일부를 복사 없이 가리킴 | `interpret/packet/bytes.hpp` |
| `std::tuple`, `std::pair` | 여러 값 묶기. tuple 끼리 `<` 는 사전식 비교 | `decide/battle_camera.cpp` `plan_approach`, `interpret/vision/minimap.cpp` |
| `std::function` | 아무 호출 가능한 것을 담는 함수 객체 | `bus/bus.hpp` `subscribe`, `decide/trace_recorder.hpp` |
| `std::shared_ptr`, `std::unique_ptr`, `make_shared` | 공유 소유 / 단독 소유 스마트 포인터 | `messages/common.hpp` `Bytes`, `app/app.hpp` |
| `unique_ptr<T, 삭제자>` | C 라이브러리 자원을 사용자 삭제자로 해제 | `adapters/hid/bluez_transport.cpp` `Variant` |
| `std::type_index`, `typeid` | 타입을 맵의 키로 | `bus/bus.hpp` |
| `std::filesystem` | 경로·파일 | `adapters/storage/file_util.*`, `tools/decode_pcap.cpp` |
| `std::chrono` | `steady_clock`(단조) vs `system_clock`(벽시계), `milliseconds` | `app/app.cpp`, `messages/clock.hpp` |
| `std::erase_if` (C++20), erase-remove 관용구 | 조건에 맞는 원소 지우기 | `adapters/screen/screen_adapter.cpp`, `adapters/hid/hid_worker.cpp` |
| `std::popcount` (C++20) | 켜진 비트 수 | `interpret/vision/minimap.cpp` |
| `nlohmann::json` | JSON 읽기/쓰기(외부 라이브러리) | `common/sequence.cpp`, `tools/decode_pcap.cpp` |

## 4. 이동·람다·템플릿

| 문법 | 한 줄 설명 | 보기 좋은 곳 |
|---|---|---|
| `std::move`, 값으로 받아 이동 | "이 값은 더 안 쓴다, 자원을 가져가라" | `bus/bus.hpp` `publish(M message)` |
| 람다 `[캡처](인자){...}` | 이름 없는 함수 객체. `[this]`, `[&]`, `[=]` | `decide/decision_engine.cpp` 생성자 구독, `ui/model.cpp` |
| 초기화 캡처 `[h = std::move(h)]` (C++14) | 람다 안으로 값을 옮겨 보관 | `bus/bus.hpp` `subscribe`, `adapters/capture/capture_adapter.cpp` |
| 제네릭 람다 `[](const auto& x)` | 인자 타입을 템플릿처럼 | `ui/model.cpp` `std::visit`, `adapters/hid/hid_worker.cpp` |
| 즉시 실행 람다 `[&]{ ... }()` | 복잡한 초기화를 식 하나로 | `common/sequence.cpp`, `interpret/vision/minimap.cpp` |
| 캡처 없는 람다 → C 함수 포인터 | C 라이브러리 콜백에 넘길 수 있다 | `adapters/hid/bluez_transport.cpp` `export_object` |
| 함수 템플릿 / 클래스 템플릿 | 타입 매개변수 | `bus/bus.hpp` `subscribe<M>`, `Recorder<M>`, `tests/app/test_app.cpp` `Probe<M>` |
| 타입 지우기(type erasure) | 서로 다른 `M` 의 handler 를 `void*` 를 받는 하나의 타입으로 저장 | `bus/bus.hpp` |
| CTAD (C++17) | `std::lock_guard lock(m)` 처럼 템플릿 인자 생략 | `bus/bus.hpp`, `adapters/capture/capture_adapter.cpp` |

## 5. 제어 흐름과 식

| 문법 | 한 줄 설명 | 보기 좋은 곳 |
|---|---|---|
| 구조적 바인딩 `auto [a, b] = ...` (C++17) | pair/tuple/struct 를 이름으로 풀기 | `common/sequence.cpp`, `decide/pyfmt.cpp`(`to_chars`), `ui/views.cpp` |
| `if (init; cond)` (C++17) | if 안에서만 쓰는 변수 | `state/world.cpp`, `common/sequence.cpp` |
| `constexpr`, `inline constexpr` | 컴파일 시간 상수, 헤더에 둬도 하나로 합쳐지는 상수 | `state/constants.hpp`, `common/screen_geometry.hpp` |
| `static_assert` | 컴파일 시간 검사 | `messages/packet.hpp`(256 < 4096) |
| 함수 안 `static` 지역 변수 | 처음 한 번만 초기화(스레드 안전 보장) | `interpret/packet/cp949.cpp` |
| 예외 `throw`/`try`/`catch`, catch 순서 | 파생 예외를 먼저 잡는다. 예외를 "중단 신호" 로 쓰기 | `adapters/hid/hid_worker.cpp` `Cancelled`, `decide/errors.hpp` |
| `do { } while (false)` 매크로 | 여러 문장 매크로를 한 문장처럼 | `tests/decide/test_golden.cpp` |
| 비트 연산, 시프트, 엔디언 읽기 | 바이트 → 정수 | `interpret/packet/bytes.hpp`, `adapters/capture/frame_parse.cpp` |
| `__int128` (GCC 확장) | 128비트 정수(오버플로 없는 중간 계산) | `interpret/packet/` |
| 부호 없는 정수 오버플로 | 정의된 동작(모듈로 2^n). SHA-256 이 이용 | `adapters/storage/file_util.cpp` |

## 6. 동시성 라이브러리

| 문법 | 한 줄 설명 | 보기 좋은 곳 |
|---|---|---|
| `std::thread`, `join` | 스레드 생성·종료 대기. 스레드 객체는 이동만 가능 | `app/app.cpp`, `adapters/capture/capture_adapter.cpp` |
| `std::mutex`, `lock_guard`, `unique_lock` | 상호 배제. `unique_lock` 은 condition_variable 과 함께 | `bus/bus.cpp`, `capture_adapter.cpp` |
| `std::condition_variable` `wait`/`wait_until`/`notify_one` | 조건이 될 때까지 잠들기 | `bus/bus.cpp` `wait`, `adapters/hid/hid_worker.cpp` |
| `std::atomic`, `exchange` | 락 없는 플래그·카운터. `exchange` 로 "처음 한 번" | `app/app.hpp`, `adapters/screen/screen_adapter.cpp` |
| `std::promise` / `std::future` | 다른 스레드의 결과(또는 예외)를 받기 | `adapters/hid/hid_worker.cpp` 생성자, `tests/adapters/hid/test_hid_worker.cpp` |

## 7. POSIX·리눅스 API (C++ 는 아니지만 자주 나옴)

`pcap_*`(libpcap), `socket`/`bind`/`listen`/`accept`/`poll`/`recv`(TCP 서버), `pipe`/`sigaction`(시그널), `posix_spawn`/`kill`/`waitpid`(자식 프로세스), `sched_setaffinity`/`sched_getcpu`(CPU 고정), `fsync`/`rename`(원자적 저장), GLib `g_dbus_*`(D-Bus).
보기 좋은 곳: `adapters/` 전체. 각 호출 옆에 `(언어/문법 설명)` 주석이 있다.

---

### ✅ 이 문서 체크리스트
- [ ] `std::variant` + `std::visit` 로 메시지를 처리하는 코드를 한 곳 찾아 직접 설명할 수 있다.
- [ ] `Bus::subscribe` 의 타입 지우기를 한 줄씩 설명할 수 있다.
- [ ] 멤버 초기화 순서가 선언 순서라는 것을 `DecisionEngine` 으로 확인했다.
- [ ] `unique_lock` 이 `lock_guard` 대신 필요한 경우를 안다.
- [ ] PImpl 에서 소멸자를 `.cpp` 에 두는 이유를 안다.
