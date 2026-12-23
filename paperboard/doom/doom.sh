#!/bin/sh
# doom: Doom with Wi-Fi paused. Doom grows to about 2.8 MB while it plays, and wpa_supplicant holds
# about 1 MB (on this no-MMU system each program keeps its own copy of its code); together they
# don't fit, and Linux killed Doom for memory. So Wi-Fi is stopped while Doom runs and started
# again after. DOOM_KEEP_WIFI=1 keeps it on.
trap : INT          # Ctrl-C ends Doom, not this script, so Wi-Fi still comes back
paused=
if [ -z "${DOOM_KEEP_WIFI-}" ] && pidof wpa_supplicant >/dev/null 2>&1; then
	ifdown espsta0 >/dev/null 2>&1
	killall -q wpa_supplicant udhcpc 2>/dev/null
	paused=1
fi
/usr/lib/doom/doom "$@"
rc=$?
if [ -n "$paused" ]; then
	( ifup espsta0 >/dev/null 2>&1 & )
fi
exit $rc
