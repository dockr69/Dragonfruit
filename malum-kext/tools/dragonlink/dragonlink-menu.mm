// SPDX-License-Identifier: MIT
/* dragonlink-menu: the item beside the clock. Shows the network ports, the board's temperature and fan, the bridge and
 * the board's own Wi-Fi, and turns the last two on and off. No rights of its own: dragonlinkd does the work. */
#import <AppKit/AppKit.h>
#import <IOKit/IOKitLib.h>

#include "link_protocol.hpp"

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

/* One exchange with the service; false: it is not there, or did not answer. */
static bool ask(const std::string &command, int &status, std::string &text) {
    sockaddr_un at{};
    at.sun_family = AF_UNIX;
    strlcpy(at.sun_path, dragonlink::kSocket, sizeof(at.sun_path));
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    const timeval limit{60, 0}; /* longer than the service waits for the tool */
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    const std::string line = command + "\n";
    std::string answer;
    if (!connect(fd, reinterpret_cast<const sockaddr *>(&at), sizeof(at)) &&
        write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size())) {
        char part[1024];
        for (ssize_t n;
             answer.size() <= dragonlink::kMaxAnswer + 4 && (n = read(fd, part, sizeof(part))) > 0;)
            answer.append(part, static_cast<size_t>(n));
    }
    close(fd);
    return dragonlink::split_answer(answer, status, text);
}

/* A number the driver keeps on IOResources; -1: there is none. */
static long long sensor(CFStringRef key) {
    const io_service_t at = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOResources"));
    if (!at) return -1;
    id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(at, key, kCFAllocatorDefault, 0));
    IOObjectRelease(at);
    return [value isKindOfClass:NSNumber.class] ? [value longLongValue] : -1;
}

@interface LinkItem : NSObject <NSApplicationDelegate, NSMenuDelegate>
@end
@implementation LinkItem {
    NSStatusItem *_item;
    NSMenu *_menu;
    dispatch_queue_t _work;
    dragonlink::Status _now;
    NSString *_problem;
    BOOL _busy;
}
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    _work = dispatch_queue_create("dragonlink.ask", DISPATCH_QUEUE_SERIAL);
    _item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    _menu = [NSMenu new];
    _menu.autoenablesItems = NO;
    _menu.delegate = self;
    _item.menu = _menu;
    [self show];
    [self refresh];
    NSTimer *t = [NSTimer scheduledTimerWithTimeInterval:15
                                                  target:self
                                                selector:@selector(refresh)
                                                userInfo:nil
                                                 repeats:YES];
    t.tolerance = 5;
}
- (void)menuWillOpen:(NSMenu *)menu {
    [self refresh];
}
- (void)refresh {
    if (!_busy) [self send:"status"];
}
/* Asks the service, and for the status after a change. */
- (void)send:(std::string)command {
    dispatch_async(_work, ^{
      int status = 0, first = 0;
      std::string text, said;
      bool ok = ask(command, status, text);
      if (ok && command != "status") {
          first = status, said = text;
          ok = ask("status", status, text);
      }
      const dragonlink::Status now = ok && !status ? dragonlink::parse_status(text) : dragonlink::Status{};
      dispatch_async(dispatch_get_main_queue(), ^{
        self->_now = now;
        if (command != "status") {
            self->_busy = NO;
            self->_problem = first ? [NSString stringWithUTF8String:said.c_str()] : nil;
        }
        [self show];
      });
    });
}
- (void)change:(std::string)command {
    _busy = YES;
    _problem = nil;
    [self show];
    [self send:command];
}
- (void)toggleBridge {
    [self change:_now.bridge ? "bridge off" : "bridge on"];
}
- (void)toggleWifi {
    [self change:_now.wifi == "on" ? "wifi off" : "wifi on"];
}
- (NSMenuItem *)item:(NSString *)title symbol:(NSString *)symbol action:(SEL)action {
    NSMenuItem *item = [_menu addItemWithTitle:title action:action keyEquivalent:@""];
    item.image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:nil];
    item.target = self;
    item.enabled = action != nil;
    return item;
}
- (void)header:(NSString *)title {
    [_menu addItem:[NSMenuItem sectionHeaderWithTitle:title]];
}
- (void)show {
    const bool on = _now.known && _now.bridge;
    NSImage *image = [NSImage imageWithSystemSymbolName:on ? @"arrow.left.arrow.right.circle.fill"
                                                           : @"arrow.left.arrow.right.circle"
                               accessibilityDescription:on ? @"Bridge on" : @"Bridge off"];
    [image setTemplate:YES];
    _item.button.image = image;
    if (!image) _item.button.title = on ? @"●" : @"○";
    _item.button.appearsDisabled = !_now.known;

    [_menu removeAllItems];
    if (!_now.known) [self item:@"The dragonlink service does not answer" symbol:@"exclamationmark.triangle" action:nil];
    if (!_now.ports.empty()) [self header:@"Network Ports"];
    for (const dragonlink::Port &p : _now.ports) {
        NSMenuItem *port = [self item:[NSString stringWithFormat:@"%s (%s)", p.kind.c_str(), p.name.c_str()]
                               symbol:p.kind == "USB-C" ? @"cable.connector.horizontal" : @"network"
                               action:nil];
        port.subtitle = [NSString stringWithFormat:@"%@%@", p.link ? @"Connected" : @"No cable",
                                                   p.bridged ? @", in the bridge" : @""];
    }
    [self header:@"Sharing"];
    NSMenuItem *bridge = [self item:_busy ? @"One moment…" : @"Bridge Network Ports"
                             symbol:@"arrow.left.arrow.right"
                             action:@selector(toggleBridge)];
    bridge.enabled = _now.known && !_busy;
    bridge.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    bridge.toolTip =
        @"Do not connect both LAN ports to the same network while it is on. A restart turns it off.";
    if (!_now.wifi.empty()) {
        const bool up = _now.wifi == "on";
        NSMenuItem *wifi = [self item:@"Own Wi-Fi"
                               symbol:@"antenna.radiowaves.left.and.right"
                               action:@selector(toggleWifi)];
        if (up)
            wifi.subtitle = [NSString stringWithFormat:@"%u %@", _now.stations, _now.stations == 1 ? @"device" : @"devices"];
        wifi.enabled = !_busy;
        wifi.state = up ? NSControlStateValueOn : NSControlStateValueOff;
        wifi.toolTip = @"The card is either in a network or is one: macOS's Wi-Fi is off while this is on.";
    }
    if (_problem.length)
        [self item:[_problem stringByTrimmingCharactersInSet:NSCharacterSet.newlineCharacterSet]
            symbol:@"exclamationmark.triangle"
            action:nil];
    const std::string heat = dragonlink::heat_line(sensor(CFSTR("MalumTemperature")), sensor(CFSTR("MalumFanPercent")));
    if (heat.empty()) return;
    [self header:@"Board"];
    [self item:[NSString stringWithUTF8String:heat.c_str()] symbol:@"thermometer.medium" action:nil];
}
@end

int main() {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        static LinkItem *item; /* the application does not keep it */
        item = [LinkItem new];
        app.delegate = item;
        [app run];
    }
}
