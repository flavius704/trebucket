#!/bin/sh
# Installs (or with --remove, removes) the udev rule that gives the logged-in
# user access to Sony pads' hidraw nodes and to /dev/uinput (gamepad
# mapping), then re-applies rules to devices already plugged in or paired.
# Run as root (doas/sudo).
#
#   install-gamepad-rules.sh [--remove] [--group GROUP]
#
# The rule uses TAG+="uaccess", which needs a seat manager (elogind/logind).
# On a box without one, --group also hands the nodes to GROUP (mode 0660);
# put the kiosk user in that group.
set -eu

name=70-trebucket-gamepads.rules
dest=/etc/udev/rules.d/$name
src=$(dirname "$0")/$name
group=
remove=

while [ $# -gt 0 ]; do
	case $1 in
		--remove) remove=1 ;;
		--group) [ $# -ge 2 ] || { echo "--group needs a group name" >&2; exit 2; }; group=$2; shift ;;
		-h|--help) sed -n '2,10s/^# \{0,1\}//p' "$0"; exit 0 ;;
		*) echo "unknown argument: $1" >&2; exit 2 ;;
	esac
	shift
done

[ "$(id -u)" -eq 0 ] || { echo "run as root (doas/sudo)" >&2; exit 1; }
command -v udevadm >/dev/null || { echo "udevadm not found" >&2; exit 1; }

if [ -n "$remove" ]; then
	rm -f "$dest"
	echo "removed $dest"
else
	[ -f "$src" ] || { echo "missing $src" >&2; exit 1; }
	if [ -n "$group" ]; then
		getent group "$group" >/dev/null || { echo "no such group: $group" >&2; exit 1; }
		sed "s/TAG+=\"uaccess\"/TAG+=\"uaccess\", GROUP=\"$group\", MODE=\"0660\"/" "$src" >"$dest"
	else
		cp "$src" "$dest"
	fi
	chmod 0644 "$dest"
	echo "installed $dest"
fi

udevadm control --reload
udevadm trigger --subsystem-match=hidraw --action=change
udevadm trigger --subsystem-match=misc --sysname-match=uinput --action=change
udevadm settle || true
ls -l /dev/hidraw* /dev/uinput 2>/dev/null || true
