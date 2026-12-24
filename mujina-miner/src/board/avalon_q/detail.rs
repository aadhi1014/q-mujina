/// Per-chip detail for the dashboard's Info page -- JSON-friendly
/// reshaping of the IPC chip status (wire types stay as-is, no unit
/// conversion here; the page does that).
#[derive(Clone, Debug, Default, serde::Serialize)]
pub(crate) struct AvalonQChipDetail {
    pub chip: u8,
    pub temp_c: f32,
    pub volt_mv: f32,
    pub pll_cnt: [u8; 4],
    pub pll_freq: [u16; 4],
    pub nonce_timeout: u32,
    pub nonce_heartbeat: u32,
    pub nonce_data: u32,
    pub ghsspd: f32,
    pub spd_dh: f32,
}

/// Full chain + per-chip detail snapshot -- everything the dashboard's
/// Info page shows, sourced from the `IPC_MSG_STATUS` wire struct plus
/// the PSU rail power read and pool accept/reject counters. Built once per
/// status poll (~200ms) in `run_worker()`, stored in `Q_DETAIL`,
/// read by `dashboard.rs`'s `/detail` route. Kept separate from
/// the generic multi-board `BoardTelemetry` (api_client/types.rs), which
/// has no per-chip fields.
#[derive(Clone, Debug, Default, serde::Serialize)]
pub(crate) struct AvalonQDetail {
    pub ipc_connected: bool,
    pub paused: bool,
    pub asics_total: u32,
    /// Theoretical nameplate hashrate (PLL config * core count), GH/s.
    pub ghsmm: u32,
    /// Measured hashrate (SmartSpeed pass-count based), GH/s.
    pub ghsspd: u32,
    /// Internal SmartSpeed fail rate, percent.
    pub spd_dh: f32,
    pub temp_avg: f32,
    pub temp_max: f32,
    /// Last commanded (not read back) PLL frequency per domain, MHz.
    pub pll_freq_commanded: [u32; 4],
    /// Last commanded (not read back) core voltage, mV.
    pub voltage_mv_commanded: u32,
    pub err_crc: u32,
    pub nonce_read_err: u32,
    pub nonce_bad_len: u32,
    pub nonce_overflow: u32,
    /// Chain-wide only; no per-chip breakdown exists.
    pub regread_err: u32,
    pub chips: Vec<AvalonQChipDetail>,
    /// Per-chip health for ALL 160 chips (0=silent,1=alive,2=hashing),
    /// for the dashboard's full-chain grid.
    pub chip_health: Vec<u8>,
    /// Avalon Q PSU rail voltage, volts (legacy JSON field name).
    pub ina_bus_v: f64,
    pub ina_current_a: f64,
    pub ina_power_w: f64,
    pub shares_found: u32,
    pub shares_accepted: u64,
    pub shares_rejected: u64,
    pub difficulty: f64,
    pub job_id: Option<u32>,
    /// Highest difficulty achieved by any nonce this process has seen
    /// (session-scoped, resets on restart), regardless of whether it
    /// cleared the pool's share target. Tracked by the board worker.
    pub best_share_diff: f64,
}

pub(super) static Q_DETAIL: std::sync::Mutex<Option<AvalonQDetail>> = std::sync::Mutex::new(None);
/// Latest full detail snapshot, or `None` if no STATUS has arrived yet
/// (e.g. IPC not connected). Called from `dashboard.rs`'s `/detail`
/// route.
pub(crate) fn get_detail_snapshot() -> Option<AvalonQDetail> {
    Q_DETAIL.lock().unwrap_or_else(|e| e.into_inner()).clone()
}
