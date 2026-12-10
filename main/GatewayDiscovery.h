#pragma once

#include <cstdint>
#include <string>

struct Gateway {
    std::string host;
    uint16_t port;
    std::string instance;
    std::string environment;
    bool discovered{false};
};

Gateway discoverGateway();
