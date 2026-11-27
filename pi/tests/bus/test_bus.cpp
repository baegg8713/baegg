/*
 * [파일 개요] tests/bus/test_bus.cpp
 * (앱으로서 설명) 이 파일은 앱의 "척추"인 메시지 버스(src/bus/bus.hpp)를 검사한다.
 *   패킷 해석·상태·판단·HID·UI 가 모두 이 버스로만 이야기하므로, 버스가 순서를 지키고
 *   다른 스레드의 publish 를 받아 주는지가 앱 전체 동작의 전제다.
 * (개발지식을 위한 설명) 테스트 방식: 진짜 Bus 하나를 만들고 Recorder<M>(받은 메시지를 벡터에 모으는 구독자)를 붙인 뒤
 *   publish → dispatch → Recorder 확인 순서로 본다. 다른 계층 테스트도 모두 이 모양을 따른다(이 파일이 가장 작은 예).
 *   mock 없이 실제 객체로 확인하는 "고전파(classicist)" 테스트 스타일이다.
 * (언어/문법 설명) Catch2 v3 를 쓴다. TEST_CASE("문장") 하나가 테스트 하나이고, main 함수는 Catch2::Catch2WithMain 이 제공한다.
 */
#include <catch2/catch_test_macros.hpp>  // (언어/문법 설명) Catch2 의 TEST_CASE·REQUIRE·CHECK 매크로가 들어 있는 헤더다.

#include <string>
#include <thread>

#include "bus/bus.hpp"

// (언어/문법 설명) 이름 없는 namespace: 안의 이름(Ping·Pong)은 이 .cpp 파일 안에서만 보인다(다른 테스트 파일과 이름 충돌 방지).
// (개발지식을 위한 설명) Ping·Pong 은 테스트 전용 가짜 메시지다. 버스는 타입만 보고 배달하므로 아무 struct 나 메시지가 될 수 있다.
namespace {
struct Ping { int value = 0; };
struct Pong { int value = 0; };
}  // namespace

// (앱으로서 설명) 같은 타입의 구독자에게만, publish 한 순서(FIFO)대로 배달되는지 확인한다(Pong 은 Ping 구독자에게 가지 않는다).
TEST_CASE("Bus delivers published messages to subscribers of that type in order") {
    pi::bus::Bus bus;
    // (개발지식을 위한 설명) Recorder 는 생성자에서 bus.subscribe<Ping> 을 하고 받은 메시지를 messages 벡터에 쌓는 테스트 도구다.
    pi::bus::Recorder<Ping> pings(bus);
    bus.publish(Ping{1});
    bus.publish(Ping{2});
    bus.publish(Pong{3});

    // (언어/문법 설명) REQUIRE 는 실패하면 이 TEST_CASE 를 즉시 멈추고, CHECK 는 실패를 기록하고 계속 진행한다.
    //   뒤 코드가 의미를 잃는 전제(개수 등)는 REQUIRE, 값 비교는 CHECK 로 쓰는 것이 관례다.
    REQUIRE(bus.dispatch() == 3);
    REQUIRE(pings.size() == 2);
    CHECK(pings.messages[0].value == 1);
    CHECK(pings.messages[1].value == 2);
}

// (앱으로서 설명) handler 안에서 publish 한 메시지도 같은 dispatch 호출 안에서 처리됨을 확인한다(엔진 스레드가 한 번 깨어 연쇄 반응을 모두 끝냄).
TEST_CASE("Bus processes messages published from a handler in the same dispatch") {
    pi::bus::Bus bus;
    // (언어/문법 설명) [&] 는 람다가 바깥 지역 변수(bus)를 참조로 잡는다는 뜻이다. 람다가 bus 보다 오래 살면 안 된다.
    bus.subscribe<Ping>([&](const Ping& ping) { bus.publish(Pong{ping.value * 10}); });
    pi::bus::Recorder<Pong> pongs(bus);
    bus.publish(Ping{4});

    bus.dispatch();
    REQUIRE(pongs.size() == 1);
    CHECK(pongs.last().value == 40);
}

// (앱으로서 설명) 캡처·화면·HID 스레드처럼 다른 스레드가 publish 해도 엔진 스레드의 wait 가 깨어나는지 확인한다.
TEST_CASE("Bus accepts publish from another thread and wakes a waiting dispatcher") {
    pi::bus::Bus bus;
    pi::bus::Recorder<Ping> pings(bus);
    // (언어/문법 설명) std::thread 는 생성 즉시 람다를 새 스레드에서 실행한다. join() 하지 않고 파괴되면 프로그램이 종료(std::terminate)된다.
    std::thread producer([&] { bus.publish(Ping{7}); });

    REQUIRE(bus.wait(std::chrono::milliseconds(2000)));
    producer.join();
    bus.dispatch();
    REQUIRE(pings.size() == 1);
    CHECK(pings.last().value == 7);
}

// (앱으로서 설명) 받는 계층이 없는 메시지도 오류 없이 버려진다. 계층 일부만 붙인 테스트·조립이 가능한 이유다.
TEST_CASE("Bus ignores messages that nobody subscribes to") {
    pi::bus::Bus bus;
    bus.publish(Pong{1});
    CHECK(bus.dispatch() == 1);
    CHECK(bus.pending() == 0);
}
