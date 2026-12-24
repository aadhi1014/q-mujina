#!/bin/sh
# Avalon Q fan controller v10 -- CONSTANT-TEMP setpoint regulator.
# v10: per-mode target temp read live from /tmp/mujina_fan_target (set by q_mode.sh);
#      falls back to TARGET below if the file is absent/invalid.
# Goal: hold the hottest chip at a steady TARGET with near-constant airflow.
# Velocity-form PI on a heavily-smoothed temp + asymmetric slew limit, so the
# fan EASES in and EASES out (predictive on the trend) instead of hunting --
# no fast ramp up then fast ramp down. At steady temp the duty holds constant
# (constant air -> constant temp). Hard safety slams to MAX before the 90C
# thermal_guard would cut voltage.
# Protocol: i2c-3 @0x10, duty->reg0x11 (0-100,0x64=100%), period reg0x15<-A8 61 C9,
# tach reg0x14 (4x u16 LE, RPM=30e6/count).
LOG=/data/fanctl.log; : > "$LOG"
BUS=3; ADDR=0x10
TARGET=95              # chip (temp_max) setpoint, degC -- within the 75-83 working band
MIN=50; MAX=100        # MIN floor 50% (~1600rpm): idle fans clearly audible + cooling margin
KP=6; KI=1; DSCALE=10  # velocity-PI gains (math in deci-degC); higher KP = react harder to the trend
SLEW_UP=12; SLEW_DN=1  # max duty %/tick: ramp UP fast (protect chips), ease DOWN slow (no overcool/hunt)
EMA_UP=2; EMA_DN=6     # ASYMMETRIC smoothing: track RISING temp fast (den 2), FALLING slow (den 6)
HARD_C=98; RESUME_C=93  # emergency: slam MAX by 98C so a transient never overshoots to ~102
TICK=4
STATUS=/sharefs/ipc6.log
HEARTBEAT=/tmp/mujina_chip_tmax  # minerd rewrites this every mining cycle = liveness beat
HB_TIMEOUT=20          # s: if the beat is older than this, mining is dead/stuck -> fans 100%
say(){ echo "$(date +%H:%M:%S) $*" >> "$LOG"; }
fan_period(){ i2cset -y $BUS $ADDR 0x15 0xa8 0x61 0xc9 i 2>/dev/null; }
fan_duty(){ i2cset -y $BUS $ADDR 0x11 "$(printf '0x%02x' "$1")" 2>/dev/null; }
fan_rpm(){ r=$(i2ctransfer -y $BUS w1@$ADDR 0x14 r8 2>/dev/null); [ -z "$r" ] && { echo "?"; return; }
  set -- $r; o=""; i=0; while [ $i -lt 4 ]; do c=$(( $(printf '%d' "$1") | ($(printf '%d' "$2") << 8) ))
  [ "$c" -gt 0 ] && o="$o $((30000000/c))" || o="$o 0"; shift 2; i=$((i+1)); done; echo "$o"; }

# single instance: kill any other fanctl copy (the old "siren" was duelling loops)
me=$$
for p in $(ps | grep 'fanctl.sh' | grep -v grep | awk '{print $1}'); do
  [ "$p" = "$me" ] || kill -9 "$p" 2>/dev/null
done

fan_period
T10=$((TARGET*10))
ts10=0; eprev=0; duty=55; emerg=0
fan_duty $duty
say "v9 CONST-TEMP start: target=${TARGET}C Kp=$KP Ki=$KI slew=+${SLEW_UP}/-${SLEW_DN} ema=1/$EMA_DEN hard=${HARD_C}"
while true; do
  # HEARTBEAT FAILSAFE: minerd rewrites $HEARTBEAT every mining cycle. If it is
  # missing or STALE (older than HB_TIMEOUT), mining is dead or stuck -- rtos
  # wedged, minerd crashed, enum lost, or stock mm_miner took over -- so there is
  # NO trustworthy chip temp and we must assume the worst: SLAM fans to 100%.
  now=$(date +%s); hbmt=$(date -r "$HEARTBEAT" +%s 2>/dev/null || echo 0)
  if [ $(( now - hbmt )) -gt $HB_TIMEOUT ]; then
    fan_period; fan_duty $MAX; ts10=0
    say "NO HEARTBEAT (beat age $((now-hbmt))s > ${HB_TIMEOUT}s) -> FANS 100%"; sleep $TICK; continue
  fi
  # Prefer the TRUE 160-chip max that mujina-minerd publishes to this file: the
  # rtos STATUS temp_max only covers the rotating ~12-chip window and bounces,
  # which made the fan hunt and overcool. Fall back to STATUS if it's absent.
  t=$(cut -d. -f1 "$HEARTBEAT" 2>/dev/null)
  case "$t" in ''|*[!0-9]*) t=$(grep "temp_max=" "$STATUS" 2>/dev/null | tail -1 | sed -n 's/.*temp_max=\([0-9]*\).*/\1/p') ;; esac
  if [ -z "$t" ]; then fan_period; fan_duty $MAX; say "no-temp->100"; sleep $TICK; continue; fi
  # per-mode target temp override (q_mode.sh writes /tmp/mujina_fan_target)
  if [ -r /tmp/mujina_fan_target ]; then
    ft=$(cat /tmp/mujina_fan_target 2>/dev/null)
    case "$ft" in ''|*[!0-9]*) : ;; *) [ "$ft" -ne "$TARGET" ] && { TARGET=$ft; T10=$((TARGET*10)); say "target->${TARGET}C"; } ;; esac
  fi
  # ASYMMETRIC smoothing in deci-degC: track a RISING temp fast (den EMA_UP=2)
  # so the fan reacts early to heat, but smooth a FALLING temp slowly (den
  # EMA_DN=6) so it does not hunt or overcool once the chips settle.
  if [ "$ts10" -eq 0 ]; then ts10=$((t*10));
  elif [ $((t*10)) -gt "$ts10" ]; then ts10=$(( ts10 + (t*10 - ts10) / EMA_UP ));
  else ts10=$(( ts10 + (t*10 - ts10) / EMA_DN )); fi
  # emergency hard override (safety beats smoothness)
  [ "$t" -ge "$HARD_C" ] && emerg=1
  [ "$t" -lt "$RESUME_C" ] && emerg=0
  if [ "$emerg" -eq 1 ]; then
    duty=$MAX; fan_period; fan_duty $duty
    say "t=${t}C ts=$((ts10/10))C duty=${duty}% EMERG rpm:[$(fan_rpm)]"; sleep $TICK; continue
  fi
  # velocity-form PI on smoothed temp: delta = (Kp*(e-eprev) + Ki*e)/DSCALE
  #   Kp*(e-eprev) reacts to the TREND (predictive); Ki*e removes steady offset.
  #   At steady temp e~eprev~0 -> delta~0 -> duty HOLDS (constant air).
  e=$(( ts10 - T10 ))
  delta=$(( (KP*(e - eprev) + KI*e) / DSCALE ))
  eprev=$e
  # asymmetric slew limit -> smooth, near-constant airflow (no surges)
  [ "$delta" -gt "$SLEW_UP" ] && delta=$SLEW_UP
  [ "$delta" -lt "-$SLEW_DN" ] && delta=$(( -SLEW_DN ))
  duty=$(( duty + delta ))
  [ "$duty" -gt "$MAX" ] && duty=$MAX
  [ "$duty" -lt "$MIN" ] && duty=$MIN
  fan_period; fan_duty $duty
  say "t=${t}C ts=$((ts10/10))C e=$((e/10)) d=${delta} duty=${duty}% rpm:[$(fan_rpm)]"
  sleep $TICK
done
