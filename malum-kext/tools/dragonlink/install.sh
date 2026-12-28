#!/bin/sh
# Installs the menu bar item, its service and malum-share on this system. Run as root in a folder with the three
# programs (see dragonlink-menu.mm, dragonlinkd.cpp and malum-share.cpp). "install.sh remove" takes them away again.
set -eu
BIN=/Library/Dragonlink # /Library belongs to root; /usr/local may not
DAEMON=/Library/LaunchDaemons/org.dragonfruit.dragonlinkd.plist
AGENT=/Library/LaunchAgents/org.dragonfruit.dragonlink-menu.plist
[ "$(id -u)" = 0 ] || { echo "install.sh: run it as root" >&2; exit 77; }
user=$(stat -f %u /dev/console)
launchctl bootout system "$DAEMON" 2>/dev/null || true
launchctl bootout "gui/$user" "$AGENT" 2>/dev/null || true
if [ "${1:-}" = remove ]; then
    rm -f "$DAEMON" "$AGENT" "$BIN/malum-share" "$BIN/dragonlinkd" "$BIN/dragonlink-menu" /var/run/dragonlink.sock
    rmdir "$BIN" 2>/dev/null || true
    exit 0
fi
cd "$(dirname "$0")"
if [ -L "$BIN" ]; then echo "install.sh: $BIN is a link" >&2; exit 73; fi
install -d -o root -g wheel -m 755 "$BIN"
for f in malum-share dragonlinkd dragonlink-menu; do
    install -o root -g wheel -m 755 "$f" "$BIN/$f"
done
plist() { # LABEL PROGRAM KEY
    cat <<END
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$1</string>
<key>ProgramArguments</key><array><string>$BIN/$2</string></array>
<key>RunAtLoad</key><true/>
$3
</dict></plist>
END
}
plist org.dragonfruit.dragonlinkd dragonlinkd "<key>KeepAlive</key><true/>" > "$DAEMON"
plist org.dragonfruit.dragonlink-menu dragonlink-menu \
    "<key>LimitLoadToSessionType</key><string>Aqua</string><key>ProcessType</key><string>Interactive</string>" > "$AGENT"
chown root:wheel "$DAEMON" "$AGENT"
chmod 644 "$DAEMON" "$AGENT"
launchctl bootstrap system "$DAEMON"
if [ "$user" != 0 ]; then launchctl bootstrap "gui/$user" "$AGENT"; fi
