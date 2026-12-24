#!/bin/sh
# thermal_guard (user policy 2026-12-10): 85C OK; on temp_max>=102C -> fans MAX + step rail down 0.20V
# rail floor 24.40V (0x0988). Reads chip temp from rtos STATUS lines in ipc6.log.
LOG=/sharefs/ipc6.log; GLOG=/data/thermal_guard.log; FLOOR=2440; last=0
: > "$GLOG"; echo "$(date) thermal_guard start" >> "$GLOG"
while true; do
  # Use the TRUE 160-chip max minerd publishes (the rtos STATUS temp_max only
  # covers a rotating ~12-chip window and UNDERSHOOTS, which would trip this
  # safety late). Fall back to STATUS if the file is missing.
  t=$(cut -d. -f1 /tmp/mujina_chip_tmax 2>/dev/null)
  case "$t" in ''|*[!0-9]*) t=$(grep 'temp_max=' "$LOG" 2>/dev/null | tail -1 | sed 's/.*temp_max=\([0-9]*\).*/\1/') ;; esac
  if [ -n "$t" ] && [ "$t" -ge 102 ] 2>/dev/null; then
    for r in 0x11 0x12 0x13; do i2cset -y 3 0x10 $r 0x64 2>/dev/null; done   # fans 100%
    now=$(cut -d. -f1 /proc/uptime)
    if [ $((now - last)) -ge 15 ]; then
      cur=$(i2cget -y 2 0x2c 0x12 w 2>/dev/null); curd=$((cur)); newd=$((curd-20))
      [ $newd -lt $FLOOR ] && newd=$FLOOR
      newh=$(printf '0x%04x' $newd); i2cset -y 2 0x2c 0x12 $newh w 2>/dev/null
      echo "$(date) temp_max=${t}C >=90 -> fans MAX, rail $cur->$newh" >> "$GLOG"; last=$now
    fi
  fi
  sleep 3
done
