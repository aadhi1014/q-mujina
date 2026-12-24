#!/bin/sh
# Avalon Q -- WiFi bring-up + supervisor for mujina.
#
# WHY THIS EXISTS: on stock, the WiFi link was started by `mm_miner`. mujina
# removes mm_miner, so NOTHING brings WiFi up anymore -- after a reboot the Q is
# unreachable on WiFi. This script replaces that role. It MUST be auto-started at
# boot (from /etc/init.d/rcS, where `./mm_miner &` used to be) -- NOT from
# run_q5.sh, because run_q5 is launched manually over the network (chicken/egg).
#
# Associates the wlan interface using /data/userconfig/wpa_supplicant.conf, gets
# DHCP, and keeps it up (reconnects if it drops). Idempotent + safe to re-run.
#
# TODO (verify on HW): confirm the interface name, the wpa_supplicant -D driver,
# and the DHCP client against how stock /mntapp/release/wifi.sh / mm_miner did it.
WPACONF=/data/userconfig/wpa_supplicant.conf
LOG=/data/wifi.log
log(){ echo "$(date +%H:%M:%S) $*" >> "$LOG"; }

IFACE=$(ls /sys/class/net 2>/dev/null | grep -m1 -E '^(wlan|mlan|wl)')
[ -z "$IFACE" ] && IFACE=wlan0
[ -f "$WPACONF" ] || { log "no $WPACONF -- cannot start wifi"; exit 1; }

have(){ command -v "$1" >/dev/null 2>&1; }
getip(){ ip addr show "$IFACE" 2>/dev/null | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -1; }
assoc(){ iw dev "$IFACE" link 2>/dev/null | grep -qi "Connected to"; }

bringup(){
  ip link set "$IFACE" up 2>/dev/null
  pkill -f "wpa_supplicant.*$IFACE" 2>/dev/null; sleep 1
  wpa_supplicant -B -i "$IFACE" -D nl80211,wext -c "$WPACONF" >>"$LOG" 2>&1
  sleep 5
  if   have udhcpc;   then udhcpc -i "$IFACE" -t 6 -n -q >>"$LOG" 2>&1 || udhcpc -i "$IFACE" -b >>"$LOG" 2>&1
  elif have dhclient; then dhclient -1 "$IFACE" >>"$LOG" 2>&1
  else log "no dhcp client (udhcpc/dhclient) found"; fi
  log "$IFACE assoc=$(assoc && echo yes || echo no) ip=$(getip)"
}

: > "$LOG"; log "wifi_up start iface=$IFACE conf=$WPACONF"
while true; do
  if assoc && [ -n "$(getip)" ]; then sleep 30; continue; fi
  log "not connected -> (re)associating"; bringup; sleep 10
done
