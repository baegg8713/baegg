/*
 * [파일 개요] src/bus/bus.hpp — 앱 전체의 "신경망"인 메시지 버스
 *
 * (앱으로서 설명)
 *   pi_app 은 여러 계층(캡처 → 패킷 해석 → 상태 → 판단 → HID, 화면 수신 → 영상 판독, UI, 저장)으로 나뉘어 있다.
 *   이 계층들은 서로의 클래스를 직접 부르지 않고, 오직 이 Bus 에 메시지(src/messages/ 아래 .hpp 의 struct)를
 *   publish(보내기) / subscribe(받기) 해서만 대화한다. 예를 들어 캡처 adapter 가 CapturedPacket 을 publish 하면
 *   PacketInterpreter 가 그것을 subscribe 해 두었다가 받아서 PacketEvent 를 다시 publish 하는 식이다.
 *   App(src/app/app.cpp)이 Bus 하나를 만들고 모든 부품에 참조로 나눠 준다. 엔진 스레드가 10ms 마다 dispatch 를 돌린다.
 *
 * (개발지식을 위한 설명)
 *   - 발행/구독(Publish-Subscribe) 패턴 + 이벤트 큐. 보내는 쪽은 받는 쪽이 누구인지 모른다(느슨한 결합).
 *     그래서 테스트에서 한 계층만 버스에 붙이고 입력 메시지를 넣어 출력 메시지를 확인할 수 있다(아래 Recorder).
 *   - 스레드 모델: publish 는 여러 스레드(캡처 스레드, 화면 스레드 등)에서 불리므로 큐를 mutex 로 보호한다.
 *     handler 실행은 dispatch 를 부르는 한 스레드(엔진 스레드)에서만 일어나므로, 각 계층의 내부 상태에는 락이 없어도 된다.
 *     이것이 "단일 스레드 이벤트 루프(actor 와 비슷한)" 설계의 핵심 장점이다.
 *   - 조건 변수(condition_variable)로 큐가 비었을 때 엔진 스레드가 CPU 를 쓰지 않고 잠든다(바쁜 대기 방지).
 *
 * (언어/문법 설명)
 *   - 템플릿 멤버 함수(subscribe<M>, publish<M>)로 "메시지 타입마다" 다른 함수를 컴파일러가 만들어 준다.
 *   - std::type_index(typeid(M)) 로 타입 자체를 맵의 키로 쓴다(런타임 타입 정보, RTTI).
 *   - 타입 소거(type erasure): 서로 다른 타입의 메시지를 한 큐에 넣으려고 shared_ptr<void> 와 const void* 로 감추고,
 *     handler 를 등록할 때 람다 안에서 static_cast<const M*> 로 원래 타입을 되찾는다.
 */
// Bus 는 계층 사이를 잇는 유일한 통로인 타입별 메시지 버스입니다.
// 계층이 서로의 객체·멤버를 직접 부르지 않고 메시지만 주고받게 해, 한 계층을 바꾸거나 떼어 내도 다른 계층이 컴파일·동작에 영향을 받지 않게 합니다.
//
// 규칙
// - subscribe 는 조립(app) 단계에서만 부른다. dispatch 가 시작된 뒤 구독을 바꾸지 않는다(락 없이 handler 표를 읽는다).
// - publish 는 어느 스레드에서 불러도 된다(큐에 넣기만 한다). 메시지는 값으로 복사되어 들어간다.
// - handler 는 dispatch 를 부른 스레드(엔진 스레드 하나)에서만 실행된다. 그래서 계층 내부 상태에는 락이 필요 없다.
//   외부 경계(adapter)의 handler 는 오래 막지 말고 자기 스레드의 큐로 넘겨야 한다.
// - 처리 순서는 publish 순서(FIFO)다. handler 안에서 publish 한 메시지는 큐 뒤에 붙고 같은 dispatch 안에서 처리된다.
#pragma once  // (언어/문법 설명) 이 헤더가 한 번역 단위에서 여러 번 include 되어도 한 번만 처리하게 하는 지시어(include guard 대용).

#include <chrono>              // (언어/문법 설명) std::chrono::milliseconds 같은 시간 단위 타입.
#include <condition_variable>  // (언어/문법 설명) 스레드를 재우고 깨우는 도구 std::condition_variable.
#include <cstddef>             // (언어/문법 설명) std::size_t(부호 없는 크기 타입).
#include <deque>               // (언어/문법 설명) 앞뒤로 넣고 빼기가 빠른 양방향 큐. FIFO 큐로 쓴다.
#include <functional>          // (언어/문법 설명) std::function: 어떤 호출 가능한 것(람다·함수)이든 담는 상자.
#include <memory>              // (언어/문법 설명) std::shared_ptr / std::make_shared(참조 계수 스마트 포인터).
#include <mutex>               // (언어/문법 설명) std::mutex, std::lock_guard, std::unique_lock.
#include <typeindex>           // (언어/문법 설명) std::type_index: typeid 결과를 맵의 키로 쓸 수 있게 감싼 것.
#include <unordered_map>       // (언어/문법 설명) 해시 테이블 기반 맵.
#include <utility>             // (언어/문법 설명) std::move.
#include <vector>

namespace pi::bus {  // (언어/문법 설명) C++17 중첩 네임스페이스 축약 문법. namespace pi { namespace bus { 와 같다.

/*
 * (앱으로서 설명)
 *   Bus 객체는 App 이 단 하나 만든다. 모든 계층 클래스(PacketInterpreter, StateModel, DecisionEngine, adapter 들, UI)가
 *   생성자에서 bus.subscribe<메시지>(...) 로 받을 메시지를 등록하고, 동작 중에 bus.publish(메시지) 로 결과를 내보낸다.
 *   엔진 스레드(App::start 가 만든 스레드)는 "bus.wait → bus.dispatch" 를 반복하며 handler 를 실행한다.
 *
 * (개발지식을 위한 설명)
 *   - handlers_ 는 "메시지 타입 → handler 목록" 표다. 조립이 끝난 뒤에는 읽기만 하므로 락이 없다(읽기 전용 공유 데이터는 안전).
 *   - queue_ 는 여러 스레드가 동시에 넣으므로 mutex_ 로 보호한다. dispatch 는 락을 잡은 채 handler 를 부르지 않는다.
 *     (락을 쥔 채 handler 를 부르면 handler 안의 publish 가 같은 락을 다시 잡으려 해 교착(deadlock)된다.)
 *   - 복사 금지: Bus 를 복사하면 큐와 handler 표가 둘로 갈라져 메시지가 엉뚱한 곳으로 간다. 그래서 복사를 컴파일 단계에서 막는다.
 *
 * (언어/문법 설명)
 *   - "= default" 는 컴파일러가 만드는 기본 구현을 쓰라는 뜻, "= delete" 는 그 함수를 아예 없애 호출하면 컴파일 오류가 나게 한다.
 */
class Bus {
public:
    Bus() = default;                                // (언어/문법 설명) 기본 생성자를 컴파일러 기본 구현으로.
    Bus(const Bus&) = delete;                       // (언어/문법 설명) 복사 생성자 삭제 → Bus b2 = b1; 이 컴파일 오류.
    Bus& operator=(const Bus&) = delete;            // (언어/문법 설명) 복사 대입 연산자 삭제 → b2 = b1; 이 컴파일 오류.

    /*
     * (앱으로서 설명)
     *   예: StateModel 생성자에서 bus.subscribe<msg::PacketEvent>([this](const msg::PacketEvent& e){ on_packet(e); });
     *   이렇게 등록하면 누군가 PacketEvent 를 publish 할 때마다 엔진 스레드에서 on_packet 이 불린다.
     *
     * (개발지식을 위한 설명)
     *   같은 타입에 handler 가 여러 개면 등록 순서(= App 의 조립 순서)대로 불린다. 그래서 조립 순서가 곧 처리 순서다.
     *
     * (언어/문법 설명)
     *   - template <class M>: M 은 호출할 때 정해지는 타입 매개변수. subscribe<msg::Tick>(...) 처럼 쓴다.
     *   - 람다 [handler = std::move(handler)] 는 "초기화 캡처"(C++14). 바깥 handler 를 람다 안으로 이동(move)시켜 보관한다.
     *   - 저장되는 람다는 const void* 를 받는다. 모든 타입의 handler 를 같은 Handler 타입으로 한 vector 에 넣기 위해서다.
     *     호출될 때 static_cast<const M*> 로 원래 타입 포인터로 되돌린 뒤 * 로 역참조해 원래 handler 에 참조로 넘긴다.
     *   - handlers_[key] : unordered_map 의 operator[] 는 키가 없으면 빈 vector 를 새로 만들어 준다.
     */
    // subscribe 는 메시지 타입 M 의 handler 를 등록합니다.
    // 계층은 생성자에서 자기가 받을 메시지만 등록하므로, 무엇에 의존하는지가 생성자 한 곳에 드러납니다.
    template <class M>
    void subscribe(std::function<void(const M&)> handler) {
        handlers_[std::type_index(typeid(M))].push_back(
            [handler = std::move(handler)](const void* message) { handler(*static_cast<const M*>(message)); });
    }

    /*
     * (앱으로서 설명)
     *   캡처 스레드, 화면 수신 스레드, HID 실행 스레드, UI 스레드 등 어디서든 결과를 엔진 스레드로 넘길 때 쓴다.
     *   publish 자체는 handler 를 부르지 않고 큐에 넣기만 하므로 매우 빠르다.
     *
     * (개발지식을 위한 설명)
     *   - 생산자-소비자(producer-consumer) 큐. 락은 큐에 넣는 짧은 구간({ } 블록)만 잡고, 락을 푼 뒤에 notify_one 으로 깨운다.
     *     (락을 쥔 채 깨우면 깬 스레드가 바로 다시 락에서 막히는 불필요한 문맥 전환이 생길 수 있다.)
     *   - 메시지를 shared_ptr 로 한 번 힙에 올려 두면, 큐에서 꺼낼 때 복사 없이 포인터만 옮긴다.
     *
     * (언어/문법 설명)
     *   - 매개변수 M message 는 "값으로 받기". 호출자가 임시 객체를 넘기면 이동, 변수를 넘기면 복사된다.
     *   - std::make_shared<M>(std::move(message)): 힙에 M 을 만들고 shared_ptr<M> 을 돌려준다. std::move 는 "이 값은 더 안 쓰니 자원을 가져가도 된다"는 표시.
     *   - shared_ptr<M> 은 shared_ptr<void> 로 암시적 변환된다. 이때도 삭제자는 원래 M 의 소멸자를 기억한다(그래서 메모리가 올바르게 해제된다).
     *   - std::lock_guard lock(mutex_): 생성 때 lock, 블록을 벗어날 때 소멸자에서 unlock(RAII). C++17 클래스 템플릿 인자 추론(CTAD)으로 <std::mutex> 를 생략.
     *   - Envelope{...}: 집합체(aggregate) 초기화. 멤버 선언 순서대로 값을 채운다.
     */
    // publish 는 메시지를 큐 끝에 넣고 dispatch 를 기다리는 스레드를 깨웁니다.
    // 받는 쪽이 없어도 오류가 아니다(그 계층이 빠진 조립·테스트에서도 보내는 쪽이 그대로 동작하게).
    template <class M>
    void publish(M message) {
        auto holder = std::make_shared<M>(std::move(message));  // (언어/문법 설명) auto: 오른쪽 식의 타입(shared_ptr<M>)으로 추론.
        {  // (언어/문법 설명) 블록 범위를 만들어 lock 의 수명을 여기까지로 줄인다.
            std::lock_guard lock(mutex_);
            queue_.push_back(Envelope{std::type_index(typeid(M)), std::move(holder)});
            published_++;
        }
        wake_.notify_one();  // (개발지식을 위한 설명) wait 중인 엔진 스레드 하나를 깨운다.
    }

    // dispatch 는 큐가 빌 때까지 메시지를 꺼내 handler 를 부르고, 처리한 개수를 돌려줍니다.
    // handler 가 끝없이 서로를 부르는 실수가 엔진을 멈추지 않게 한 번에 limit 개까지만 처리한다.
    std::size_t dispatch(std::size_t limit = 100000);  // (언어/문법 설명) 기본 인자: 인자를 생략하면 100000 이 들어간다. 기본값은 선언에만 쓴다.

    // wait 는 큐에 메시지가 생기거나 timeout 이 지나거나 close 될 때까지 기다립니다.
    // 엔진 루프가 바쁜 대기 없이 잠들게 하려고 존재한다. 반환: 메시지가 있으면 true.
    bool wait(std::chrono::milliseconds timeout);

    // close 는 wait 중인 스레드를 깨우고 이후 wait 가 바로 돌아가게 합니다.
    // 종료할 때 엔진 루프가 timeout 까지 기다리지 않게 한다.
    void close();
    bool closed() const;  // (언어/문법 설명) 끝의 const: 이 멤버 함수는 객체 상태를 바꾸지 않는다는 약속. const Bus& 로도 부를 수 있다.

    // pending 은 아직 처리하지 않은 메시지 수입니다(테스트·진단용).
    std::size_t pending() const;

private:
    /*
     * (개발지식을 위한 설명) Envelope(봉투) 는 "어떤 타입인지 + 내용물 포인터" 쌍이다. 큐에는 이 봉투만 들어간다.
     * (언어/문법 설명) shared_ptr<void> 는 타입을 잊은 소유 포인터. 타입 정보는 type 필드가 따로 들고 있다.
     */
    struct Envelope {
        std::type_index type;
        std::shared_ptr<void> message;
    };
    using Handler = std::function<void(const void*)>;  // (언어/문법 설명) using 별칭: 긴 타입에 짧은 이름을 붙인다(typedef 의 현대식).

    std::unordered_map<std::type_index, std::vector<Handler>> handlers_;  // (개발지식을 위한 설명) 메시지 타입 → handler 목록. 조립 뒤 읽기 전용.
    mutable std::mutex mutex_;  // (언어/문법 설명) mutable: const 멤버 함수(closed, pending) 안에서도 lock 할 수 있게 한다.
    std::condition_variable wake_;  // (개발지식을 위한 설명) 큐에 메시지가 생겼음을 엔진 스레드에 알리는 초인종.
    std::deque<Envelope> queue_;    // (개발지식을 위한 설명) FIFO 메시지 큐. 상한이 없다(ARCHITECTURE §4, 캡처는 역압으로 따로 묶는다).
    std::size_t published_ = 0;     // (언어/문법 설명) 기본 멤버 초기화자(C++11): 생성자에서 따로 안 채워도 0 으로 시작.
    bool closed_ = false;
};

/*
 * (앱으로서 설명)
 *   운영 코드에서는 쓰지 않고 tests/ 에서만 쓴다. 예: bus::Recorder<msg::StateChanged> rec(bus); 를 만들고
 *   입력을 publish → bus.dispatch() → rec.last() 로 계층이 내보낸 결과를 확인한다.
 *
 * (개발지식을 위한 설명)
 *   테스트 대역(test double) 중 "spy" 에 해당한다. mock 라이브러리 없이도 출력 메시지를 관찰할 수 있다.
 *   주의: this 를 캡처하므로 Recorder 는 Bus 가 dispatch 하는 동안 살아 있어야 한다(먼저 소멸하면 댕글링 포인터).
 *
 * (언어/문법 설명)
 *   - 클래스 템플릿: Recorder<M> 은 M 마다 다른 클래스가 된다.
 *   - explicit 생성자: Recorder r = bus; 같은 암시적 변환을 막는다.
 *   - bus.subscribe<M>(...): 템플릿 인자를 명시해야 한다. 람다는 std::function<void(const M&)> 로 변환되는데,
 *     람다 타입에서 M 을 추론할 수 없기 때문이다.
 */
// Recorder 는 테스트가 계층이 내보낸 메시지 M 을 모아 확인하게 하는 도구입니다.
// 계층을 버스에만 붙여 입력 메시지를 넣고 출력 메시지를 보는 방식으로, 다른 계층 없이 단위 테스트하게 한다.
template <class M>
class Recorder {
public:
    explicit Recorder(Bus& bus) {  // (언어/문법 설명) Bus& : 참조. 복사하지 않고 원래 Bus 를 가리킨다.
        bus.subscribe<M>([this](const M& message) { messages.push_back(message); });  // (언어/문법 설명) [this] 캡처: 람다 안에서 멤버(messages)를 쓸 수 있게 한다.
    }
    std::vector<M> messages;

    const M& last() const { return messages.back(); }  // (언어/문법 설명) const 참조 반환: 복사 없이 읽기만 허용. 비어 있으면 back() 은 미정의 동작.
    bool empty() const { return messages.empty(); }
    std::size_t size() const { return messages.size(); }
    void clear() { messages.clear(); }
};

}  // namespace pi::bus
