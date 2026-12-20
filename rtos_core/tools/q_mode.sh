#!/bin/sh
# Avalon Q -- mujina MODE PRESETS replicating stock eco/standard/full.
# Usage: q_mode.sh <eco|standard|full>
#
# Applies to a RUNNING mujina:
#   - rail voltage via i2c-2 0x2c reg 0x12 (24V format, centivolts)
#   - per-mode fan target temp -> /tmp/mujina_fan_target (read live by fanctl v10)
#   - PLL ramped GENTLY to the mode's top frequency (big single jumps WEDGE the
#     chain -- see docs/AVALON_Q_PLL_THERMAL / q-pll-thermal-ceiling memory).
# Profiles mirror stock SF0/rail/TarT (see docs/AVALON_Q_STOCK_PROFILE_AND_MODES.md).
#
# "ish": mujina drives the chains differently from stock, so the FULL preset's real
# rate may plateau ~84 TH/s (stock ~95 by regulating TAvg + letting TMax ride ~100),
# and mujina has no MPO power-cap loop yet. Frequency/voltage/fan-target match stock.

CTL=/tmp/mujina_control; FT=/tmp/mujina_fan_target
case "$1" in
  eco)      TOP=291; RAIL=0x0908; FANT=65 ;;   # stock Eco:      800W / 65C / 23.12V / ~45 TH
  standard) TOP=414; RAIL=0x091b; FANT=80 ;;   # stock Standard: 1300W / 80C / 23.31V / ~75 TH
  full)     TOP=531; RAIL=0x0988; FANT=85 ;;   # mujina Full: 24.40V (stock uses 24.13V; mujina
                                               # wants more rail at this freq -- still shows
                                               # ~8-11% dead-hash/reject, see docs. ~96 ghsmm/~88 real)
  *) echo "usage: $0 eco|standard|full"; exit 1 ;;
esac

# 1) fan target (fanctl v10 picks it up within a tick)
echo "$FANT" > "$FT"
# 2) rail voltage (24V format)
i2cset -y 2 0x2c 0x12 "$RAIL" w 2>/dev/null
echo "$(date +%H:%M:%S) mode=$1 rail=$RAIL fan_target=${FANT}C top=${TOP}MHz -- applying"

# mode profile = [top-60, top-40, top-20, top]  (matches stock's ~20-MHz bucket spread)
emit(){ printf "tune:%s,%s,%s,%s,,,\n" "$(( $1-60 ))" "$(( $1-40 ))" "$(( $1-20 ))" "$1" > "$CTL"; }

ANCHOR=327   # known-good safe top freq to ramp from
if [ "$TOP" -le "$ANCHOR" ]; then
  emit "$TOP"                       # lowering frequency is safe -> set directly
  echo "  set directly: [$((TOP-60)),$((TOP-40)),$((TOP-20)),$TOP]"
else
  cur=$ANCHOR
  emit "$cur"; sleep 8              # anchor first
  while [ "$cur" -lt "$TOP" ]; do
    cur=$(( cur + 20 )); [ "$cur" -gt "$TOP" ] && cur=$TOP
    emit "$cur"
    echo "  ramp step top=${cur}MHz"
    sleep 20                        # let each step lock before the next
  done
fi
echo "mode $1 applied: PLL [$((TOP-60)),$((TOP-40)),$((TOP-20)),$TOP] @ rail $RAIL, fan target ${FANT}C"
