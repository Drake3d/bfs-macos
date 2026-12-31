#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Installs BFS Mounter. Run it as yourself, not with sudo: it asks for your
# password only for the parts that need it.
set -eu

app_name="BFS Mounter.app"
label=org.renkuos.bfs-macos.helper
here=$(cd "$(dirname "$0")" && pwd)

app_dir=/Applications
bin_dir=/usr/local/bin
helper= command= iso=
action=install yes= dry=

usage() {
	cat <<'EOF'
Installs BFS Mounter, which reads disks and images of BeOS, Haiku and RenkuOS.

usage: sh install.sh [options]

Without options, it asks what to install. The app itself always is.

  --usb, --no-usb          mount USB sticks and other disks when they are
                           connected (a helper that runs as root; default: yes)
  --command, --no-command  the command bfs-macos for Terminal (default: yes)
  --iso, --no-iso          open .iso files with BFS Mounter (default: no)
  --yes                    do not ask, use the defaults for what is not given
  --app-dir <directory>    where the app goes (default: /Applications)
  --bin-dir <directory>    where the command goes (default: /usr/local/bin)
  --dry-run                only show what would be done
  --uninstall              remove everything again
  --help                   show this
EOF
}

die() { echo "install.sh: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
	case "$1" in
		--usb) helper=yes ;;
		--no-usb) helper=no ;;
		--command) command=yes ;;
		--no-command) command=no ;;
		--iso) iso=yes ;;
		--no-iso) iso=no ;;
		--yes) yes=1 ;;
		--dry-run) dry=1 ;;
		--uninstall) action=uninstall ;;
		--app-dir|--bin-dir)
			[ $# -ge 2 ] || die "$1 needs a directory"
			case "$2" in /*) ;; *) die "$1 needs a full path" ;; esac
			if [ "$1" = --app-dir ]; then app_dir=$2; else bin_dir=$2; fi
			shift ;;
		--help|-h) usage; exit 0 ;;
		*) usage >&2; exit 1 ;;
	esac
	shift
done

app="$app_dir/$app_name"
link="$bin_dir/bfs-macos"

# ask <question> <default>: sets $answer to yes or no
ask() {
	if [ -n "$yes" ]; then answer=$2; return; fi
	while :; do
		if [ "$2" = yes ]; then printf '%s [Y/n] ' "$1"; else printf '%s [y/N] ' "$1"; fi
		read -r reply || die "no answer; use --yes to install without questions"
		case "$reply" in
			"") answer=$2; return ;;
			[Yy]|[Yy]es) answer=yes; return ;;
			[Nn]|[Nn]o) answer=no; return ;;
		esac
	done
}

run() {
	if [ -n "$dry" ]; then echo "  would run: $*"; else "$@"; fi
}

# As run, but with sudo if the directory $1 is not ours to change.
run_in() {
	dir=$1; shift
	while [ ! -e "$dir" ]; do dir=$(dirname "$dir"); done
	if [ -w "$dir" ]; then run "$@"; else run sudo "$@"; fi
}

is_ours() {
	[ "$(defaults read "$1/Contents/Info" CFBundleIdentifier 2>/dev/null)" \
		= org.renkuos.bfs-macos.mounter ]
}

is_our_link() {
	[ -L "$1" ] || return 1
	case "$(readlink "$1")" in
		*"/$app_name/Contents/MacOS/bfs-macos") return 0 ;;
	esac
	return 1
}

helper_installed() {
	[ -e "/Library/PrivilegedHelperTools/$label" ] \
		|| [ -e "/Library/LaunchDaemons/$label.plist" ]
}

[ "$(uname)" = Darwin ] || die "this is for macOS"
[ "$(id -u)" != 0 ] || die "run this without sudo; it asks for your password when it needs it"
if mount | grep -q '/BFS/.* (nfs'; then
	die "please eject all BFS volumes first (or: bfs-macos unmount ~/BFS/<name>)"
fi


if [ "$action" = uninstall ]; then
	echo "This removes BFS Mounter, its command, and the USB helper."
	ask "Go on?" yes
	[ "$answer" = yes ] || exit 0

	if helper_installed; then
		echo "Removing the USB helper (needs your password)..."
		run sudo sh "$here/files/helper/install.sh" uninstall
	fi
	if is_our_link "$link"; then
		echo "Removing the command..."
		run_in "$bin_dir" rm "$link"
	fi
	if [ -d "$app" ]; then
		is_ours "$app" || die "\"$app\" is another program, it stays"
		"$app/Contents/MacOS/BFSMounter" --is-iso-default 2>/dev/null \
			&& run "$app/Contents/MacOS/BFSMounter" --no-iso-default
		echo "Removing the app..."
		run_in "$app_dir" rm -rf "$app"
	fi
	[ -z "$dry" ] || { echo "Nothing was changed."; exit 0; }
	echo "Done. Saved logs, and the empty folder ~/BFS, are still there."
	exit 0
fi


# What macOS version the programs are for
minimum=$(defaults read "$here/files/$app_name/Contents/Info" \
	LSMinimumSystemVersion 2>/dev/null) || die "this package is not complete"
[ "$(sw_vers -productVersion | cut -d. -f1)" -ge "${minimum%%.*}" ] \
	|| die "this needs macOS $minimum or later"
codesign --verify --strict "$here/files/$app_name" 2>/dev/null \
	|| die "the app in this package is damaged, please download it again"

cat <<EOF
BFS Mounter $(defaults read "$here/files/$app_name/Contents/Info" CFBundleShortVersionString)

Reads disks and images of BeOS, Haiku and RenkuOS. It never writes to them.
The app goes to $app_dir.

EOF

if [ -z "$helper" ]; then
	echo "USB sticks and other disks can be mounted when you connect them. Only"
	echo "root may read disks, so this installs a small helper that runs as root."
	ask "Mount BFS disks automatically?" yes; helper=$answer; echo
fi
if [ -z "$command" ]; then
	ask "Install the command bfs-macos for Terminal?" yes; command=$answer; echo
fi
if [ -z "$iso" ]; then
	echo "BFS Mounter can open .iso files, for BeOS CDs. Other discs are passed on"
	echo "to macOS, as before."
	ask "Open .iso files with BFS Mounter?" no; iso=$answer; echo
fi

# Files from a browser are marked, and macOS does not start programs that are
# marked and not signed with a paid Apple account. Not to be decided silently.
quarantine=
if xattr -r "$here/files" 2>/dev/null | grep -q com.apple.quarantine; then
	echo "These programs are not signed with an Apple developer account, so macOS"
	echo "would refuse to open them as downloaded. The installer can remove the"
	echo "download mark from its copies. Only do that if you trust where this"
	echo "package came from."
	[ -z "$yes" ] || die "run this without --yes to decide about the download mark"
	ask "Remove the download mark?" no
	[ "$answer" = yes ] || die "nothing was installed"
	quarantine=1
	echo
fi

if [ -e "$app" ] && ! is_ours "$app"; then
	die "\"$app\" is another program, it was not replaced"
fi
if [ "$command" = yes ] && { [ -e "$link" ] || [ -L "$link" ]; } \
	&& ! is_our_link "$link"; then
	die "\"$link\" is something else, it was not replaced (try --bin-dir)"
fi

echo "Installing the app..."
run_in "$app_dir" mkdir -p "$app_dir"
if [ -e "$app" ]; then run_in "$app_dir" rm -rf "$app"; fi
run_in "$app_dir" cp -R "$here/files/$app_name" "$app"
if [ -n "$quarantine" ]; then
	run_in "$app_dir" xattr -dr com.apple.quarantine "$app"
fi
run /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$app"

# Two copies would compete for the same files.
old="$HOME/Applications/$app_name"
if [ "$app" = "/Applications/$app_name" ] && [ -d "$old" ] && is_ours "$old"; then
	ask "Remove the older copy in ~/Applications?" yes
	if [ "$answer" = yes ]; then
		run rm -rf "$old"
		if is_our_link /opt/homebrew/bin/bfs-macos; then
			run rm /opt/homebrew/bin/bfs-macos
		fi
	fi
fi

if [ "$command" = yes ]; then
	echo "Installing the command..."
	run_in "$bin_dir" mkdir -p "$bin_dir"
	run_in "$bin_dir" ln -sfn "$app/Contents/MacOS/bfs-macos" "$link"
fi

if [ "$iso" = yes ]; then
	echo "Setting BFS Mounter as the default for .iso files..."
	run "$app/Contents/MacOS/BFSMounter" --iso-default \
		|| echo "That did not work. In Finder: Get Info, Open with, Change All."
fi

if [ "$helper" = yes ]; then
	echo "Installing the USB helper (needs your password)..."
	run sudo sh "$here/files/helper/install.sh" install
elif helper_installed; then
	echo "Note: the USB helper of an earlier installation is still there. Run this"
	echo "again with --usb to update it, or remove it with --uninstall."
fi

echo
[ -z "$dry" ] || { echo "Nothing was changed."; exit 0; }
echo "Done. Open BFS Mounter for help, and to save logs."
if [ "$helper" = yes ]; then
	echo "Reconnect a BFS disk to mount it. If macOS offers to initialize it,"
	echo "choose Ignore."
fi
case ":$PATH:" in
	*":$bin_dir:"*) ;;
	*) [ "$command" = no ] || echo "Note: $bin_dir is not in your PATH." ;;
esac
