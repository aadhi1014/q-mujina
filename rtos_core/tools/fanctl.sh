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
TARGET=80              # chip (temp_max) setpoint, degC -- within the 75-83 working band
MIN=50; MAX=100        # MIN floor 50% (~1600rpm): idle fans clearly audible + cooling margin
KP=4; KI=1; DSCALE=10  # velocity-PI gains (math in deci-degC)
SLEW_UP=3; SLEW_DN=1   # max duty %/tick: ease in a touch faster than it eases out
EMA_DEN=6              # temp smoothing: ts += (t-ts)/EMA_DEN  (higher = smoother)
HARD_C=88; RESUME_C=84 # emergency: slam MAX before the 90C guard drops voltage
TICK=4
STATUS=/sharefs/ipc6.log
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
  t=$(grep "temp_max=" "$STATUS" 2>/dev/null | tail -1 | sed -n 's/.*temp_max=\([0-9]*\).*/\1/p')
  if [ -z "$t" ]; then fan_period; fan_duty $MAX; say "no-temp->100"; sleep $TICK; continue; fi
  # per-mode target temp override (q_mode.sh writes /tmp/mujina_fan_target)
  if [ -r /tmp/mujina_fan_target ]; then
    ft=$(cat /tmp/mujina_fan_target 2>/dev/null)
    case "$ft" in ''|*[!0-9]*) : ;; *) [ "$ft" -ne "$TARGET" ] && { TARGET=$ft; T10=$((TARGET*10)); say "target->${TARGET}C"; } ;; esac
  fi
  # heavy EMA smoothing in deci-degC -> ignores single-sample spikes
  if [ "$ts10" -eq 0 ]; then ts10=$((t*10)); else ts10=$(( ts10 + (t*10 - ts10) / EMA_DEN )); fi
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
