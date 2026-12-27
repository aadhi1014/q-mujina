#!/bin/sh
# Mujina launcher v6 (q4) for Avalon Q. CORRECT watchdog handling: use the
# purpose-built wdt_disable_hold helper, which replays the SAME ioctl the vendor
# mm_miner uses on SIGTERM -- ioctl(WDIOC_SETOPTIONS, WDIOS_DISABLECARD) -- to
# genuinely DISABLE /dev/watchdog (+ /dev/watchdog0) and hold the fd open forever
# (never close -> no nowayout re-arm). This is required because we kill mm_miner
# with -9 (SIGTERM poisons the ASIC chain), which skips mm_miner's own disable.
# NO petting loop, NO exclusive-open race.
LOG=/data/mujina.log
exec >> "$LOG" 2>&1
echo "==================== $(date) run_q5.sh (v8 NO-RERAMP cold-POR test) start ===================="

# 1) KILL STOCK with -9 (chain health). mm_miner has no respawner (ppid=1).
killall -9 mujina-minerd 2>/dev/null
i=0; while [ $i -lt 6 ]; do killall -9 mm_miner cg_miner 2>/dev/null; pidof mm_miner >/dev/null 2>&1 || break; sleep 1; i=$((i+1)); done
sleep 2
echo "after kill: mm=$(pidof mm_miner||echo none) cg=$(pidof cg_miner||echo none)"

# 2) DISABLE + HOLD the watchdog via the vendor ioctl (wdt_disable_hold).
WDLOG=/data/wdt_disable_hold.out; : > "$WDLOG"
setsid /data/wdt_disable_hold >>"$WDLOG" 2>&1 &
WDPID=$!
echo "wdt_disable_hold pid $WDPID"
sleep 2

# 3) GATE: confirm the watchdog was actually disabled before proceeding.
if ! grep -q "disabled /dev/watchdog" "$WDLOG" 2>/dev/null; then
  echo "FATAL: wdt_disable_hold did not confirm disable -- output:"; cat "$WDLOG"
  echo "       aborting (refuse to run with watchdog possibly still armed)"; exit 1
fi
if ! kill -0 "$WDPID" 2>/dev/null; then
  echo "FATAL: wdt_disable_hold exited (fd not held) -- output:"; cat "$WDLOG"; exit 1
fi
echo "watchdog DISABLED and held by pid $WDPID:"; cat "$WDLOG"

# 4) fans
i2cset -y 3 0x10 0x15 0xa8 0x61 0xc9 i 2>/dev/null
for r in 0x11 0x12 0x13; do i2cset -y 3 0x10 $r 0x64 2>/dev/null; done
[ -x /data/fanctl.sh ] && sh /data/fanctl.sh >>/data/fanctl.boot 2>&1 &
# OLED (SPI SSD1306) + WS2812 status-LED live updater
[ -x /data/oled_stats.sh ] && setsid sh /data/oled_stats.sh </dev/null >/data/oled_stats.out 2>&1 &

# 5) STOCK-STYLE ~5s FULL RAIL POWER-CYCLE for a clean chip power-on-reset before enum.
#    User confirmed on HW (2026-12-14): stock does ONE deliberate ~5s rail OFF->ON right
#    before enum; that clean POR is why stock enumerates FIRST TRY (no lottery). The old
#    "no off / preserve cold-boot POR" experiment (below) does NOT survive a warm reboot
#    (stock->mujina): the chips come up half-latched -> enum=0/160 for many attempts
#    (the lottery we saw: CLEAN only on attempt 6/10). So give the chips a genuine POR:
#    full rail OFF, hold ~5s (matches stock / Canaan Avalon_mm miner_launch), then back
#    ON at VOL_ENUM. rtos attempt-1 then enumerates on THIS fresh POR (rail stays at
#    VOL_ENUM until the step-6b coupler drives 24.4V after "chain CLEAN", so the POR is
#    preserved through the ~minute until rtos enumerates).
echo "rail before: onoff=$(i2cget -y 2 0x2c 0x02 2>/dev/null) vout=$(i2cget -y 2 0x2c 0x07 w 2>/dev/null)"
# STOCK-REPLICA ENUM RAIL SEQUENCE (i2c-sniffed from stock firmware 2026-12-23):
#   stock pre-stages the setpoint to VOL_ENUM 25.00V (0x09c4) WHILE OFF, drains the
#   rail to ~0, then does TWO power-on cycles at 25.00V (on -> drain -> on) before
#   enumerating, and only AFTER enum drops to its operating rail. This replaces the
#   old single-POR @ 21.49V (mujina used to enum LOW then raise; stock enums HIGH
#   then lowers). step 6b still drops to RAIL_OP (operating V) after "chain CLEAN".
VOL_ENUM=0x09c4   # 2500 = 25.00V, stock's sniffed enum voltage
i2cset -y 2 0x2c 0x02 0x00 2>/dev/null          # rail OFF
sleep 2
i2cset -y 2 0x2c 0x12 $VOL_ENUM w 2>/dev/null   # pre-stage 25.00V setpoint while OFF (stock does this)
echo "rail OFF @ staged VOL_ENUM 2500; draining 4s..."; sleep 4
i2cset -y 2 0x2c 0x02 0x01 2>/dev/null          # POR cycle 1: ON -> 25.00V
echo "POR1 ON: vout=$(i2cget -y 2 0x2c 0x07 w 2>/dev/null)"; sleep 2
i2cset -y 2 0x2c 0x02 0x00 2>/dev/null          # OFF (drain between cycles, stock-style)
echo "POR1 OFF; draining 3s..."; sleep 3
i2cset -y 2 0x2c 0x02 0x01 2>/dev/null          # POR cycle 2: ON -> 25.00V (enum rail, held through enum)
echo "POR2 ON @ VOL_ENUM 2500: onoff=$(i2cget -y 2 0x2c 0x02 2>/dev/null) vout=$(i2cget -y 2 0x2c 0x07 w 2>/dev/null)"; sleep 3
for r in 0x11 0x12 0x13; do i2cset -y 3 0x10 $r 0x64 2>/dev/null; done

# 6) pool creds -- read mujina's own pool.conf (stock cgminer.conf removed).
#    minerd also reads /data/userconfig/pool.conf directly; this env is a fallback.
URL=$(sed -n 's/^url=\(.*\)/\1/p'  /data/userconfig/pool.conf 2>/dev/null | head -1)
USR=$(sed -n 's/^user=\(.*\)/\1/p' /data/userconfig/pool.conf 2>/dev/null | head -1)
PSW=$(sed -n 's/^pass=\(.*\)/\1/p' /data/userconfig/pool.conf 2>/dev/null | head -1)
export MUJINA_AVALON_Q_ENABLE=1 MUJINA_AVALON_Q_MODE=0 MUJINA_USB_DISABLE=1 MUJINA_LOG=debug,tower_http=warn,hyper=warn,h2=warn MUJINA_API_LISTEN=0.0.0.0:7785
export MUJINA_POOL_URL="$URL" MUJINA_POOL_USER="$USR" MUJINA_POOL_PASS="$PSW"
echo "pool url=$URL user=<redacted>"

# 6b) RAIL->OPERATING-VOLTAGE coupler (V-with-F so the PLL can LOCK -> nonces).
#     EXPERIMENT 2026-12-10: no-nonce root cause = SET_MODE ramps PLL to ~[267..327]MHz
#     while the rail sits at VOL_ENUM 21.49V -> PLL can't lock -> SmartSpeed core-dist 0
#     -> ZERO nonce frames (docs/avalon-q-port 2026-12-05). mujina's IPC SET_VOLTAGE is a
#     NO-OP on the Q; the ONLY real knob is PSU reg 0x12 via i2c-2. So: wait for enum
#     CLEAN, then DRIVE the rail to operating 24.4V and HOLD it through the PLL ramp
#     window (phase=ramp lasts ~20s before CORE_RST). Started BEFORE enum so it is armed;
#     it only forces 24.4V AFTER "chain CLEAN" (never during enum, so it can't fight the
#     VOL_ENUM rail-recycle retries).
RAIL_OP=0x0969   # 2331 = 23.31V operating (stock Standard rail). Verified 0 HW err + ~52TH/s at base PLL [267,287,307,327], cooler than 24.4V. Stock map: Eco=0x0908/23.12V, Standard=0x091b/23.31V, Full=0x096d/24.13V. q_mode.sh adjusts per mode.
(
  # wait up to 90s for the first clean enum
  n=0; while [ $n -lt 90 ]; do
    grep -q "chain CLEAN" /sharefs/ipc6.log 2>/dev/null && break
    sleep 1; n=$((n+1))
  done
  echo "rail-coupler: enum CLEAN seen (after ${n}s) -> driving+holding rail $RAIL_OP (operating V) for PLL lock"
  # hold the operating voltage through the ramp + into steady mining (~180s of re-assert)
  h=0; while [ $h -lt 90 ]; do
    i2cset -y 2 0x2c 0x12 $RAIL_OP w 2>/dev/null
    sleep 2; h=$((h+1))
  done
  echo "rail-coupler: hold loop done; rail left at $(i2cget -y 2 0x2c 0x12 w 2>/dev/null), vout=$(i2cget -y 2 0x2c 0x07 w 2>/dev/null)"
) &
echo "rail-coupler pid $!"

# 7) supervised mujina-minerd
( while true; do echo "=== $(date) launch mujina-minerd ==="; /data/mujina-minerd; echo "=== exited rc=$? relaunch 3s ==="; sleep 3; done ) &
echo "supervisor pid $!"
echo "==================== run_q5 (no-reramp + rail-coupler) bring-up dispatched ===================="
