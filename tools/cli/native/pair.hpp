#pragma once
#include "cli.hpp"
#include <cstddef>
#include <stdint.h>

namespace cli
{
struct PairCard {
    std::string transport, host, alt, user, iroh;
    std::string fingerprint; // SSH SHA256 fingerprint or public TCP pin
    std::string network; // Empty for a fixed host
    uint16_t port{};
    int qr_size{};
    // The QR may encode a secret. Keep the URI and PSK out of the text fields.
    std::vector<uint8_t> qr; // Row-major modules (1 dark, 0 light), no quiet zone

    int version() const { return !iroh.empty() ? 3 : alt.empty() ? 1 : 2; }

    std::string address() const
    {
        auto endpoint = [&](const std::string &name) {
            return (name.find(':') == std::string::npos ? name : "[" + name + "]") +
                   ":" + std::to_string(port);
        };
        return endpoint(host) + (alt.empty() ? "" : " / " + endpoint(alt));
    }
};

std::string ensure_iroh_daemon(int ssh_port);
int pair_command(const Args &args); // Excludes the "pair" subcommand
int pair_gui(const std::vector<PairCard> &cards, std::size_t selected,
             const std::function<bool()> &enroll);
} // namespace cli
