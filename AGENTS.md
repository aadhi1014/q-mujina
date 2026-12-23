# AGENTS.md — Avalon Q mujina: compile, make the image, and flash

> **⚠️ VERY ALPHA — CAN BRICK YOUR MINER, WITH NO WAY BACK TO STOCK.**
> This is early, reverse-engineered firmware. Flashing replaces the stock firmware
> on both K230 cores and may brick the device. This repo does **not** provide
> Canaan's stock firmware and there is **no supported way to restore it** — assume
> a flash is irreversible. No warranty. Only flash a Q you own and are prepared to
> lose. See the README for the full warning.

This is the operational guide for the **Avalon Q** port of mujina: how to build
the two binaries, pack them into a firmware image, and flash it onto a Q. It is
written so a fresh agent (or a human) can reproduce a working, mining build from
a clean checkout.

> This file is self-contained: toolchains, both binary builds, image packing,
> and flashing. On a PC, `rtos_core/build_wsl.sh` wraps the rtos_core build for WSL.

---

## 0. What a working Q build is (read this first)

mujina on the Q is **two binaries that must be an IPC-compatible pair**:

| Binary | Core | Built with | Role |
|---|---|---|---|
| `rtos_core.elf` | BIG (RT-Smart) | K230 SDK RT-Smart toolchain (GCC 12.0.1) | drives the 160-chip A3197S chain over UART; enum, PLL, nonces |
| `mujina-minerd` | LITTLE (Linux) | Rust `riscv64gc-unknown-linux-gnu` | stratum/pool, job source, PSU/fan shims, dashboard, IPC master |

They talk over the K230 IPC mailbox. **A mismatched pair does not mine** — it
connects, exchanges a few messages, then the big core dies before enumeration
(observed with an `rtos_core.elf` built from a different source tree than the
`mujina-minerd` it was paired with). Always build/ship them from the **same
source tree**, or reuse a known-good pair.

**Last verified-good pair (2026-12-18), the one this repo's HEAD builds:**
- `rtos_core.elf` = branch `avalon-q-canonical-source` (base `e6a667c` C source +
  the monotonic stall-watchdog). Mines 160/160, ~50 TH/s at base PLL, 0 HW errors.
- `mujina-minerd` = `ee4a5429…` (the one that shipped Dec-10). Build it from the
  same tree with the steps below, or reuse the provided binary.

The key fix in this build: the stall watchdog is now **monotonic** (`stage6_mono_sec()`),
so it no longer depends on the wall clock. The Q boots at 1970 and only jumps to
real time if NTP can reach a server (needs network/WiFi); the old wall-clock
watchdog false-fired on that jump and killed enum. This build is immune — it
mines with or without a synced clock.

---

## 1. Toolchain (the one thing that matters)

`rtos_core.elf` **only boots** when built with the **K230 SDK RT-Smart toolchain**
`riscv64-unknown-linux-musl-rv64imafdcv-lp64d-20230420` (GCC 12.0.1). musl.cc,
Ubuntu `riscv64-linux-gnu-gcc`, and RT-Thread's newer toolchains all compile and
link cleanly but the big core never reaches `run_stage0()` (nothing new in
`/sharefs/hello.log`) and minerd blocks forever on "connecting to rtos_core".

    https://github.com/kendryte/canmv_k230/releases/download/v1.1/riscv64-unknown-linux-musl-rv64imafdcv-lp64d-20230420.tar.bz2

Unpacks to `riscv64-linux-musleabi_for_x86_64-pc-linux-gnu/` (the dir name the
Makefile expects). It's an x86_64 binary — on Apple Silicon it runs under Rosetta
inside a Lima VM.

### Build host setup (Apple Silicon via Lima — one time)

```sh
brew install lima
limactl start --name=nanobuild --vm-type=vz --rosetta --cpus=8 --memory=8 \
    --disk=40 --tty=false template:ubuntu-24.04
limactl shell nanobuild
```

Inside the VM (Ubuntu 24.04 arm64):

```sh
sudo apt-get install -y build-essential gcc-riscv64-linux-gnu \
    libc6-dev-riscv64-cross pkg-config rsync curl git
# amd64 runtime so the x86_64 RT-Smart toolchain runs under Rosetta
sudo dpkg --add-architecture amd64
sudo sed -i 's|^Types: deb$|Types: deb\nArchitectures: arm64|' /etc/apt/sources.list.d/ubuntu.sources
printf 'Types: deb\nURIs: http://archive.ubuntu.com/ubuntu/\nSuites: noble noble-updates noble-security\nComponents: main universe\nArchitectures: amd64\nSigned-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n' \
    | sudo tee /etc/apt/sources.list.d/amd64.sources
sudo apt-get update && sudo apt-get install -y libc6:amd64 libstdc++6:amd64 zlib1g:amd64 libzstd1:amd64
# Rust + the riscv target for mujina-minerd
curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal
rustup target add riscv64gc-unknown-linux-gnu
# unpack the K230 toolchain (downloaded above) to ~/tc/k230rtt/
mkdir -p ~/tc/k230rtt && tar -C ~/tc/k230rtt -xjf riscv64-unknown-linux-musl-*.tar.bz2
```

On a PC, use WSL (Ubuntu) with the same packages; `rtos_core/build_wsl.sh` sets
`PATH` to a sibling `toolchain/` dir and runs the rtos_core build.

### Repo layout for the build

`mujina-miner/build.rs` expects `rtos_core` two dirs above the crate, so lay the
checkout out as `<x>/mujina-upstream/`:

```sh
mkdir -p ~/b/nano
rsync -a --exclude target --exclude .git /path/to/q-mujina/ ~/b/nano/mujina-upstream/
ln -sfn ~/b/nano/mujina-upstream/rtos_core ~/b/nano/rtos_core
```

### Vendor SDK library (one time)

`rtos_core` links Canaan's slave-side `libipcmsg_slave.a`, which is **not** in
this repo. Fetch it from Kendryte's public SDK:

```sh
cd ~/b/nano/mujina-upstream/rtos_core && bash tools/install_sdk.sh
# -> vendor/sdk_resource/lib/libipcmsg_slave.a
```

---

## 2. Compile `rtos_core.elf`

From the layout above (`~/b/nano/mujina-upstream/rtos_core`):

```sh
cd <x>/mujina-upstream/rtos_core
PATH=$HOME/tc/k230rtt/riscv64-linux-musleabi_for_x86_64-pc-linux-gnu/bin:$PATH \
    make clean && make BOARD=q CC=riscv64-unknown-linux-musl-gcc
# -> build/rtos_core.elf  (~540 KB)
```

- **`BOARD=q` is mandatory** (defines `BOARD_AVALON_Q`: GPIO2 reset, /dev/uart1,
  160 chips). Omitting it builds the Nano3s variant, which will not run the Q.
- The `has a LOAD segment with RWX permissions` linker warning is **normal**.
- Run `make clean` after any change to `include/*.h` — a header-only edit does
  not always retrigger a recompile and you can silently ship the old object.

## 3. Compile `mujina-minerd`

Rust cross-build. There is no static libudev for the cross target, so link the
repo's `libudev_stub.c` via a pkg-config file, then build:

```sh
# one-time: build the libudev stub + a pkg-config file for it
U=$HOME/tc/udevstub; mkdir -p $U/pkgconfig
riscv64-linux-gnu-gcc -O2 -c ~/b/nano/mujina-upstream/libudev_stub.c -o $U/udev.o
riscv64-linux-gnu-ar rcs $U/libudev.a $U/udev.o
printf 'prefix=%s\nlibdir=%s\nName: libudev\nDescription: stub\nVersion: 255\nLibs: -L%s -ludev\nCflags:\n' $U $U $U > $U/pkgconfig/libudev.pc

# build mujina-minerd (static: the device glibc is 2.33)
export CARGO_TARGET_RISCV64GC_UNKNOWN_LINUX_GNU_LINKER=riscv64-linux-gnu-gcc
export CC_riscv64gc_unknown_linux_gnu=riscv64-linux-gnu-gcc
export PKG_CONFIG_ALLOW_CROSS=1 PKG_CONFIG_PATH=$U/pkgconfig
export RUSTFLAGS="-C target-feature=+crt-static -L $U"
cd ~/b/nano/mujina-upstream/mujina-miner
cargo build --release --target riscv64gc-unknown-linux-gnu --features avalon_q --bin mujina-minerd
riscv64-linux-gnu-strip --strip-all -o mujina-minerd.stripped \
    ../target/riscv64gc-unknown-linux-gnu/release/mujina-minerd
```

> **Build with `--features avalon_q` (that feature ALONE — not `nano3s`, not
> both).** The Q has its own self-contained board driver
> (`mujina-miner/src/board/avalon_q/`) that `run_q5.sh` activates by exporting
> `MUJINA_AVALON_Q_ENABLE=1`; it brings its own copy of the chip structs and
> reuses the IPC shim (`rtos_core/tools/nano3s_ipc_shim.c`, compiled whenever
> either board feature is on). Two traps:
> - `--features nano3s` **alone** → no Q board driver compiled in → minerd logs
>   `nano3s board not configured`, enumeration never starts, rtos sits in
>   `phase=init`.
> - `--features nano3s,avalon_q` (**both**) → it mines, but the dashboard's
>   per-chip detail selector is `avalon_q only when nano3s is off`, so with both
>   on it reads the **nano3s** board's snapshot, which is empty (that worker
>   never runs) → the Info page and `/data` show **zero chips**. Build the
>   `avalon_q` feature by itself.

If you only changed `rtos_core` (the common case), **reuse the existing
`mujina-minerd`** instead of rebuilding — keeping the known-good minerd avoids
re-introducing a pairing mismatch.

---

## 4. Make the image (firmware bundle)

The Q's native image format is a **`MJBUNDL2`** bundle: minerd + harness +
rtos_core concatenated, applied in a single reboot with automatic rollback.

```sh
python3 rtos_core/tools/pack_firmware_bundle.py --out mujina_q.bundle \
    --rtos-core   build/rtos_core.elf \
    --mujina-minerd mujina-minerd.stripped
# -> mujina_q.bundle  (MJBUNDL2, ~19 MB: minerd ~19 MB + rtos ~0.5 MB)
```

- Any section may be omitted (e.g. rtos-only), but **ship the pair together**
  unless you are certain the device already has a matching minerd.
- A minerd/harness-only bundle can use `MJBUNDL1` (no `--rtos-core`) for devices
  whose firmware predates rtos_core-in-bundle support.

---

## 5. Flash it

### Method A — update a device already running mujina (easiest)

Upload the bundle from the dashboard's **Firmware** page, or:

```sh
curl -X POST --data-binary @mujina_q.bundle \
    -H "Content-Type: application/octet-stream" \
    http://<device-ip>/api/v0/firmware/bundle
```

The device saves each replaced binary as `<path>.prev` and
`deploy/update_guard.sh` **rolls back automatically** if the miner isn't healthy
within 5 min of the reboot (log: `/data/update_guard.log`). `update_guard.sh`
must have been installed once to `/mntapp/release/linux/app/` (see commit that
added `deploy/update_guard.sh`).

### Method B — first install onto a STOCK Q (bootstrap over SSH)

A stock Q has no mujina firmware page yet, so bootstrap by swapping files. The
Q keeps two in-sync copies of the boot payload — **write both** `/sharefs` and
`/mntapp/release/rtt`:

```sh
IP=<device-ip>; PW=<root-pw>        # SSH: dropbear, root login
SSH="sshpass -p $PW ssh -o StrictHostKeyChecking=no root@$IP"
SCP="sshpass -p $PW scp -o StrictHostKeyChecking=no"

# 1) binaries + scripts
$SCP rtos_core.elf        root@$IP:/sharefs/rtos_core.elf
$SCP mujina-minerd        root@$IP:/data/mujina-minerd
$SCP rtos_core/tools/run_q5.sh   root@$IP:/data/run_q5.sh
$SCP rtos_core/tools/fanctl.sh   root@$IP:/data/fanctl.sh

$SSH 'cp /sharefs/rtos_core.elf /mntapp/release/rtt/rtos_core.elf
      # keep a stock fallback of init.sh the first time:
      [ -f /sharefs/init.sh.stock ] || cp /sharefs/init.sh /sharefs/init.sh.stock
      # mujina init = run rtos in foreground:
      printf "cd /sharefs\n./rtos_core.elf --ipc6loop\n" | tee /sharefs/init.sh /mntapp/release/rtt/init.sh
      chmod +x /data/run_q5.sh /data/fanctl.sh
      sync'

# 2) reboot into mujina
$SSH 'reboot'

# 3) after it comes back (~1-4 min), launch the little-core side:
$SSH 'nohup setsid sh /data/run_q5.sh </dev/null >/data/run_q5.out 2>&1 &'
```

`init.sh` launches `rtos_core.elf` at boot (it blocks waiting for the IPC peer);
`run_q5.sh` brings up the PSU rail (stock-style 5 s power-cycle for a clean POR),
fans, the watchdog hold, and `mujina-minerd`, which connects and triggers
enumeration.

**To revert to stock:** `cp /sharefs/init.sh.stock /sharefs/init.sh` (and the
`/mntapp/release/rtt` copy), then reboot.

---

## 6. Verify it's mining

```sh
$SSH 'tail -5 /sharefs/ipc6.log; grep -c "Share accepted" /data/mujina.log'
```

Look for:
- `chain CLEAN -- 160/160 chips enumerated and addressed`
- `entering mining loop`
- `STATUS ghsmm=… err_crc=0 (nre=0 nbl=0 nov=0 rre=0)` — **error counters are the
  ground truth; they must stay 0**
- `Share accepted.` incrementing in `/data/mujina.log` — this, not `ghsspd`, is
  proof of real mining (`ghsspd` can read 0/sticky for the first minute or two).

Dashboard: `http://<device-ip>:7785/dashboard` (mujina serves on :7785; stock's
:80 is dead under mujina).

---

## 7. Operating notes

**Rail voltage — use the stock mapping, don't over-volt.** The rail is PSU
`i2c-2 @0x2c reg 0x12` (centivolts word). `run_q5.sh` defaults the operating rail
to **23.31 V** (`0x091b`) for the base PLL — verified 0 HW errors + ~52 TH/s +
cooler than 24.4 V. Stock's per-mode rails:

| Stock mode | Favg | rail | centivolts |
|---|---|---|---|
| Eco | ~277 MHz | 23.12 V | `0x0908` |
| Standard | ~394 MHz | 23.31 V | `0x091b` |
| Full | ~499 MHz | 24.13 V | `0x096d` |

Each higher mode steps **voltage and frequency up together** — raise the rail
only when you raise the PLL. Set live: `i2cset -y 2 0x2c 0x12 0x091b w`.

**Modes:** `rtos_core/tools/q_mode.sh <eco|standard|full>` ramps PLL gently (big
jumps wedge the chain) and sets the matching rail + fan target on a running miner.

**Thermal policy:** ~85 °C is fine to run at; 90 °C is the intervention line
(`thermal_guard.sh`: fans max + rail −0.2 V). **Reduce PLL only after a real HW
error** (err_crc/nre/nbl/nov/rre rising) with a marginal rail — never for
temperature alone (manage heat with fans/voltage).

**(Re)launching mujina:** always **reboot + relaunch `run_q5`**. Never hot-swap
`mujina-minerd` in place — killing it tears down the watchdog hold → watchdog
bite → reboot, and can wedge rtos.

**Power topology:** 40S4P — one shared ~24 V rail across 40 series domains ×4
parallel; the rail knob divides by 40, so frequency + fans are the real thermal
levers, not undervolt.
