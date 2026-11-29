#!/bin/sh
# Build hpmctl and install it as root-owned files, so that the sudoers rule cannot be
# abused by replacing the binary:
#   /usr/local/libexec/hpmctl   root:wheel 0755
#   /usr/local/bin/usbc-replug  root:wheel 0755
#   /etc/sudoers.d/hpmctl       root:wheel 0440, one line:
#       <you> ALL=(root) NOPASSWD: /usr/local/libexec/hpmctl
# Pass --no-sudoers to skip the sudoers rule. Asks for your password once.
set -eu
cd "$(dirname "$0")"
SUDOERS=1
[ "${1:-}" = "--no-sudoers" ] && SUDOERS=0
make
ME=$(id -un)
sudo /bin/sh -s "$PWD" "$ME" "$SUDOERS" <<'ROOT'
set -eu
SRC=$1 ME=$2 SUDOERS=$3
install -d -o root -g wheel -m 755 /usr/local/libexec /usr/local/bin
install -o root -g wheel -m 755 "$SRC/build/hpmctl" /usr/local/libexec/hpmctl
install -o root -g wheel -m 755 "$SRC/usbc-replug" /usr/local/bin/usbc-replug
echo "installed /usr/local/libexec/hpmctl and /usr/local/bin/usbc-replug"
if [ "$SUDOERS" = 1 ]; then
  mkdir -p /private/etc/sudoers.d
  TMP=$(mktemp /private/etc/sudoers.d/.hpmctl.XXXXXX)
  echo "$ME ALL=(root) NOPASSWD: /usr/local/libexec/hpmctl" > "$TMP"
  chown root:wheel "$TMP"; chmod 440 "$TMP"
  if visudo -cf "$TMP" >/dev/null; then
    mv "$TMP" /private/etc/sudoers.d/hpmctl
    echo "installed /etc/sudoers.d/hpmctl for $ME"
  else
    rm -f "$TMP"; echo "sudoers rule failed visudo -c; not installed" >&2; exit 1
  fi
  visudo -c >/dev/null
fi
ROOT
