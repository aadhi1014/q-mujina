#!/bin/sh
# Avalon Q -- live OLED (SPI SSD1306 via /data/mujina_oled) + WS2812 status LED
# (/dev/ws2812, 3 bytes GRB) updater for mujina. Refreshes ~8s. Run from run_q5.sh.
OLED=/data/mujina_oled
WS=/dev/ws2812
IP6=/sharefs/ipc6.log
# WS2812 colors, GRB, moderate brightness
led(){ [ -e "$WS" ] && printf "$1" > "$WS" 2>/dev/null; }
GREEN='\x28\x00\x00'; RED='\x00\x28\x00'; BLUE='\x00\x00\x28'; AMBER='\x20\x28\x00'
while true; do
  s=$(grep STATUS "$IP6" 2>/dev/null | tail -1)
  spd=$(echo "$s" | grep -oE 'ghsspd=[0-9]+' | grep -oE '[0-9]+')
  tmax=$(echo "$s" | grep -oE 'temp_max=[0-9.]+' | grep -oE '[0-9.]+' | cut -d. -f1)
  err=$(echo "$s" | grep -oE 'err_crc=[0-9]+' | grep -oE '[0-9]+')
  ip=$(ifconfig wlan0 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p')
  shc=$(grep -c "Share accepted" /data/mujina.log 2>/dev/null)
  if [ -n "$spd" ] && [ "$spd" -gt 0 ] 2>/dev/null; then
    th=$(( spd / 1000 ))
    [ -x "$OLED" ] && "$OLED" "MUJINA Avalon Q" "${th} TH/s   ${tmax:-?}C" "160/160  err ${err:-0}" "sh ${shc:-0}  ${ip:-no-ip}"
    if   [ "${err:-0}" -gt 0 ] 2>/dev/null; then led "$RED"
    elif [ "${tmax:-0}" -ge 90 ] 2>/dev/null; then led "$AMBER"
    else led "$GREEN"; fi
  else
    ph=$(grep -oE 'phase=[a-z_]+' "$IP6" 2>/dev/null | tail -1 | cut -d= -f2)
    [ -x "$OLED" ] && "$OLED" "MUJINA Avalon Q" "starting..." "${ph:-boot}" "${ip:-no-ip}"
    led "$BLUE"
  fi
  sleep 8
done
