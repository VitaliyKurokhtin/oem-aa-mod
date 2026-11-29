#!/bin/sh
# start-aa-ap.sh — start the AP for wireless Android Auto, once at boot, and
# keep it up for the whole drive. Two setups, chosen by aa_iface in
# libpatch.conf:
#
# 1. USB adapter (aa_iface = wlan1, default): 5 GHz, e.g. aa_channel = 36.
#    Runs as a one-shot sm service that depends on the Wi-Fi driver service
#    (load_wlan1) and on aap_service; see sm.conf.snippet. While the unit is
#    woken without ignition the USB hub is powered down, so the script waits
#    for the hub and the adapter.
#
# 2. Built-in radio (aa_iface = wlan0, no USB adapter): 2.4 GHz only, so set
#    aa_channel to 1..11 (6 is a good start; hostapd then uses hw_mode=g).
#    libpatch-aap_service starts this script itself when aap_service loads, so
#    no sm.conf service is needed (one would also be harmless: see the lock
#    below). The unit's own Wi-Fi must not use the radio: turn the car's Wi-Fi
#    hotspot / Wi-Fi off in the car settings. If wpa_supplicant or a hostapd
#    that is not ours is running, the script leaves the radio alone and logs
#    why. Bluetooth shares the 2.4 GHz band on this chip, so a call or a
#    pairing can briefly disturb the video.
#
# hostapd runs from /tmp/aa-hostapd-wlan1.conf (the name is historical; it is
# used for both setups), which libpatch-aap_service writes from libpatch.conf
# when aap_service loads, so the AP matches what the phone is told over
# Bluetooth. The wait for the file below covers running it by hand.
#
# NMS is not involved. The unit may run its own hostapd too (OEM Wi-Fi,
# wireless CarPlay), so hostapd is always matched by its config path in
# /proc/<pid>/cmdline, never by name. Every step is idempotent, because
# aap_service starts the script again whenever it restarts.

HERE=$(dirname "$(readlink -f "$0")")
# libpatch.conf and the helpers: next to this script (MZD Tweaks layout), else
# the classic /data_persist/oem-aa-mod. AA_CONF_LP / AAW_DIR override both.
if [ -n "${AAW_DIR:-}" ]; then TOOLS_DIR=$AAW_DIR
elif [ -f "$HERE/aaw_listend" ]; then TOOLS_DIR=$HERE
else TOOLS_DIR=/data_persist/oem-aa-mod; fi
if [ -n "${AA_CONF_LP:-}" ]; then CONF_LP=$AA_CONF_LP
elif [ -f "$HERE/libpatch.conf" ]; then CONF_LP=$HERE/libpatch.conf
else CONF_LP=/data_persist/oem-aa-mod/libpatch.conf; fi
# aa_iface: AA_IFACE, else the last aa_iface line of libpatch.conf, else wlan1.
# The key is case-insensitive and blanks around it are ignored, as in the shims.
IFACE=${AA_IFACE:-$(awk -F= '
    { k = tolower($1); gsub(/[ \t]/, "", k) }
    k == "aa_iface" { v = $2; sub(/^[ \t]+/, "", v); sub(/[ \t\r]+$/, "", v); r = v }
    END { print r }' "$CONF_LP" 2>/dev/null)}
case "$IFACE" in
    *[!A-Za-z0-9_.-]*) log_early="ignoring invalid aa_iface '$IFACE'"; IFACE= ;;
esac
[ -n "$IFACE" ] || IFACE=wlan1
AP_IP=192.168.53.1
CONF=/tmp/aa-hostapd-wlan1.conf
DHCP=/tmp/aa-udhcpd.conf
LEASES=/tmp/aa-udhcpd.leases     # udhcpd's default /var/lib/misc/ does not exist here
log() { echo "start-aa-ap: $*"; }
[ -n "${log_early:-}" ] && log "$log_early"


# ---- per-boot breadcrumb -----------------------------------------------------
# Runtime logs are in /tmp and lost at reboot, so one line per boot goes to a
# persistent file. Lines are keyed by the first 8 characters of
# /proc/sys/kernel/random/boot_id, because the clock restarts at 1970 on every
# boot. reset-aa-dongle.sh and aaw_listend use the same key. A driver loader may
# write its own line to the same file; if that line is present and this one is
# missing, aap_service never came up.
BOOTLOG=${BOOTLOG:-/data_persist/log/aaw-boot.log}
BOOTLOG_DIR=$(dirname "$BOOTLOG")
# /data_persist/log is an OEM directory and always exists; it is never created
# here. If it is missing, say so and keep the AP going without the breadcrumb.
if [ ! -d "$BOOTLOG_DIR" ]; then
    log "ERROR: $BOOTLOG_DIR does not exist — no boot breadcrumb this time"
    BOOTLOG=
fi
BOOT_ID=$(cut -c1-8 /proc/sys/kernel/random/boot_id 2>/dev/null)
[ -z "$BOOT_ID" ] && BOOT_ID=noid

# State read from /sys. The full USB device list tells "hub down", "dongle
# absent" and "present but not bound" apart without assuming a dongle model.
bc_common() {
    bc_up=$(cut -d. -f1 /proc/uptime 2>/dev/null)
    bc_usb=$(ls /sys/bus/usb/devices 2>/dev/null | tr '\n' ',')
    bc_mod=no
    for m in rtl8812au rt2800usb; do
        grep -q "^$m " /proc/modules 2>/dev/null && bc_mod=$m
    done
    bc_bound=no
    if [ "$bc_mod" != no ]; then
        set -- /sys/bus/usb/drivers/$bc_mod/*-*:*
        [ -e "$1" ] && bc_bound=${1##*/}
    fi
    bc_wlans=$(ls -d /sys/class/net/wlan* 2>/dev/null | sed 's|.*/||' | tr '\n' ',')
    [ -z "$bc_wlans" ] && bc_wlans=NONE
}

# On a failing boot, keep the relevant dmesg lines (bounded, keyed to the boot).
bc_dmesg() {
    [ -n "$BOOTLOG" ] || return 0
    dmesg 2>/dev/null | grep -iE 'usb|hub|8812|rtl87|rt2800|wlan' | tail -40 \
        >> "$BOOTLOG_DIR/aaw-boot-$BOOT_ID.dmesg" 2>/dev/null
}

# Is the external USB hub powered and enumerated? Every USB device sits behind
# it, so this separates "unit still in standby" from "dongle missing". Root hubs
# (N-0:1.0) and host controllers (usbN) are always present; anything else is a
# device behind the hub.
hub_present() {
    for d in /sys/bus/usb/devices/*; do
        case "${d##*/}" in
            usb[0-9]*|[0-9]-0:1.0|'*') continue ;;
            *) return 0 ;;
        esac
    done
    return 1
}

RESULT=started-unexpected-exit    # updated as the script progresses
WAIT_CONF=0; WAIT_IFACE=0; HOSTAPD_TRIES=0; HOSTAPD_ERR=-; HUB_AT=never

breadcrumb() {
    [ -n "$LOCKED" ] && rm -rf "$LOCK"
    [ -n "$BOOTLOG" ] || return 0
    bc_common
    hp=no; for pid in $(pidof hostapd 2>/dev/null); do
        tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null | grep -q "$CONF" && hp=yes
    done
    dp=no; for pid in $(pidof udhcpd 2>/dev/null); do
        tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null | grep -q "$DHCP" && dp=yes
    done
    lp=no; pidof aaw_listend >/dev/null 2>&1 && lp=yes
    mac=-; [ -e "/sys/class/net/$IFACE/address" ] && mac=$(cat "/sys/class/net/$IFACE/address")
    echo "id=$BOOT_ID stage=ap up=${bc_up:-?}s iface=$IFACE:$( [ -e /sys/class/net/$IFACE ] \
         && echo present || echo MISSING ) mod=$bc_mod bound=$bc_bound wlans=$bc_wlans" \
         "usb=$bc_usb mac=$mac conf=$( [ -f "$CONF" ] && echo yes || echo NO )" \
         "waitconf=${WAIT_CONF}s waitiface=${WAIT_IFACE}s hubat=$HUB_AT hostapd=$hp tries=$HOSTAPD_TRIES" \
         "hostapderr=$HOSTAPD_ERR udhcpd=$dp listend=$lp result=$RESULT" >> "$BOOTLOG" 2>/dev/null
    [ "$RESULT" = ap-up ] || bc_dmesg
}
# One instance at a time: on the built-in radio aap_service starts the script,
# and an sm.conf service or an aap_service restart may start it again while the
# first one is still waiting. mkdir is atomic; a lock left by a dead instance
# is taken over.
LOCK=/tmp/aa-ap-start.lock
LOCKED=
if ! mkdir "$LOCK" 2>/dev/null; then
    other=$(cat "$LOCK/pid" 2>/dev/null)
    if [ -n "$other" ] && kill -0 "$other" 2>/dev/null; then
        log "another start-aa-ap.sh (pid $other) is running — nothing to do"
        exit 0
    fi
    rm -rf "$LOCK"
    if ! mkdir "$LOCK" 2>/dev/null; then
        log "another start-aa-ap.sh took the lock — nothing to do"
        exit 0
    fi
fi
echo $$ > "$LOCK/pid"
LOCKED=1
trap breadcrumb EXIT
log "boot id $BOOT_ID (breadcrumb -> ${BOOTLOG:-none})"

# Is our hostapd (the one serving $CONF) running?
our_hostapd_running() {
    for pid in $(pidof hostapd 2>/dev/null); do
        tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null | grep -q "$CONF" && return 0
    done
    return 1
}

# Already up: nothing to do (safe on an sm retry).
if our_hostapd_running; then
    log "our hostapd ($CONF) already running — nothing to do"
    RESULT=already-running
    exit 0
fi

# Wait up to 30 s for libpatch-aap_service to write the conf.
i=0
while [ ! -f "$CONF" ] && [ "$i" -lt 30 ]; do sleep 1; i=$((i + 1)); done
WAIT_CONF=$i
if [ ! -f "$CONF" ]; then
    RESULT=no-ap-conf
    log "ERROR: $CONF not present after ${i}s — is wireless=true and is"
    log "       libpatch-aap_service.so preloaded into aap_service? Aborting AP."
    exit 0
fi

# Wait for the interface to appear. The driver service exits as soon as the
# module is loaded, and the interface appears a moment later; starting hostapd
# before that fails.
#
# The wait has to be long. When the unit wakes without ignition (door, CAN), it
# powers the external USB hub down, so no USB device exists until ignition
# arrives, which can be several minutes after boot. This is a one-shot service:
# giving up early means no wireless Android Auto for the rest of the drive.
#
# While the hub is down, keep waiting (up to 15 minutes, so a unit with no
# dongle does not wait forever). Once the hub is up the dongle appears within a
# second or two, so allow 30 s from that point. Progress is logged once a
# minute. Nothing else depends on this service, so nothing is blocked.
# Built-in radio: on the SoC bus (SDIO), not behind the USB hub. It exists from
# boot, so wait briefly and never for the hub. Leave it alone if the unit's own
# Wi-Fi is using it.
case "$(readlink -f "/sys/class/net/$IFACE/device" 2>/dev/null)" in
    */usb*|'') BUILTIN=0 ;;
    *) BUILTIN=1 ;;
esac
[ "$IFACE" = wlan0 ] && BUILTIN=1
if [ "$BUILTIN" = 1 ]; then
    i=0
    while [ ! -e "/sys/class/net/$IFACE" ] && [ "$i" -lt 60 ]; do sleep 1; i=$((i + 1)); done
    WAIT_IFACE=$i
    if [ ! -e "/sys/class/net/$IFACE" ]; then
        RESULT=NO-IFACE-builtin
        log "ERROR: built-in $IFACE did not appear in ${i}s — AP not started"
        exit 0
    fi
    if pidof wpa_supplicant >/dev/null 2>&1; then
        RESULT=builtin-busy-wpa_supplicant
        log "built-in $IFACE is in use by the unit's Wi-Fi (wpa_supplicant) — leaving it alone"
        exit 0
    fi
    for pid in $(pidof hostapd 2>/dev/null); do
        if ! tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null | grep -q "$CONF"; then
            RESULT=builtin-busy-hostapd
            log "built-in $IFACE is in use by another hostapd (pid $pid) — leaving it alone"
            exit 0
        fi
    done
    log "built-in radio $IFACE (2.4 GHz unless aa_channel > 14) — no USB wait"
fi
i=0
while [ "$BUILTIN" = 0 ] && [ ! -e "/sys/class/net/$IFACE" ] && [ "$i" -lt 900 ]; do
    sleep 1; i=$((i + 1))
    if hub_present; then
        if [ "$HUB_AT" = never ]; then
            HUB_AT=${i}s
            log "USB hub tree enumerated after ${i}s — now waiting for $IFACE"
        fi
        # 30 s from the moment the hub appeared.
        [ "$((i - ${HUB_AT%s}))" -ge 30 ] && break
    elif [ $((i % 60)) -eq 0 ]; then
        log "no USB hub yet (${i}s) — powered down until ignition; holding the AP wait open"
    fi
done
[ "$BUILTIN" = 1 ] || WAIT_IFACE=$i
if [ ! -e "/sys/class/net/$IFACE" ]; then
    RESULT=NO-IFACE-dongle-absent
    if [ "$HUB_AT" = never ]; then
        RESULT=NO-USB-HUB-still-in-standby
        log "ERROR: the external USB hub never powered up in ${i}s — the unit stayed in"
        log "       standby (woken without ignition), so nothing could be on USB. Not a"
        log "       dongle fault; SYSTEM re-energises the hub when ignition arrives."
    else
        log "ERROR: hub came up at $HUB_AT but $IFACE never appeared (${i}s total) — the"
        log "       dongle is absent or its probe failed. See the breadcrumb dmesg dump."
    fi
    exit 0
fi
sleep 1                                   # let the new interface settle

# Bring the interface up with the AP address.
ifconfig "$IFACE" up 2>/dev/null
ifconfig "$IFACE" "$AP_IP" netmask 255.255.255.0 2>/dev/null

# The INPUT chain's policy is DROP and only wlan0 is allowed, so the phone's
# DHCP request and its connection to the AA TCP server would be dropped on
# wlan1. Accept everything on the AP interface. -C avoids duplicate rules on a
# re-run.
iptables -C INPUT -i "$IFACE" -j ACCEPT 2>/dev/null || iptables -I INPUT -i "$IFACE" -j ACCEPT
log "firewall: INPUT accept on $IFACE ensured"

# Start hostapd, with retries: the new interface can be briefly busy.
started=0; t=0
while [ "$t" -lt 5 ]; do
    HOSTAPD_ERR=$(hostapd -B "$CONF" 2>&1 >/dev/null | tail -1 | tr ' ' '_')
    [ -z "$HOSTAPD_ERR" ] && HOSTAPD_ERR=-
    if our_hostapd_running; then started=1; break; fi
    t=$((t + 1)); HOSTAPD_TRIES=$t
    log "hostapd attempt $t failed ($HOSTAPD_ERR); retrying in 2s..."
    sleep 2; ifconfig "$IFACE" up 2>/dev/null
done
if [ "$started" = 1 ]; then
    log "hostapd up on $IFACE ($AP_IP) from $CONF (after $t retr$( [ "$t" = 1 ] && echo y || echo ies ))"
else
    RESULT=hostapd-failed
    log "ERROR: hostapd failed to start on $CONF after $t attempts"
    exit 0
fi

# DHCP for the phone. The AA TCP server listens on $AP_IP:<aa_tcp_port>.
printf 'start 192.168.53.20\nend 192.168.53.254\ninterface %s\noption subnet 255.255.255.0\nopt router %s\nopt lease 86400\nlease_file %s\n' \
    "$IFACE" "$AP_IP" "$LEASES" > "$DHCP"
mkdir -p /var/lib/misc 2>/dev/null        # some udhcpd builds use this path regardless
: > "$LEASES" 2>/dev/null
if udhcpd "$DHCP" 2>/dev/null; then
    log "udhcpd up on $IFACE (leases in $LEASES)"
else
    log "WARNING: udhcpd failed — phone may associate but get no IP"
fi

# aaw_listend waits for the phone's wireless AA Bluetooth connection and runs
# aaw_handler for it. Skipped if not installed; the AP still comes up.
LISTEND=$TOOLS_DIR/aaw_listend
HANDLER=$TOOLS_DIR/aaw_handler
# The dongle re-probe script unbinds a USB device; it has no meaning for the
# built-in radio, so recovery stays off there.
[ "$BUILTIN" = 1 ] && AAW_RESET=${AAW_RESET:-/nonexistent-builtin-radio} && export AAW_RESET
if pidof aaw_listend >/dev/null 2>&1; then
    # Checked first: copying over a running /tmp/aaw/aaw_listend would fail
    # with "Text file busy".
    log "aaw_listend already running"
elif [ -f "$LISTEND" ] && [ -f "$HANDLER" ]; then
    # Installers that cannot set the executable bit (MZD Tweaks installs files
    # 0644) get runnable copies in RAM; /tmp is not mounted noexec on the unit.
    if [ ! -x "$LISTEND" ] || [ ! -x "$HANDLER" ]; then
        mkdir -p /tmp/aaw && cp "$LISTEND" "$HANDLER" /tmp/aaw/ \
            && chmod 755 /tmp/aaw/aaw_listend /tmp/aaw/aaw_handler \
            && LISTEND=/tmp/aaw/aaw_listend && HANDLER=/tmp/aaw/aaw_handler
    fi
    if [ -x "$LISTEND" ] && [ -x "$HANDLER" ]; then
        AAW_HANDLER="$HANDLER" AAW_IFACE="$IFACE" "$LISTEND" "$CONF_LP" >/tmp/aaw_listend.log 2>&1 &
        log "aaw_listend started (pid $!) — log: /tmp/aaw_listend.log"
    else
        log "ERROR: could not make aaw_listend/aaw_handler runnable — skipping auto-spawn"
    fi
else
    log "aaw_listend/aaw_handler not in $TOOLS_DIR — skipping auto-spawn"
fi
RESULT=ap-up
exit 0
