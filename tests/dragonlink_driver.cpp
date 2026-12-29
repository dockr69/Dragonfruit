// SPDX-License-Identifier: MIT
/* The menu bar item's protocol: only the listed commands, only for the user at the screen, and the status read back. */
#include "../malum-kext/tools/dragonlink/link_protocol.hpp"

#include <cstdio>

using namespace dragonlink;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::printf("line %d: %s\n", __LINE__, #x);                                                      \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

int main() {
    CHECK(find_command("status\n") && find_command("bridge on\n") && find_command("bridge off\n"));
    CHECK(std::string_view(find_command("bridge off\n")->args[1]) == "off" &&
          !find_command("bridge off\n")->args[2]);
    for (std::string_view bad : {"", "\n", "status", "status\n\n", "status x\n", "bridge on 20\n", "bridge\n",
                                 "Bridge on\n", "wifi on 40\n", "status;id\n", " status\n"})
        CHECK(!find_command(bad));
    for (const Command &c : kCommands)
        CHECK(c.name.size() < kMaxRequest);
    CHECK(may_ask(501, 501) && may_ask(0, 501) && !may_ask(502, 501) && !may_ask(501, 0));

    CHECK(may_run(*find_command("status\n"), 502, false));
    for (std::string_view change : {"bridge on\n", "bridge off\n", "wifi on\n", "wifi off\n"})
        CHECK(!may_run(*find_command(change), 502, false) && may_run(*find_command(change), 501, true) &&
              may_run(*find_command(change), 0, false));

    Status s = parse_status(
        "en4 USB-C link=yes address=no dhcp=yes\nen3 LAN link=yes address=yes dhcp=yes\n"
        "en2 LAN link=no address=no dhcp=yes\nbridge on: en3 en4 ap1\n"
        "wifi on: 2 stations now; joined 3, refused 0 (last status 0), wrong password 0; searches 1\n");
    CHECK(s.known && s.bridge && s.ports.size() == 3 && s.wifi == "on" && s.stations == 2);
    CHECK(s.ports[0].name == "en4" && s.ports[0].kind == "USB-C" && s.ports[0].link && s.ports[0].bridged);
    CHECK(s.ports[1].bridged && !s.ports[2].bridged && !s.ports[2].link);
    s = parse_status("bridge off\n");
    CHECK(s.known && !s.bridge && s.ports.empty() && s.wifi.empty());
    CHECK(!parse_status("").known && !parse_status("malum-share: no\nbridge\n").known);

    CHECK(heat_line(414, 30) == "41 °C, fan 30 %" && heat_line(415, -1) == "42 °C" && heat_line(-1, 0) == "Fan 0 %");
    CHECK(heat_line(-1, -1).empty() && heat_line(4000, 0xffffffffll).empty());

    int status = -1;
    std::string text;
    CHECK(split_answer("0\nbridge off\n", status, text) && status == 0 && text == "bridge off\n");
    CHECK(split_answer("77\n", status, text) && status == 77 && text.empty());
    CHECK(!split_answer("", status, text) && !split_answer("\nx", status, text) &&
          !split_answer("1234\n", status, text) && !split_answer("-1\n", status, text) &&
          !split_answer("0", status, text));
    std::puts("dragonlink: OK");
}
