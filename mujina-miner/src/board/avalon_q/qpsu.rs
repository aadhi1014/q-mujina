//! Direct Avalon Q mains-PSU (PSU4100-G3) control over `/dev/i2c-2` @ 0x2c.
//!
//! This REPLACES the nano3s DC/DC voltage path (`nano3s_ipc_shim`'s
//! `SET_VOLTAGE -> i2cset -y 3 0x48 ...`), which targets hardware that does
//! not exist on the Avalon Q (the enum bring-up logged `i2cset ... 0x48 ->
//! Write failed`). On the Q the ASIC core rail is the mains PSU on i2c-2.
//!
//! Register map and transaction shape are taken verbatim from the stock
//! `mm_miner` `platform/power_i2c.c`, verified by disassembly of
//! `power_set_reg`/`power_set_vol`/`power_set_onoff`/`power_set_over_load`:
//!   - slave 0x2c on /dev/i2c-2
//!   - reg 0x12 (18) = voltage setpoint, u16 LE, 10 mV units  (power_set_vol, len 2)
//!   - reg 0x02 (2)  = on/off, 1 byte (1 = on)                (power_set_onoff, len 1)
//!   - reg 0x24 (36) = over-load limit, u16 LE, Watts          (power_set_over_load, len 2)
//!   - reg 0x07 = Vout (u16 LE, 10 mV), 0x09 = Pout (u16 LE, W), 0x08 = temp (u16 LE, degC)
//!   - writes = I2C_RDWR one message [reg, bytes..]; reads = write[reg] + read 2 LE.

use std::io;
use std::os::unix::io::RawFd;

const I2C_BUS: &str = "/dev/i2c-2";
const PSU_ADDR: u16 = 0x2c;

const REG_VSET: u8 = 0x12; // u16 LE, 10 mV units
const REG_ONOFF: u8 = 0x02; // 1 byte, 1 = on
const REG_OVERLOAD: u8 = 0x24; // u16 LE, Watts
const REG_VOUT: u8 = 0x07; // u16 LE, 10 mV
const REG_POUT: u8 = 0x09; // u16 LE, Watts
const REG_TEMP: u8 = 0x08; // u16 LE, degC
const REG_12V_AUX: u8 = 0x06; // u16 LE, 10 mV

/// Valid setpoint range for this PSU (10 mV units): 21.49 V .. 26.00 V.
pub const VSET_MIN_10MV: u16 = 2149;
pub const VSET_MAX_10MV: u16 = 2600;

// linux/i2c-dev.h
const I2C_RDWR: libc::c_ulong = 0x0707;
const I2C_M_RD: u16 = 0x0001;

#[repr(C)]
struct I2cMsg {
    addr: u16,
    flags: u16,
    len: u16,
    buf: *mut u8,
}

#[repr(C)]
struct I2cRdwrIoctlData {
    msgs: *mut I2cMsg,
    nmsgs: u32,
}

/// An open handle to the Q mains PSU on i2c-2 @ 0x2c.
pub struct QPsu {
    fd: RawFd,
}

impl QPsu {
    /// Open /dev/i2c-2. The PSU keeps its own setpoint/on-state across
    /// opens, so this does not change hardware state by itself.
    pub fn open() -> io::Result<Self> {
        let path = std::ffi::CString::new(I2C_BUS).expect("static path");
        let fd = unsafe { libc::open(path.as_ptr(), libc::O_RDWR) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(QPsu { fd })
    }

    /// One I2C_RDWR write message: [reg, data..] to the PSU.
    fn write_reg(&self, reg: u8, data: &[u8]) -> io::Result<()> {
        let mut buf = Vec::with_capacity(1 + data.len());
        buf.push(reg);
        buf.extend_from_slice(data);
        let mut msg = I2cMsg {
            addr: PSU_ADDR,
            flags: 0,
            len: buf.len() as u16,
            buf: buf.as_mut_ptr(),
        };
        let mut req = I2cRdwrIoctlData {
            msgs: &mut msg,
            nmsgs: 1,
        };
        let rc = unsafe { libc::ioctl(self.fd, I2C_RDWR, &mut req) };
        if rc < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    /// write[reg] then read `N` bytes (same slave), little-endian u16.
    fn read_reg_u16(&self, reg: u8) -> io::Result<u16> {
        let mut wbuf = [reg];
        let mut rbuf = [0u8; 2];
        let mut msgs = [
            I2cMsg {
                addr: PSU_ADDR,
                flags: 0,
                len: 1,
                buf: wbuf.as_mut_ptr(),
            },
            I2cMsg {
                addr: PSU_ADDR,
                flags: I2C_M_RD,
                len: 2,
                buf: rbuf.as_mut_ptr(),
            },
        ];
        let mut req = I2cRdwrIoctlData {
            msgs: msgs.as_mut_ptr(),
            nmsgs: 2,
        };
        let rc = unsafe { libc::ioctl(self.fd, I2C_RDWR, &mut req) };
        if rc < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(u16::from_le_bytes(rbuf))
    }

    /// Set the voltage setpoint (10 mV units), clamped to the valid range.
    pub fn set_voltage_10mv(&self, v_10mv: u16) -> io::Result<()> {
        let v = v_10mv.clamp(VSET_MIN_10MV, VSET_MAX_10MV);
        self.write_reg(REG_VSET, &v.to_le_bytes())
    }

    pub fn set_onoff(&self, on: bool) -> io::Result<()> {
        self.write_reg(REG_ONOFF, &[on as u8])
    }

    pub fn set_over_load_w(&self, watts: u16) -> io::Result<()> {
        self.write_reg(REG_OVERLOAD, &watts.to_le_bytes())
    }

    pub fn vout_10mv(&self) -> io::Result<u16> {
        self.read_reg_u16(REG_VOUT)
    }
    pub fn pout_w(&self) -> io::Result<u16> {
        self.read_reg_u16(REG_POUT)
    }
    pub fn temp_c(&self) -> io::Result<u16> {
        self.read_reg_u16(REG_TEMP)
    }
    pub fn aux_12v_10mv(&self) -> io::Result<u16> {
        self.read_reg_u16(REG_12V_AUX)
    }

    /// Stock bring-up order (power_init path): over-load limit, then voltage,
    /// then enable. `overload_w` guards the mains PSU; the Q cali tops out at
    /// ~1600 W so ~1900 W is a safe ceiling.
    pub fn power_on(&self, v_10mv: u16, overload_w: u16) -> io::Result<()> {
        self.set_over_load_w(overload_w)?;
        self.set_voltage_10mv(v_10mv)?;
        self.set_onoff(true)?;
        Ok(())
    }

    pub fn power_off(&self) -> io::Result<()> {
        self.set_onoff(false)
    }
}

impl Drop for QPsu {
    fn drop(&mut self) {
        unsafe {
            libc::close(self.fd);
        }
    }
}
