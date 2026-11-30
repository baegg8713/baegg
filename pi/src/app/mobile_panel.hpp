#pragma once

#include <memory>
#include <string>
#include "bus/bus.hpp"

namespace pi::app {
class MobilePanel {
public:
    virtual ~MobilePanel() = default;
    static std::unique_ptr<MobilePanel> open(bus::Bus& bus, const std::string& root,
                                              const std::string& config_dir);
};
}
