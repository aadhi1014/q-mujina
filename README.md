# mujina on the Avalon Q

> ## ⚠️ VERY ALPHA — THIS CAN PERMANENTLY BRICK YOUR MINER ⚠️
>
> This is **highly experimental, early-alpha** firmware built by reverse
> engineering. Flashing it replaces the stock firmware on **both** cores of the
> K230 and **there is a real chance it bricks your device.**
>
> - **No way back to stock.** This project does **not** ship Canaan's stock
>   firmware, and there is **no supported path to restore it.** Once you flash
>   mujina you should assume you **cannot** return the Q to its factory state.
> - **No warranty of any kind.** It may fail to boot, fail to mine, overheat,
>   damage hardware, or stop working after an update. You accept all risk.
> - **Only flash a Q you own and are fully prepared to lose.** Do not flash a
>   miner you depend on, one under warranty, or one you cannot afford to brick.
>
> By flashing anything from this repository you accept that it may destroy your
> device and that recovery may be impossible.

Open-source Bitcoin mining firmware for the **Avalon Q** (Canaan K230 SoC,
160 × A3197S ASICs).

A fork of [256foundation/mujina](https://github.com/256foundation/mujina)
ported to the Avalon Q. The Q's K230 is a dual-core RISC-V64: a **big core**
running bare-metal firmware that drives the ASIC chain, and a **little core**
running Linux. The stock Q ships closed firmware on both cores — this replaces
it end to end, built by independently reverse-engineering the device (GPIO/UART
map, the A3197S wire protocol, PLL/voltage tables, PSU/fan hardware).

**This repo is self-contained**: all the source to build, image, and flash a
working Q miner on your own machine. Start with **[AGENTS.md](AGENTS.md)** — the
complete compile → image → flash guide.

## What works

- **160/160 A3197S chips enumerate deterministically** on every boot (a
  stock-style ~5 s rail power-on-reset gives a clean POR — no enum "lottery").
- **Mines ~50 TH/s** at base PLL with **0 hardware errors**; scales up with
  PLL + rail voltage toward stock's ~95 TH/s envelope.
- **Live web dashboard** at `http://<device-ip>:7785/dashboard` — per-chip
  hashrate / temperature, pool shares, and tuning.
- **Clock-independent bring-up**: the stall watchdog uses a monotonic clock, so
  it never depends on NTP/WiFi. (The Q boots at 1970 and only steps to real time
  if it can reach a time server; a wall-clock watchdog false-fired on that jump
  and killed enumeration — this one is immune.)

## Repo layout

| Path | What |
|---|---|
| `rtos_core/` | Big-core firmware (`rtos_core.elf`): A3197S enumeration, job/nonce framing over UART, PLL/voltage control, IPC to Linux. Plus device scripts — `tools/run_q5.sh` (bring-up), `fanctl.sh`, `thermal_guard.sh`, `q_mode.sh` (modes) — and the image packer `tools/pack_firmware_bundle.py`. |
| `mujina-miner/` | The `mujina-minerd` daemon (Rust): Stratum v1 pool client, job source, scheduler, REST API, served dashboard, and the Avalon Q board driver. |
| `mujina-dashboard/` | Standalone Python dashboard (optional; `mujina-minerd` serves its own on :7785). |
| `deploy/` | Network firmware-update guard with automatic rollback on a bad boot. |
| `nano3s_ui/`, `nano3s_doom/`, `fb_hijack/` | LCD / UI extras (shared lineage with the Nano3s port). |

## Build, image, and flash

See **[AGENTS.md](AGENTS.md)** for the full, self-contained procedure. In short:

1. Install the **K230 RT-Smart toolchain** (the only one that boots `rtos_core.elf`)
   + the Rust `riscv64gc-unknown-linux-gnu` target — links and a Lima/WSL VM
   setup are in AGENTS.md.
2. Fetch the one vendor lib: `rtos_core/tools/install_sdk.sh` (Canaan's
   `libipcmsg_slave.a` from Kendryte's public SDK).
3. Build `rtos_core.elf` (`make BOARD=q`) and `mujina-minerd` (cargo cross-build
   with the bundled `libudev_stub.c`).
4. Pack a firmware image with `pack_firmware_bundle.py` → an `MJBUNDL2` bundle.
5. **Flash**: upload the bundle from the dashboard's Firmware page (auto-rollback
   if the miner doesn't come up healthy), or bootstrap from stock over SSH
   (file swap + reboot) — both documented in AGENTS.md.

> `rtos_core.elf` (big core) and `mujina-minerd` (little core) talk over the K230
> IPC mailbox and **must be an IPC-compatible pair** — build/ship them from the
> same tree. A mismatched pair enumerates then dies before mining.

## Operating notes

- **Rail voltage** — PSU on i2c-2 `0x2c` reg `0x12` (centivolts). Stock-matched:
  Eco 23.12 V, Standard 23.31 V, Full 24.13 V. `run_q5.sh` sets the boot default.
- **Modes** — `rtos_core/tools/q_mode.sh <eco|standard|full>` ramps PLL gently
  (big jumps wedge the chain) and sets the matching rail + fan target.
- **Thermal** — `thermal_guard.sh` forces fans to max and steps the rail down at
  ≥ 90 °C; ~85 °C is a fine running temperature. Reduce PLL only after a *real*
  hardware error (rising err_crc/nre/nbl/nov/rre), never for temperature alone —
  manage heat with fans and voltage.
- **Power topology** — 40S4P: one shared ~24 V rail across 40 series domains × 4
  parallel chips, so the rail knob divides by 40; frequency and fans are the real
  thermal levers.

## Pool configuration

`mujina-minerd` takes its pool from the dashboard or env vars:

```bash
MUJINA_POOL_URL="stratum+tcp://pool.example.com:3333" \
MUJINA_POOL_USER="your-address.worker" \
mujina-minerd
```

`MUJINA_POOL_USER` defaults to `mujina-testing` and `MUJINA_POOL_PASS` to `x`, so
only `MUJINA_POOL_URL` is strictly required. The REST API binds `127.0.0.1:7785`
by default (`MUJINA_API_LISTEN` to change); the `/api/v0/` prefix signals it's
still in flux.

## Why open firmware

You bought the hardware, but the firmware running it is closed — you can't read,
audit, or change it. Mujina is one open-source codebase to run mining hardware
you own: read every line, modify it without permission, control it through a
documented API, and pay no dev fee. Own your firmware.

## License & credit

GPL-3.0-or-later — see [LICENSE](LICENSE). This is a fork of the 256 Foundation's
[mujina](https://github.com/256foundation/mujina); upstream authorship and the
mujina mascot (© Ryan Kuester, [mujina-logo-set](https://github.com/rkuester/mujina-logo-set),
used with permission) are preserved. For general mujina architecture, REST API
reference, and community, see the upstream project.
