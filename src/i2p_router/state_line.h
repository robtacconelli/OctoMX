// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-618] The line "state <name=value ...>" the router writes every second (main.cpp, report()) and OctoMX reads
// (i2pmap::Router::fromLine() for the map, I2p::readRouter() for the state). Its words are in this one place, so that
// a test runs a line made here through the reader (tests/i2p/tst_i2p_map.cpp). Plain C++: the router has no Qt.
#pragma once

#include <cstdint>
#include <string>

namespace octomx_i2p {

struct State {
    std::uint64_t routers = 0;           // routers the router knows
    std::uint64_t in = 0, out = 0;       // its own tunnels
    std::uint64_t transit = 0;           // tunnels of others through it
    bool online = false;
    bool clockWrong = false;             // the network says the clock of this computer is off
    const char *net = "unknown";         // how it is reached: ok, firewalled, proxy, unknown
    std::uint64_t down = 0, up = 0;      // bytes per second now
    std::uint64_t passed = 0;            // bytes of others passed on since it started
    std::uint64_t received = 0, sent = 0;   // [limit-617] all bytes of the router since it started
};

inline std::string stateLine(const State &s)
{
    return "state routers=" + std::to_string(s.routers) + " in=" + std::to_string(s.in) + " out=" + std::to_string(s.out)
           + " transit=" + std::to_string(s.transit) + " online=" + (s.online ? "1" : "0") + " clock=" + (s.clockWrong ? "wrong" : "ok")
           + " net=" + s.net + " down=" + std::to_string(s.down) + " up=" + std::to_string(s.up) + " passed=" + std::to_string(s.passed)
           + " received=" + std::to_string(s.received) + " sent=" + std::to_string(s.sent);
}

} // namespace octomx_i2p
