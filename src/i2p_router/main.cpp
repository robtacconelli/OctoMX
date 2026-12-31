// SPDX-License-Identifier: GPL-3.0-or-later
// octomx-i2p: the I2P router OctoMX starts while I2P is on (src/api/i2p_router.cpp), around i2pd's
// libraries. It offers the SAM bridge on 127.0.0.1 and nothing else: no web console, no proxies, no
// control port.
//
// stdin:  i2pd options, one "name=value" per line, an empty line starts the router. Afterwards
//         "transit on|off" and "bandwidth <KB/s>". The end of stdin ends the program, so it never
//         outlives the OctoMX that started it, however that one ended.
// "--check" as an argument: only tells whether it understands the options.
// "--any-client": the SAM bridge lets in every program of this computer, not only the one that started it
//         (for tests by hand; see client_check.h).
// stdout: "sam <port>" once, "state <name=value ...>" every second, "error <text>".
//         [limit-617] state's received= and sent= are all bytes of the router since it started (its own, the
//         tunnels of OctoMX's destinations, and what it passes on for others: passed=)
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "certificates.h"
#include "client_check.h"
#include "state_line.h"

#include "ClientContext.h"
#include "Config.h"
#include "Crypto.h"
#include "FS.h"
#include "I18N.h"
#include "Log.h"
#include "NetDb.hpp"
#include "RouterContext.h"
#include "SAM.h"
#include "Transports.h"
#include "Tunnel.h"
#include "version.h"

namespace {

std::atomic<bool> g_quit{false};
bool g_anyClient = false;

void say(const std::string &line)
{
    std::fputs((line + "\n").c_str(), stdout);
    std::fflush(stdout);
}

void writeCertificates(const std::filesystem::path &dir)
{
    for (const Certificate *c = kCertificates; c->path; ++c) {
        const std::filesystem::path f = dir / c->path;
        std::error_code ec;
        std::filesystem::create_directories(f.parent_path(), ec);
        std::ofstream(f, std::ios::binary | std::ios::trunc) << c->pem;
    }
}

int option(const char *name)
{
    int v = 0;
    i2p::config::GetOption(name, v);
    return v;
}

void setBandwidth(const std::string &kbps)
{
    const int n = std::atoi(kbps.c_str());
    if (n > 0) i2p::context.SetBandwidth(n);
}

// i2pd closes the bridge's port when it is taken: try a few
std::unique_ptr<i2p::client::SAMBridge> openBridge(int *port)
{
    std::random_device rd;
    for (int i = 0; i < 50; ++i) {
        const int p = 20001 + int(rd() % 29000);   // below the range Windows reserves ports in; p - 1 is its UDP port
        try {
            auto b = std::make_unique<i2p::client::SAMBridge>("127.0.0.1", uint16_t(p), uint16_t(p - 1), true);
            b->Start();
            *port = p;
            return b;
        } catch (const std::exception &) {
        }
    }
    return nullptr;
}

void report()
{
    octomx_i2p::State s;   // [maps-618] the words of the line: state_line.h
    switch (i2p::context.GetStatus()) {
    case i2p::eRouterStatusOK: s.net = "ok"; break;
    case i2p::eRouterStatusFirewalled: s.net = "firewalled"; break;
    case i2p::eRouterStatusProxy: s.net = "proxy"; break;
    default: break;
    }
    s.routers = std::uint64_t(i2p::data::netdb.GetNumRouters());
    s.in = std::uint64_t(i2p::tunnel::tunnels.CountInboundTunnels());
    s.out = std::uint64_t(i2p::tunnel::tunnels.CountOutboundTunnels());
    s.transit = std::uint64_t(i2p::tunnel::tunnels.CountTransitTunnels());
    s.online = i2p::transport::transports.IsOnline();
    s.clockWrong = i2p::context.GetError() == i2p::eRouterErrorClockSkew;
    s.down = std::uint64_t(i2p::transport::transports.GetInBandwidth());
    s.up = std::uint64_t(i2p::transport::transports.GetOutBandwidth());
    s.passed = std::uint64_t(i2p::transport::transports.GetTotalTransitTransmittedBytes());
    s.received = std::uint64_t(i2p::transport::transports.GetTotalReceivedBytes());   // [limit-617]
    s.sent = std::uint64_t(i2p::transport::transports.GetTotalSentBytes());
    say(octomx_i2p::stateLine(s));
}

void readCommands()
{
    std::string line;
    while (!g_quit && std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "transit on") i2p::context.SetAcceptsTunnels(true);
        else if (line == "transit off") i2p::context.SetAcceptsTunnels(false);
        else if (line.rfind("bandwidth ", 0) == 0) setBandwidth(line.substr(10));
        else if (line == "quit") break;
    }
    g_quit = true;
    // a stop that hangs must not leave the program behind
    std::this_thread::sleep_for(std::chrono::seconds(8));
    std::_Exit(0);
}

} // namespace

// called by the SAM bridge for every connection (the change to i2pd in CMakeLists.txt)
namespace i2p::client {
bool SAMClientAllowed(const boost::asio::ip::tcp::endpoint &from, const boost::asio::ip::tcp::endpoint &to)
{
    if (g_anyClient) return true;
    const auto loopback = boost::asio::ip::address_v4::loopback();   // exactly 127.0.0.1 on both ends
    return from.address() == boost::asio::ip::address(loopback) && to.address() == boost::asio::ip::address(loopback)
           && clientcheck::fromParent(from.port(), to.port());
}
} // namespace i2p::client

int main(int argc, char **argv)
{
#ifndef _WIN32
    // [macsafe-618] as OctoMX (mx::ignoreBrokenPipe): a socket or pipe whose other end is gone fails a write instead of
    // ending the program; when OctoMX is gone the end of stdin ends it (readCommands)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--any-client") g_anyClient = true;
    if (argc > 1 && std::string(argv[1]) == "--version") {
        say(std::string("octomx-i2p, i2pd ") + VERSION + ", " + OpenSSL_version(OPENSSL_VERSION));
        return 0;
    }
    std::vector<std::string> args{"octomx-i2p"};
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        args.push_back("--" + line);
    }
    if (!std::cin) return 0;   // OctoMX went away before it started the router

    for (const char *off : {"http.enabled", "httpproxy.enabled", "socksproxy.enabled", "sam.enabled", "bob.enabled", "i2cp.enabled",
                            "i2pcontrol.enabled", "upnp.enabled", "nettime.enabled"})
        args.push_back(std::string("--") + off + "=false");
    args.push_back("--reseed.verify=true");
    std::vector<char *> av;
    for (std::string &a : args) av.push_back(a.data());

    try {
        i2p::config::Init();
        i2p::config::ParseCmdline(int(av.size()), av.data());
        i2p::config::Finalize();
        if (argc > 1 && std::string(argv[1]) == "--check") {
            say("options ok");
            return 0;
        }
        std::string dataDir;
        i2p::config::GetOption("datadir", dataDir);
        if (dataDir.empty()) {
            say("error no data folder");
            return 2;
        }
        i2p::fs::DetectDataDir(dataDir, false);
        i2p::fs::Init();
        i2p::fs::SetCertsDir("");
        writeCertificates(std::filesystem::path(dataDir) / "certificates");

        // the log could hold addresses of other people: only what is fatal, on stderr, nothing on the disk
        i2p::log::Logger().SetLogLevel(std::getenv("MX_I2P_LOG") ? std::getenv("MX_I2P_LOG") : "critical");
        i2p::log::Logger().SendTo(std::shared_ptr<std::ostream>(&std::cerr, [](std::ostream *) {}));

        bool precomputation = false;
        i2p::config::GetOption("precomputation.elgamal", precomputation);
        i2p::crypto::InitCrypto(precomputation);
        i2p::transport::InitAddressFromIface();
        i2p::context.SetNetID(option("netid"));
        bool reserved = true;
        i2p::config::GetOption("reservedrange", reserved);
        i2p::transport::transports.SetCheckReserved(reserved);
        i2p::context.Init();
        i2p::transport::InitTransports();
        i2p::context.SetFloodfill(false);
        bool noTransit = false;
        i2p::config::GetOption("notransit", noTransit);
        i2p::context.SetAcceptsTunnels(!noTransit);
        uint32_t transit = 0;
        i2p::config::GetOption("limits.transittunnels", transit);
        i2p::tunnel::tunnels.SetMaxNumTransitTunnels(std::max<uint32_t>(2, transit));
        std::string bandwidth;
        i2p::config::GetOption("bandwidth", bandwidth);
        setBandwidth(bandwidth);
        i2p::context.SetShareRatio(option("share"));
        i2p::i18n::SetLanguage("english");

        i2p::log::Logger().Start();
        i2p::data::netdb.Start();
        bool ntcp2 = true, ssu2 = true;
        i2p::config::GetOption("ntcp2.enabled", ntcp2);
        i2p::config::GetOption("ssu2.enabled", ssu2);
        i2p::transport::transports.Start(ntcp2, ssu2);
        if (!i2p::transport::transports.IsBoundSSU2() && !i2p::transport::transports.IsBoundNTCP2()) {
            say("error the I2P router could not open its network port");
            std::_Exit(3);
        }
        i2p::tunnel::tunnels.Start();
        i2p::context.Start();
        i2p::client::context.Start();
        int port = 0;
        auto sam = openBridge(&port);
        if (!sam) {
            say("error no free port for the SAM bridge");
            std::_Exit(3);
        }
        std::thread(readCommands).detach();
        say("sam " + std::to_string(port));
        while (!g_quit) {
            report();
            for (int i = 0; i < 10 && !g_quit; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        sam->Stop();
        i2p::client::context.Stop();
        i2p::context.Stop();
        i2p::tunnel::tunnels.Stop();
        i2p::transport::transports.Stop();
        i2p::data::netdb.Stop();
        i2p::crypto::TerminateCrypto();
        i2p::log::Logger().Stop();
    } catch (const std::exception &e) {
        say(std::string("error ") + e.what());
        std::_Exit(3);
    }
    std::_Exit(0);   // the command thread still reads stdin
}
