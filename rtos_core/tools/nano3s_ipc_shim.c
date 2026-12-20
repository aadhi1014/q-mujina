/*
 * C shim bridging mujina-miner to rtos_core.elf's IPCM protocol
 * (ipc_protocol.h). Talks to the raw SDK API directly so it can reply to
 * IPC_MSG_HELLO/IPC_MSG_SET_VOLTAGE sync requests from rtos_core.
 * Reuses ipc_protocol.c's ipc_job_pack()/ipc_job_unpack() for wire-format
 * packing.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#include "sdk/k_ipcmsg.h"
#include "ipc_protocol.h"
#include "nano3s_ipc_shim.h"

/* Must match rtos_core/src/main.c's service name/port; only one process
 * may hold this registration at a time. */
#define SERVICE_NAME "mujina_svc"
#define PORT 300
#define HARNESS_TARGET 1
#define TELEM_SERVICE_NAME "mujina_telem"  /* task B: dedicated telemetry port */
#define TELEM_PORT 301

#define NANO3S_NONCE_QUEUE_CAP 64

static k_s32 g_ipc_id = -1;
static pthread_t g_run_tid;
static int g_run_thread_started = 0;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static nano3s_nonce_t g_nonce_queue[NANO3S_NONCE_QUEUE_CAP];
static size_t g_nonce_head = 0;  /* next slot to pop */
static size_t g_nonce_count = 0; /* number queued */

static nano3s_status_t g_last_status;
static int g_have_status = 0;

/* task B: full 160-chip telemetry table, filled by the dedicated mujina_telem port. */
static nano3s_chip_status_t g_telem_chips[NANO3S_STATUS_ALL_CHIPS];
static uint8_t g_telem_total = 0;
static int g_have_telem = 0;
static k_s32 g_telem_id = -1;

static int send_only(k_s32 id, uint16_t cmd, const void *payload, uint16_t len)
{
	k_ipcmsg_message_t *req = kd_ipcmsg_create_message(1u, cmd, payload, len);
	k_s32 rc;

	if (!req)
		return -1;
	rc = kd_ipcmsg_send_only(id, req);
	kd_ipcmsg_destroy_message(req);
	return (rc == K_SUCCESS) ? 0 : -1;
}

/* ---- IPC_MSG_RAIL_RECYCLE: direct mains-PSU power-cycle (i2c-2 @0x2c) ----
 * The Avalon Q chain "reset" for enumeration is NOT a GPIO pulse -- it is the
 * mains rail going OFF->ON, exactly as Canaan's little core does in
 * little/mm_miner/mmu/mmu.c miner_launch() (power OFF -> usleep(10ms) -> set
 * VOL_ENUM -> ON). rtos_core (big core) owns the chain/UART/enum but not the
 * PSU (this shim, on the Linux little core, does), so between failed enum
 * attempts rtos asks us to give the chips a fresh power-on-reset here.
 *
 * i2c register map mirrors qpsu.rs (bus /dev/i2c-2, slave 0x2c): reg 0x02 =
 * on/off (1 byte), 0x12 = Vset (u16 LE, 10mV), 0x24 = overload W (u16 LE),
 * 0x07 = Vout readback (u16 LE, 10mV). Structs/ioctl defined locally (same as
 * qpsu.rs) so this does not depend on <linux/i2c-dev.h> being in the
 * cross toolchain. */
#define Q_I2C_RDWR      0x0707
#define Q_I2C_M_RD      0x0001
#define Q_PSU_ADDR      0x2c
#define Q_REG_ONOFF     0x02
#define Q_REG_VSET      0x12
#define Q_REG_OVERLOAD  0x24
#define Q_REG_VOUT      0x07
#define Q_VOL_ENUM_10MV 2149  /* Canaan Q VOL_ENUM = 21.49V; == qpsu VSET_MIN_10MV */
#define Q_OVERLOAD_W    1900

struct q_i2c_msg {
	uint16_t addr;
	uint16_t flags;
	uint16_t len;
	uint8_t *buf;
};
struct q_i2c_rdwr {
	struct q_i2c_msg *msgs;
	uint32_t nmsgs;
};

static int q_i2c_write(int fd, uint8_t reg, const uint8_t *data, uint16_t dlen)
{
	uint8_t buf[8];
	struct q_i2c_msg msg;
	struct q_i2c_rdwr req;

	if ((int)dlen + 1 > (int)sizeof(buf))
		return -1;
	buf[0] = reg;
	memcpy(buf + 1, data, dlen);
	msg.addr = Q_PSU_ADDR;
	msg.flags = 0;
	msg.len = (uint16_t)(dlen + 1);
	msg.buf = buf;
	req.msgs = &msg;
	req.nmsgs = 1;
	return (ioctl(fd, Q_I2C_RDWR, &req) < 0) ? -1 : 0;
}

static int q_i2c_read_u16(int fd, uint8_t reg, uint16_t *out)
{
	uint8_t wbuf[1];
	uint8_t rbuf[2] = { 0, 0 };
	struct q_i2c_msg msgs[2];
	struct q_i2c_rdwr req;

	wbuf[0] = reg;
	msgs[0].addr = Q_PSU_ADDR;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = wbuf;
	msgs[1].addr = Q_PSU_ADDR;
	msgs[1].flags = Q_I2C_M_RD;
	msgs[1].len = 2;
	msgs[1].buf = rbuf;
	req.msgs = msgs;
	req.nmsgs = 2;
	if (ioctl(fd, Q_I2C_RDWR, &req) < 0)
		return -1;
	*out = (uint16_t)(rbuf[0] | (rbuf[1] << 8));
	return 0;
}

/* Returns 0 if the rail powered back on and read back >=90% of VOL_ENUM
 * within ~1.2s; -1 on i2c error or settle timeout. */
static int q_rail_recycle(void)
{
	int fd;
	uint8_t off = 0, on = 1;
	uint8_t vset[2], ov[2];
	uint16_t vout = 0;
	int i, ok = -1;

	fd = open("/dev/i2c-2", O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "[avalon_q_shim] RAIL_RECYCLE open /dev/i2c-2 failed\n");
		return -1;
	}
	vset[0] = (uint8_t)(Q_VOL_ENUM_10MV & 0xff);
	vset[1] = (uint8_t)((Q_VOL_ENUM_10MV >> 8) & 0xff);
	ov[0] = (uint8_t)(Q_OVERLOAD_W & 0xff);
	ov[1] = (uint8_t)((Q_OVERLOAD_W >> 8) & 0xff);

	q_i2c_write(fd, Q_REG_ONOFF, &off, 1);   /* rail OFF */
	usleep(10000);                           /* 10ms, == Canaan miner_launch() */
	q_i2c_write(fd, Q_REG_OVERLOAD, ov, 2);
	q_i2c_write(fd, Q_REG_VSET, vset, 2);    /* setpoint = VOL_ENUM */
	q_i2c_write(fd, Q_REG_ONOFF, &on, 1);    /* rail ON at VOL_ENUM */

	for (i = 0; i < 120; i++) {              /* settle: poll Vout up to ~1.2s */
		usleep(10000);
		if (q_i2c_read_u16(fd, Q_REG_VOUT, &vout) == 0 &&
		    vout >= (uint16_t)(Q_VOL_ENUM_10MV * 9 / 10)) {
			ok = 0;
			break;
		}
	}
	fprintf(stderr, "[avalon_q_shim] RAIL_RECYCLE off->10ms->VOL_ENUM(%d)+on; "
		"vout=0x%04x (%s)\n", Q_VOL_ENUM_10MV, vout,
		(ok == 0) ? "settled" : "TIMEOUT");
	close(fd);
	return ok;
}

static void handle_ipc_message(k_s32 s32Id, k_ipcmsg_message_t *msg)
{
	if (!msg)
		return;

	if (msg->u32CMD == IPC_MSG_HELLO) {
		k_ipcmsg_message_t *resp = kd_ipcmsg_create_resp_message(msg, 0, NULL, 0);

		if (resp) {
			kd_ipcmsg_send_async(s32Id, resp, NULL);
			kd_ipcmsg_destroy_message(resp);
		}
	} else if (msg->u32CMD == IPC_MSG_NONCE && msg->u32BodyLen == sizeof(struct ipc_nonce) && msg->pBody) {
		struct ipc_nonce n;
		nano3s_nonce_t out;

		memcpy(&n, msg->pBody, sizeof(n));
		out.job_id = n.job_id;
		out.nonce2 = n.nonce2;
		out.nonce = n.nonce;
		out.asic_id = n.asic_id;
		out.miner_id = n.miner_id;
		out.ntime = n.ntime;
		out.mid_id = n.mid_id;

		pthread_mutex_lock(&g_lock);
		if (g_nonce_count == NANO3S_NONCE_QUEUE_CAP) {
			/* Queue full: drop oldest entry by advancing head; count stays at cap. */
			g_nonce_head = (g_nonce_head + 1) % NANO3S_NONCE_QUEUE_CAP;
			fprintf(stderr, "[nano3s_ipc_shim] nonce queue full, dropped oldest "
				"(consumer not polling fast enough?)\n");
		} else {
			g_nonce_count++;
		}
		{
			size_t tail = (g_nonce_head + g_nonce_count - 1) % NANO3S_NONCE_QUEUE_CAP;
			g_nonce_queue[tail] = out;
		}
		pthread_mutex_unlock(&g_lock);
	} else if (msg->u32CMD == IPC_MSG_STATUS && msg->u32BodyLen == sizeof(struct ipc_status) && msg->pBody) {
		struct ipc_status st;
		nano3s_status_t out;
		uint32_t i, k;

		memcpy(&st, msg->pBody, sizeof(st));
		out.asics_total = st.asics_total;
		out.ghsmm = st.ghsmm;
		out.ghsspd = st.ghsspd;
		out.spd_dh = st.spd_dh;
		out.temp_avg = st.temp_avg;
		out.temp_max = st.temp_max;
		memcpy(out.pll_freq, st.pll_freq, sizeof(out.pll_freq));
		out.err_crc = st.err_crc;
		out.voltage_mv = st.voltage_mv;
		out.paused = st.paused;
		out.nonce_read_err = st.nonce_read_err;
		out.nonce_bad_len = st.nonce_bad_len;
		out.nonce_overflow = st.nonce_overflow;
		out.regread_err = st.regread_err;
		out.chip_count = st.chip_count;
		for (i = 0; i < NANO3S_STATUS_MAX_CHIPS; i++) {
			out.chips[i].temp_c = st.chips[i].temp_c;
			out.chips[i].volt_mv = st.chips[i].volt_mv;
			for (k = 0; k < 4; k++) {
				out.chips[i].pll_cnt[k] = st.chips[i].pll_cnt[k];
				out.chips[i].pll_freq[k] = st.chips[i].pll_freq[k];
			}
			out.chips[i].nonce_timeout = st.chips[i].nonce_timeout;
			out.chips[i].nonce_heartbeat = st.chips[i].nonce_heartbeat;
			out.chips[i].nonce_data = st.chips[i].nonce_data;
			out.chips[i].ghsspd = st.chips[i].ghsspd;
			out.chips[i].spd_dh = st.chips[i].spd_dh;
		}
		memcpy(out.chip_ghs4, st.chip_ghs4, sizeof(out.chip_ghs4));
		out.chip_base = st.chip_base;

		pthread_mutex_lock(&g_lock);
		g_last_status = out;
		g_have_status = 1;
		pthread_mutex_unlock(&g_lock);
	} else if (msg->u32CMD == IPC_MSG_SET_VOLTAGE && msg->u32BodyLen == sizeof(struct ipc_set_voltage) && msg->pBody) {
		/* Avalon Q: the core rail is the mains PSU (i2c-2 @0x2c), driven
		 * directly by the Linux board (qpsu.rs), NOT the nano3s DC/DC.
		 * The nano3s DC/DC i2cset (bus 3 @0x48) does not exist here and
		 * was removed. We simply ACK rtos_core's SET_VOLTAGE request as a
		 * no-op success so its bring-up proceeds; the real setpoint is
		 * managed out-of-band by qpsu. */
		struct ipc_set_voltage req;
		struct ipc_status st;
		k_ipcmsg_message_t *resp;

		memcpy(&req, msg->pBody, sizeof(req));
		fprintf(stderr, "[avalon_q_shim] SET_VOLTAGE target=%dmV ACK (no-op; PSU on i2c-2 driven by qpsu)\n",
			req.target_mv);
		memset(&st, 0, sizeof(st));
		st.voltage_mv = (uint32_t)req.target_mv;
		resp = kd_ipcmsg_create_resp_message(msg, 0, &st, sizeof(st));
		if (resp) {
			kd_ipcmsg_send_async(s32Id, resp, NULL);
			kd_ipcmsg_destroy_message(resp);
		}
	} else if (msg->u32CMD == IPC_MSG_RAIL_RECYCLE) {
		/* rtos asks for a fresh chip power-on-reset during enum: cycle the
		 * mains rail OFF->ON at VOL_ENUM (Canaan's little-core reset). Reply
		 * ret_val 0 = rail back up and settled, nonzero = i2c/settle failure.
		 * Empty body (0-len, like HELLO) to keep the sync round-trip small. */
		int rc = q_rail_recycle();
		k_ipcmsg_message_t *resp =
			kd_ipcmsg_create_resp_message(msg, (rc == 0) ? 0 : -1, NULL, 0);

		if (resp) {
			kd_ipcmsg_send_async(s32Id, resp, NULL);
			kd_ipcmsg_destroy_message(resp);
		}
	}
}

/* task B: dedicated telemetry port handler -- scatters ipc_telem_chunk bursts
 * into the persistent 160-entry table. Runs on its own IPC service/thread so it
 * never contends with job/nonce/STATUS on mujina_svc. */
static void handle_telem_message(k_s32 s32Id, k_ipcmsg_message_t *msg)
{
	(void)s32Id;
	if (!msg || msg->u32CMD != IPC_MSG_TELEM || !msg->pBody || msg->u32BodyLen < 4)
		return;
	struct ipc_telem_chunk ck;
	uint16_t cp = (uint16_t)msg->u32BodyLen;
	if (cp > sizeof(ck)) cp = sizeof(ck);
	memcpy(&ck, msg->pBody, cp);
	if (ck.chip_count > IPC_TELEM_CHUNK_MAX_CHIPS)
		return;
	pthread_mutex_lock(&g_lock);
	g_telem_total = ck.total_chips;
	uint8_t i;
	for (i = 0; i < ck.chip_count; i++) {
		uint16_t idx = (uint16_t)(ck.chip_base + i);
		if (idx >= NANO3S_STATUS_ALL_CHIPS)
			break;
		/* ipc_chip_status and nano3s_chip_status_t are the same 40B layout. */
		memcpy(&g_telem_chips[idx], &ck.chips[i], sizeof(nano3s_chip_status_t));
	}
	g_have_telem = 1;
	pthread_mutex_unlock(&g_lock);
}

static void *telem_run_thread(void *arg)
{
	(void)arg;
	k_ipcmsg_connect_t attr;
	attr.u32RemoteId = HARNESS_TARGET;
	attr.u32Port = TELEM_PORT;
	attr.u32Priority = 0;
	if (kd_ipcmsg_add_service(TELEM_SERVICE_NAME, &attr) != K_SUCCESS) {
		fprintf(stderr, "[nano3s_ipc_shim] telem add_service failed\n");
		return NULL;
	}
	if (kd_ipcmsg_connect(&g_telem_id, TELEM_SERVICE_NAME, handle_telem_message) != K_SUCCESS) {
		fprintf(stderr, "[nano3s_ipc_shim] telem connect failed\n");
		kd_ipcmsg_del_service(TELEM_SERVICE_NAME);
		return NULL;
	}
	fprintf(stderr, "[nano3s_ipc_shim] telem connected, id=%d\n", g_telem_id);
	kd_ipcmsg_run(g_telem_id); /* blocks dispatching IPC_MSG_TELEM */
	kd_ipcmsg_del_service(TELEM_SERVICE_NAME);
	return NULL;
}

static void *run_thread(void *arg)
{
	k_s32 id = *(k_s32 *)arg;

	kd_ipcmsg_run(id); /* blocks until rtos_core.elf disconnects */

	/* Terminates the process on disconnect so its supervisor relaunches it
	 * to reconnect. */
	fprintf(stderr, "[nano3s_ipc_shim] rtos_core IPC connection closed, exiting "
		"(supervisor will relaunch to reconnect)\n");
	exit(0);
	return NULL;
}

int nano3s_ipc_open(void)
{
	k_ipcmsg_connect_t attr;

	attr.u32RemoteId = HARNESS_TARGET;
	attr.u32Port = PORT;
	attr.u32Priority = 0;

	if (kd_ipcmsg_add_service(SERVICE_NAME, &attr) != K_SUCCESS) {
		fprintf(stderr, "[nano3s_ipc_shim] kd_ipcmsg_add_service failed\n");
		return -1;
	}

	fprintf(stderr, "[nano3s_ipc_shim] connecting to rtos_core (blocking) ...\n");
	if (kd_ipcmsg_connect(&g_ipc_id, SERVICE_NAME, handle_ipc_message) != K_SUCCESS) {
		fprintf(stderr, "[nano3s_ipc_shim] kd_ipcmsg_connect failed\n");
		kd_ipcmsg_del_service(SERVICE_NAME);
		return -1;
	}
	fprintf(stderr, "[nano3s_ipc_shim] connected, id=%d\n", g_ipc_id);
	{
		pthread_t telem_tid;
		if (pthread_create(&telem_tid, NULL, telem_run_thread, NULL) == 0)
			pthread_detach(telem_tid);
	}

	if (pthread_create(&g_run_tid, NULL, run_thread, &g_ipc_id) != 0) {
		fprintf(stderr, "[nano3s_ipc_shim] pthread_create failed\n");
		return -1;
	}
	g_run_thread_started = 1;
	return 0;
}

int nano3s_ipc_send_job(
	uint32_t job_id,
	uint32_t nonce2_start,
	int32_t nonce2_offset,
	int32_t nonce2_size,
	const uint8_t *coinbase, uint32_t coinbase_len,
	int32_t merkle_offset,
	const uint8_t *merkles, int32_t nmerkles,
	const uint8_t header[128],
	const uint8_t target[32],
	uint8_t work_restart,
	const uint32_t vmask[8])
{
	struct ipc_job job;
	unsigned char wire[IPC_JOB_WIRE_HDR_LEN + AVA_P_COINBASE_SIZE + AVA_P_MERKLES_COUNT * 32];
	uint16_t wire_len;

	if (coinbase_len > sizeof(job.coinbase) || nmerkles < 0 || (size_t)nmerkles > AVA_P_MERKLES_COUNT)
		return -1;

	memset(&job, 0, sizeof(job));
	job.job_id = job_id;
	job.nonce2_start = nonce2_start;
	job.nonce2_offset = nonce2_offset;
	job.nonce2_size = nonce2_size;
	job.merkle_offset = merkle_offset;
	job.nmerkles = nmerkles;
	if (nmerkles > 0)
		memcpy(job.merkles, merkles, (size_t)nmerkles * 32);
	memcpy(job.coinbase, coinbase, coinbase_len);
	job.coinbase_len = coinbase_len;
	memcpy(job.header, header, sizeof(job.header));
	memcpy(job.target, target, sizeof(job.target));
	job.work_restart = work_restart;
	memcpy(job.vmask, vmask, sizeof(job.vmask));

	{
		size_t need = (size_t)IPC_JOB_WIRE_HDR_LEN + (size_t)nmerkles * 32u + coinbase_len;

		if (need <= K_IPCMSG_MAX_CONTENT_LEN) {
			if (ipc_job_pack(&job, wire, sizeof(wire), &wire_len) != 0) {
				fprintf(stderr, "[nano3s_ipc_shim] ipc_job_pack failed (job_id=0x%08x)\n", job_id);
				return -1;
			}
			if (send_only(g_ipc_id, IPC_MSG_JOB, wire, wire_len) != 0) {
				fprintf(stderr, "[nano3s_ipc_shim] JOB send_only failed (job_id=0x%08x)\n", job_id);
				return -1;
			}
			return 0;
		}
	}

	/* Split path: the job doesn't fit in one K_IPCMSG_MAX_CONTENT_LEN
	 * (1024B) message -- e.g. Ocean pool's large coinbase plus several
	 * merkle branches. Send the fixed fields + merkles as one
	 * JOB_SPLIT_HEAD, then the coinbase as one or more
	 * JOB_SPLIT_COINBASE chunks; rtos_core reassembles by offset. */
	if (ipc_job_split_head_pack(&job, wire, sizeof(wire), &wire_len) != 0) {
		fprintf(stderr, "[nano3s_ipc_shim] ipc_job_split_head_pack failed (job_id=0x%08x)\n", job_id);
		return -1;
	}
	if (send_only(g_ipc_id, IPC_MSG_JOB_SPLIT_HEAD, wire, wire_len) != 0) {
		fprintf(stderr, "[nano3s_ipc_shim] JOB_SPLIT_HEAD send_only failed (job_id=0x%08x)\n", job_id);
		return -1;
	}

	{
		uint16_t offset = 0;
		const uint16_t max_chunk = K_IPCMSG_MAX_CONTENT_LEN - 8; /* 1016 bytes: 8-byte sub-header */

		while (offset < coinbase_len) {
			uint16_t chunk_len = (uint16_t)((coinbase_len - offset) > max_chunk ?
				max_chunk : (coinbase_len - offset));
			uint16_t c_wire_len;

			if (ipc_job_split_coinbase_pack(job_id, offset, coinbase + offset, chunk_len,
					wire, sizeof(wire), &c_wire_len) != 0) {
				fprintf(stderr, "[nano3s_ipc_shim] ipc_job_split_coinbase_pack failed "
					"(job_id=0x%08x)\n", job_id);
				return -1;
			}
			if (send_only(g_ipc_id, IPC_MSG_JOB_SPLIT_COINBASE, wire, c_wire_len) != 0) {
				fprintf(stderr, "[nano3s_ipc_shim] JOB_SPLIT_COINBASE send_only failed "
					"(job_id=0x%08x)\n", job_id);
				return -1;
			}
			offset += chunk_len;
		}
	}
	return 0;
}

int nano3s_ipc_poll_nonce(nano3s_nonce_t *out)
{
	int got = 0;

	pthread_mutex_lock(&g_lock);
	if (g_nonce_count > 0) {
		*out = g_nonce_queue[g_nonce_head];
		g_nonce_head = (g_nonce_head + 1) % NANO3S_NONCE_QUEUE_CAP;
		g_nonce_count--;
		got = 1;
	}
	pthread_mutex_unlock(&g_lock);
	return got;
}

int nano3s_ipc_get_status(nano3s_status_t *out)
{
	int have;

	pthread_mutex_lock(&g_lock);
	have = g_have_status;
	if (have)
		*out = g_last_status;
	pthread_mutex_unlock(&g_lock);
	return have;
}

int nano3s_ipc_pause(void)
{
	uint8_t dummy = 0; /* a zero-length body fails to send; use a 1-byte payload instead */

	return send_only(g_ipc_id, IPC_MSG_PAUSE, &dummy, sizeof(dummy));
}

int nano3s_ipc_resume(void)
{
	uint8_t dummy = 0;

	return send_only(g_ipc_id, IPC_MSG_RESUME, &dummy, sizeof(dummy));
}

int nano3s_ipc_set_mode(const uint32_t pll_freq[4], uint8_t work_mode)
{
	struct ipc_set_mode sm;

	memcpy(sm.pll_freq, pll_freq, sizeof(sm.pll_freq));
	sm.work_mode = work_mode;
	return send_only(g_ipc_id, IPC_MSG_SET_MODE, &sm, sizeof(sm));
}

int nano3s_ipc_set_rolltime_raw(uint32_t value)
{
	struct ipc_set_rolltime_raw rt;

	rt.value = value;
	return send_only(g_ipc_id, IPC_MSG_SET_ROLLTIME_RAW, &rt, sizeof(rt));
}

int nano3s_ipc_set_voltage_raw(int32_t target_mv)
{
	struct ipc_set_voltage_raw vr;

	vr.target_mv = target_mv;
	return send_only(g_ipc_id, IPC_MSG_SET_VOLTAGE_RAW, &vr, sizeof(vr));
}

int nano3s_ipc_reset_spdlog_raw(void)
{
	uint8_t dummy = 0; /* a zero-length body fails to send; use a 1-byte payload instead */

	return send_only(g_ipc_id, IPC_MSG_RESET_SPDLOG_RAW, &dummy, sizeof(dummy));
}

int nano3s_ipc_get_full_telem(nano3s_chip_status_t *out, int max)
{
	int n = 0;
	if (!out || max <= 0)
		return 0;
	pthread_mutex_lock(&g_lock);
	if (g_have_telem) {
		n = (int)g_telem_total;
		if (n > max) n = max;
		if (n > NANO3S_STATUS_ALL_CHIPS) n = NANO3S_STATUS_ALL_CHIPS;
		memcpy(out, g_telem_chips, (size_t)n * sizeof(nano3s_chip_status_t));
	}
	pthread_mutex_unlock(&g_lock);
	return n;
}

void nano3s_ipc_close(void)
{
	if (g_ipc_id >= 0) {
		kd_ipcmsg_disconnect(g_ipc_id);
		if (g_run_thread_started)
			pthread_join(g_run_tid, NULL);
		kd_ipcmsg_del_service(SERVICE_NAME);
		g_ipc_id = -1;
	}
}
