#include <catch2/catch_test_macros.hpp>

#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

TEST_CASE("Message headers compile together and are value types") {
    pi::msg::PacketEvent event;
    event.decoded = pi::msg::CombatMode{0x10, true};
    pi::msg::PacketEvent copy = event;
    CHECK(std::get<pi::msg::CombatMode>(copy.decoded).combat);
    CHECK(std::string(pi::msg::phase_text(pi::msg::Phase::Battle)) == "전투");
}
