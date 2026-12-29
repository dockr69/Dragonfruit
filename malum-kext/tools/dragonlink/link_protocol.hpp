// SPDX-License-Identifier: MIT
#pragma once
/* What the menu bar item (dragonlink-menu.mm) and its root service (dragonlinkd.cpp) say to each other, one exchange a
 * connection: the client sends one of kCommands and a newline, the service answers with the exit status, a newline and
 * what malum-share printed. The service passes on nothing else: no argument comes from the client. */
#include <array>
#include <cstdlib>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace dragonlink {

inline constexpr const char *kSocket = "/var/run/dragonlink.sock";
inline constexpr size_t kMaxRequest = 32, kMaxAnswer = 16384;

struct Command {
    std::string_view name;
    std::array<const char *, 3> args; /* malum-share's; nullptr ends them */
    bool admin;                       /* changes the network: only for administrators */
};
inline constexpr Command kCommands[] = {
    {"status", {"status", nullptr, nullptr}, false},
    {"bridge on", {"bridge", "on", nullptr}, true},
    {"bridge off", {"bridge", "off", nullptr}, true},
    {"wifi on", {"wifi", "on", "36"}, true}, /* 5 GHz: needs malum_q8b_wifi_country */
    {"wifi off", {"wifi", "off", nullptr}, true},
};
/* The command of a whole request line, newline included, or nullptr. */
inline const Command *find_command(std::string_view request) {
    for (const Command &c : kCommands)
        if (request.size() == c.name.size() + 1 && request.back() == '\n' && request.starts_with(c.name))
            return &c;
    return nullptr;
}
/* The user at the screen may ask, and root. `console`: the owner of /dev/console, root while nobody is logged in. */
inline constexpr bool may_ask(unsigned peer, unsigned console) {
    return peer == 0 || peer == console;
}

inline constexpr bool may_run(const Command &c, unsigned peer, bool admin) {
    return !c.admin || admin || peer == 0;
}

struct Port {
    std::string name, kind;
    bool link = false, bridged = false;
};
struct Status {
    bool known = false; /* the text had a line about the bridge */
    bool bridge = false;
    std::vector<Port> ports;
    std::string wifi; /* "on", "off", or empty: no access point driver */
    unsigned stations = 0;
};
/* Reads `malum-share status`. Lines it does not know are left out. */
inline Status parse_status(const std::string &text) {
    Status s;
    std::istringstream lines(text);
    std::vector<std::string> members;
    for (std::string line; std::getline(lines, line);) {
        std::istringstream in(line);
        std::string a, b, c;
        in >> a >> b;
        if (a == "bridge" && (b == "off" || b == "on:")) {
            s.known = true;
            s.bridge = b == "on:";
            while (in >> c)
                members.push_back(c);
        } else if (a == "wifi" && (b == "on:" || b == "off:")) {
            s.wifi = b.substr(0, b.size() - 1);
            in >> s.stations;
        } else if (in >> c && c.starts_with("link=")) {
            s.ports.push_back({a, b, c == "link=yes", false});
        }
    }
    for (Port &p : s.ports)
        for (const std::string &m : members)
            p.bridged |= p.name == m;
    return s;
}
/* The board's heat, as the driver publishes it (malum-kext/q8b_sensors.hpp): 1/10 degrees C and percent, -1 for what is
 * not there. Empty: nothing to show. */
inline std::string heat_line(long long deci, long long fan) {
    std::string s;
    if (deci > 0 && deci < 1500) s = std::to_string((deci + 5) / 10) + " °C";
    if (fan >= 0 && fan <= 100) s += (s.empty() ? "Fan " : ", fan ") + std::to_string(fan) + " %";
    return s;
}
/* The service's answer: false when it is not one. */
inline bool split_answer(const std::string &answer, int &status, std::string &text) {
    const size_t end = answer.find('\n');
    if (end == 0 || end == std::string::npos || end > 3) return false;
    for (size_t i = 0; i < end; ++i)
        if (answer[i] < '0' || answer[i] > '9') return false;
    status = std::atoi(answer.c_str());
    text = answer.substr(end + 1);
    return true;
}

} // namespace dragonlink
