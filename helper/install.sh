#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Installs or removes the helper that mounts BFS disks when they are connected.
# It runs as root, so its program is kept where only root can change it.
set -e

label=org.renkuos.bfs-macos.helper
program=/Library/PrivilegedHelperTools/$label
plist=/Library/LaunchDaemons/$label.plist
here=$(cd "$(dirname "$0")" && pwd)
# next to this script in a package, otherwise as "make helper" builds it
binary=$here/BFSHelper
[ -f "$binary" ] || binary=$here/../objects/BFSHelper

case "$1" in
	install|uninstall) ;;
	*) echo "usage: sudo $0 install|uninstall" >&2; exit 1 ;;
esac
if [ "$(id -u)" != 0 ]; then
	echo "This needs to be run with sudo." >&2
	exit 1
fi

if [ "$1" = install ] && [ ! -x "$binary" ]; then
	echo "The helper is not built yet: run \"make helper\" first." >&2
	exit 1
fi

if launchctl print system/$label >/dev/null 2>&1; then
	launchctl bootout system/$label || true
	# It unmounts its volumes first.
	for i in 1 2 3 4 5 6 7 8 9 10; do
		launchctl print system/$label >/dev/null 2>&1 || break
		sleep 1
	done
fi

if [ "$1" = uninstall ]; then
	rm -f "$program" "$plist"
	echo "The BFS helper is removed."
	exit 0
fi

mkdir -p /Library/PrivilegedHelperTools
install -o root -g wheel -m 755 "$binary" "$program"
install -o root -g wheel -m 644 "$here/$label.plist" "$plist"
launchctl enable system/$label
launchctl bootstrap system "$plist"
echo "The BFS helper is installed. Its messages are in" \
	"/var/log/bfs-macos-helper.log."
