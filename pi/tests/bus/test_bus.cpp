#include <catch2/catch_test_macros.hpp>

#include <string>
#include <thread>

#include "bus/bus.hpp"

namespace {
struct Ping { int value = 0; };
struct Pong { int value = 0; };
}  // namespace

TEST_CASE("Bus delivers published messages to subscribers of that type in order") {
    pi::bus::Bus bus;
    pi::bus::Recorder<Ping> pings(bus);
    bus.publish(Ping{1});
    bus.publish(Ping{2});
    bus.publish(Pong{3});

    REQUIRE(bus.dispatch() == 3);
    REQUIRE(pings.size() == 2);
    CHECK(pings.messages[0].value == 1);
    CHECK(pings.messages[1].value == 2);
}

TEST_CASE("Bus processes messages published from a handler in the same dispatch") {
    pi::bus::Bus bus;
    bus.subscribe<Ping>([&](const Ping& ping) { bus.publish(Pong{ping.value * 10}); });
    pi::bus::Recorder<Pong> pongs(bus);
    bus.publish(Ping{4});

    bus.dispatch();
    REQUIRE(pongs.size() == 1);
    CHECK(pongs.last().value == 40);
}

TEST_CASE("Bus accepts publish from another thread and wakes a waiting dispatcher") {
    pi::bus::Bus bus;
    pi::bus::Recorder<Ping> pings(bus);
    std::thread producer([&] { bus.publish(Ping{7}); });

    REQUIRE(bus.wait(std::chrono::milliseconds(2000)));
    producer.join();
    bus.dispatch();
    REQUIRE(pings.size() == 1);
    CHECK(pings.last().value == 7);
}

TEST_CASE("Bus ignores messages that nobody subscribes to") {
    pi::bus::Bus bus;
    bus.publish(Pong{1});
    CHECK(bus.dispatch() == 1);
    CHECK(bus.pending() == 0);
}
