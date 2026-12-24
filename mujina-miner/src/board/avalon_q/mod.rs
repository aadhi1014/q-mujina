//! Avalon Q telemetry is available on every host; hardware requires RISC-V Linux.

mod detail;
pub(crate) use detail::get_detail_snapshot;

#[cfg(all(feature = "avalon_q", target_arch = "riscv64", target_os = "linux"))]
mod driver;
#[cfg(all(feature = "avalon_q", target_arch = "riscv64", target_os = "linux"))]
pub(crate) use driver::*;
