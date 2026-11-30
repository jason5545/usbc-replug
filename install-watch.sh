#!/bin/sh
# install-watch.sh <port>: run usbc-replug-watch for <port> as a LaunchAgent (starts at
# login, restarts if it exits). Needs no password; it relies on the sudoers rule that
# install.sh sets up. Remove with: install-watch.sh --remove
set -eu
cd "$(dirname "$0")"
DIR=$PWD
LABEL=usbc-replug-watch
PLIST=$HOME/Library/LaunchAgents/$LABEL.plist
LOG=$HOME/Library/Logs/usbc-replug-watch.log
DOMAIN=gui/$(id -u)

if [ "${1:-}" = "--remove" ]; then
  launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true
  rm -f "$PLIST"
  echo "removed $LABEL"
  exit 0
fi
PORT=${1:?usage: install-watch.sh <port> | --remove   (e.g. Port-USB-C@2)}

sudo -n /usr/local/libexec/hpmctl list >/dev/null 2>&1 ||
  { echo "sudo -n /usr/local/libexec/hpmctl doesn't work; run ./install.sh first" >&2; exit 1; }
ioreg -r -n "$PORT" -d 1 -w0 | grep -q '"ConnectionActive"' ||
  { echo "no such port: $PORT" >&2; exit 1; }

mkdir -p "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
cat > "$PLIST" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>/bin/sh</string>
    <string>$DIR/usbc-replug-watch</string>
    <string>$PORT</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>ThrottleInterval</key><integer>30</integer>
  <key>ProcessType</key><string>Background</string>
  <key>StandardOutPath</key><string>$LOG</string>
  <key>StandardErrorPath</key><string>$LOG</string>
</dict>
</plist>
PL
plutil -lint -s "$PLIST"
launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true
launchctl bootstrap "$DOMAIN" "$PLIST"
echo "installed $PLIST, watching $PORT; log: $LOG"
