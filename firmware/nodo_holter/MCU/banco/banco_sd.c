#include "banco_sd.h"
#include "banco_ble.h"
#include "banco_i2c.h"
#include "banco_param.h"
#include "banco_sen.h"
#include "sd_format.h"
#include "vcc.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/fs/fs.h>
#include <zephyr/pm/device.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <ff.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

LOG_MODULE_REGISTER(banco_sd, LOG_LEVEL_INF);

#define SD_STACK_SIZE   4096
#define SD_PRIO         9
#define DISK_NAME       "SD"
#define MOUNT_POINT     "/SD:"
#define TEST_FILE       MOUNT_POINT "/BANCO.TST"
#define BIN_SECONDS_MAX 600U
#define BIN_FS_HZ       250U
#define BIN_PRS_DECIM   5U      /* 250 Hz -> 50 Hz */
#define BIN_PRS_GROUP   120U    /* pares por trama de presión, como producción (2,4 s) */
#define FLAG_TIME_BAD   0x2U    /* SD_FLAG_*: hora inválida */
#define FLAG_LEADOFF    0x8U    /* SD_FLAG_*: electrodo suelto */
#define ADC_WAIT_MS     3000U   /* sin muestras nuevas en este tiempo: la adquisición no corre */

#define SD_SPI_NODE DT_NODELABEL(spi1)
static const struct device *const spi_dev = DEVICE_DT_GET(SD_SPI_NODE);
static const struct gpio_dt_spec sd_cs = GPIO_DT_SPEC_GET_BY_IDX(SD_SPI_NODE, cs_gpios, 0);

static FATFS fat_fs;
static struct fs_mount_t mnt = {
	.type = FS_FATFS,
	.mnt_point = MOUNT_POINT,
	.fs_data = &fat_fs,
	.flags = FS_MOUNT_FLAG_NO_FORMAT,   /* una tarjeta sin formato es una falla, no se formatea */
};
static bool mounted;

typedef struct {
	uint8_t seq;
	uint8_t op;
	uint8_t na;
	uint8_t a[BANCO_CMD_MAX];
} sd_job_t;

K_MSGQ_DEFINE(sd_q, sizeof(sd_job_t), 1, 4);
K_THREAD_STACK_DEFINE(sd_stack, SD_STACK_SIZE);
static struct k_thread sd_tid;

static atomic_t busy;
static uint8_t  last_op, last_stage;
static int16_t  last_errno;
static uint32_t last_ms;

static uint8_t  tx[BANCO_NOTIFY_MAX];
static uint8_t  blk[SDF_FRAME_SIZE];
static uint8_t  rdblk[SDF_FRAME_SIZE];
static uint16_t ecg_buf[SDF_ECG_PER_FRAME];
static uint16_t prs_dc[SDF_PRS_PER_FRAME], prs_ac[SDF_PRS_PER_FRAME];

/* ---- Alimentación del SPI y montaje -------------------------------------------------------------------------- */
static void hw_up(void)
{
	(void)gpio_pin_configure_dt(&sd_cs, GPIO_OUTPUT_INACTIVE);   /* CS inactivo antes de dar reloj */
	const int rc = pm_device_action_run(spi_dev, PM_DEVICE_ACTION_RESUME);

	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("spi1: no se pudo reanudar (rc=%d)", rc);
	}
}

static void hw_down(void)
{
	const int rc = pm_device_action_run(spi_dev, PM_DEVICE_ACTION_SUSPEND);

	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("spi1: no se pudo suspender (rc=%d)", rc);
	}
	(void)gpio_pin_configure(sd_cs.port, sd_cs.pin, GPIO_DISCONNECTED);
}

static int fs_open_all(uint8_t *stage)
{
	if (!vcc_is_on()) {
		*stage = BANCO_SD_ET_VCC;
		return -ESHUTDOWN;
	}
	hw_up();
	int rc = disk_access_init(DISK_NAME);

	if (rc != 0) {
		*stage = BANCO_SD_ET_INIT;
		LOG_WRN("SD: disk_access_init rc=%d (¿sin tarjeta, sin alimentación o sin respuesta SPI?)", rc);
		return rc;
	}
	rc = fs_mount(&mnt);
	if (rc != 0 && rc != -EBUSY) {
		*stage = BANCO_SD_ET_MONTAJE;
		LOG_WRN("SD: fs_mount rc=%d (¿tarjeta sin formato FAT16/FAT32?)", rc);
		return rc;
	}
	mounted = true;
	return 0;
}

static void fs_close_all(void)
{
	if (mounted) {
		(void)fs_unmount(&mnt);
		mounted = false;
	}
	(void)disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, NULL);
	hw_down();
}

static uint32_t free_mb(uint32_t *total)
{
	struct fs_statvfs sv;

	if (fs_statvfs(MOUNT_POINT, &sv) != 0) {
		if (total) {
			*total = 0U;
		}
		return 0U;
	}
	if (total) {
		*total = (uint32_t)(((uint64_t)sv.f_frsize * sv.f_blocks) >> 20);
	}
	return (uint32_t)(((uint64_t)sv.f_frsize * sv.f_bfree) >> 20);
}

/* ---- Respuesta ------------------------------------------------------------------------------------------------- */
static int8_t rc_of(int err)
{
	switch (err) {
	case 0:           return BANCO_RC_OK;
	case -EINVAL:
	case -ENOENT:     return BANCO_RC_ARG;
	case -ENODEV:
	case -ENOTSUP:
	case -ESHUTDOWN:  return BANCO_RC_HW;
	case -EBUSY:      return BANCO_RC_BUSY;
	case -ETIMEDOUT:
	case -EAGAIN:     return BANCO_RC_TIMEOUT;
	default:          return BANCO_RC_IO;
	}
}

static void send_resp(banco_wr_t *w)
{
	if (w->ovf) {
		LOG_ERR("SD: respuesta demasiado larga");
		return;
	}
	const int rc = banco_ble_send(BANCO_CH_RESP, tx, (uint16_t)w->n, K_MSEC(500));

	if (rc != 0 && rc != -ENOTCONN) {
		LOG_WRN("SD: respuesta no enviada (rc=%d)", rc);
	}
}

/* ---- Órdenes --------------------------------------------------------------------------------------------------- */
static int job_info(banco_wr_t *w, uint8_t *stage)
{
	uint32_t sectors = 0, ssize = 0, total = 0, libre = 0;
	int rc = fs_open_all(stage);

	if (rc == 0 || *stage == BANCO_SD_ET_MONTAJE) {
		(void)disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sectors);
		(void)disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &ssize);
	}
	if (rc == 0) {
		libre = free_mb(&total);
		LOG_INF("SD: %u sectores de %u B (%u MB), FAT: %u MB, libres %u MB", sectors, ssize,
			(unsigned)(((uint64_t)sectors * ssize) >> 20), total, libre);
	}
	fs_close_all();
	banco_put_u8(w, *stage);
	banco_put_u32(w, sectors);
	banco_put_u32(w, ssize);
	banco_put_u32(w, total);
	banco_put_u32(w, libre);
	return rc;
}

static int job_test(banco_wr_t *w, uint8_t *stage, uint16_t kb)
{
	uint32_t wr_ms = 0, rd_ms = 0, diff = 0, libre = 0;
	struct fs_file_t f;
	int rc = fs_open_all(stage);

	fs_file_t_init(&f);
	if (rc == 0) {
		(void)fs_unlink(TEST_FILE);
		rc = fs_open(&f, TEST_FILE, FS_O_CREATE | FS_O_WRITE);
		if (rc != 0) {
			*stage = BANCO_SD_ET_ABRIR;
		}
	}
	const uint32_t nblk = (uint32_t)kb * 2U;

	if (rc == 0) {
		const int64_t t0 = k_uptime_get();

		for (uint32_t i = 0; i < nblk && rc == 0; i++) {
			for (uint32_t j = 0; j < sizeof(blk); j++) {
				blk[j] = (uint8_t)(i * 31U + j * 7U + 0x5AU);
			}
			const ssize_t n = fs_write(&f, blk, sizeof(blk));

			if (n != (ssize_t)sizeof(blk)) {
				rc = (n < 0) ? (int)n : -ENOSPC;
				*stage = BANCO_SD_ET_ESCRIBIR;
			}
		}
		const int src = fs_sync(&f);

		if (rc == 0 && src != 0) {
			rc = src;
			*stage = BANCO_SD_ET_ESCRIBIR;
		}
		(void)fs_close(&f);
		wr_ms = (uint32_t)(k_uptime_get() - t0);
	}
	if (rc == 0) {
		const int64_t t0 = k_uptime_get();

		rc = fs_open(&f, TEST_FILE, FS_O_READ);
		if (rc != 0) {
			*stage = BANCO_SD_ET_ABRIR;
		}
		for (uint32_t i = 0; i < nblk && rc == 0; i++) {
			const ssize_t n = fs_read(&f, rdblk, sizeof(rdblk));

			if (n != (ssize_t)sizeof(rdblk)) {
				rc = (n < 0) ? (int)n : -EIO;
				*stage = BANCO_SD_ET_LEER;
				break;
			}
			for (uint32_t j = 0; j < sizeof(rdblk); j++) {
				if (rdblk[j] != (uint8_t)(i * 31U + j * 7U + 0x5AU)) {
					diff++;
				}
			}
		}
		if (rc == 0 || *stage == BANCO_SD_ET_LEER) {
			(void)fs_close(&f);
		}
		rd_ms = (uint32_t)(k_uptime_get() - t0);
		if (rc == 0 && diff != 0U) {
			rc = -EIO;
			*stage = BANCO_SD_ET_COMPARAR;
		}
	}
	if (mounted) {
		libre = free_mb(NULL);
	}
	fs_close_all();
	if (rc == 0) {
		LOG_INF("SD: %u KiB escritos en %u ms (%u KB/s) y leídos en %u ms, sin diferencias", kb, wr_ms,
			wr_ms ? (unsigned)((uint32_t)kb * 1000U / wr_ms) : 0U, rd_ms);
	} else {
		LOG_WRN("SD: prueba de %u KiB falló en la etapa %u (rc=%d, %u bytes distintos)", kb, *stage, rc, diff);
	}
	banco_put_u8(w, *stage);
	banco_put_u16(w, kb);
	banco_put_u32(w, wr_ms);
	banco_put_u32(w, rd_ms);
	banco_put_u32(w, diff);
	banco_put_u32(w, libre);
	return rc;
}

/* Escribe una trama de 512 B. */
static int put_frame(struct fs_file_t *f, uint32_t *frames, uint8_t *stage)
{
	const ssize_t n = fs_write(f, blk, SDF_FRAME_SIZE);

	if (n != SDF_FRAME_SIZE) {
		*stage = BANCO_SD_ET_ESCRIBIR;
		return (n < 0) ? (int)n : -ENOSPC;
	}
	(*frames)++;
	return 0;
}

static int job_bin(banco_wr_t *w, uint8_t *stage, uint16_t secs)
{
	char path[24] = "";
	uint32_t frames = 0, t_ms = 0, lost = 0;
	bool started_here = false;
	int rc = 0;

	/* Adquisición a 250 Hz con ECG (la arranca si estaba detenida). */
	if (!banco_sen_running()) {
		rc = banco_sen_start(BIN_FS_HZ, BANCO_SEN_MASK_ALL);
		started_here = (rc == 0);
	} else if (banco_sen_fs() != BIN_FS_HZ || !(banco_sen_mask() & BANCO_SEN_ECG)) {
		LOG_WRN("SD .BIN: las señales corren a %u Hz sin el formato del archivo (250 Hz con ECG): detenerlas primero",
			banco_sen_fs());
		rc = -EBUSY;
	}
	if (rc != 0) {
		*stage = BANCO_SD_ET_ADC;
	}
	const uint8_t mask = banco_sen_mask();
	const bool prs = (mask & (BANCO_SEN_PDC | BANCO_SEN_PAC)) == (BANCO_SEN_PDC | BANCO_SEN_PAC);
	struct fs_file_t f;

	fs_file_t_init(&f);
	if (rc == 0) {
		rc = fs_open_all(stage);
	}
	if (rc == 0) {
		struct fs_dirent st;

		rc = -EEXIST;
		for (unsigned i = 1; i <= 99U; i++) {
			snprintf(path, sizeof(path), MOUNT_POINT "/BANCO%02u.BIN", i);
			if (fs_stat(path, &st) == -ENOENT) {
				rc = 0;
				break;
			}
		}
		if (rc == 0) {
			rc = fs_open(&f, path, FS_O_CREATE | FS_O_WRITE);
		}
		if (rc != 0) {
			*stage = BANCO_SD_ET_ABRIR;
		}
	}
	const int64_t t0 = k_uptime_get();

	if (rc == 0) {
		const uint32_t t_unix = banco_i2c_rtc_unix();
		const uint8_t tflag = t_unix ? 0U : FLAG_TIME_BAD;
		struct sdf_header_info h = { 0 };
		uint32_t total = 0;

		memcpy(h.device_id, "BANCO\0\0\0", sizeof(h.device_id));
		h.session_id = k_cycle_get_32();
		h.start_epoch = t_unix;
		h.time_source = t_unix ? SDF_TIME_BLE_RTC_OK : SDF_TIME_NONE;
		h.fs_hz = BIN_FS_HZ;
		h.adc_bits = 14;
		h.channel_mask = SDF_CH_ECG | (prs ? (SDF_CH_PRS_DC | SDF_CH_PRS_AC) : 0U);
		h.uv_per_code_x1000 = (uint32_t)(((uint64_t)BANCO_SEN_FULL_MV * 1000000ULL) / BANCO_SEN_CODES);
		h.prs_fs_hz = BIN_FS_HZ / BIN_PRS_DECIM;
		h.fw[0] = HOLTER_FW_MAJOR;
		h.fw[1] = HOLTER_FW_MINOR;
		h.fw[2] = HOLTER_FW_PATCH;
		h.battery_pct = 0xFF;
		h.free_mb = free_mb(&total);
		h.file_seq = 0;
		h.prs_zero_mv_x100 = (uint32_t)(banco_param_get(BANCO_P_PRS_CERO_MV) * 100.0f + 0.5f);
		h.prs_mv_per_mmhg_x10000 = (uint32_t)(banco_param_get(BANCO_P_PRS_MV_MMHG) * 10000.0f + 0.5f);
		h.prs_ac_gain_x100 = (uint16_t)(NIBP_AC_GAIN_NOMINAL * 100.0f + 0.5f);
		sdf_build_header(blk, t_unix, &h);
		rc = put_frame(&f, &frames, stage);
		LOG_INF("SD .BIN: grabando %s, %u s de ECG%s", path + sizeof(MOUNT_POINT), secs, prs ? " y presión" : "");

		const uint32_t idx0 = banco_sen_head();
		unsigned np = 0;
		uint32_t prs_idx = 0;

		for (uint32_t k = 0; k < secs && rc == 0; k++) {
			/* Espera las 250 muestras de este segundo. */
			const uint32_t need = idx0 + (k + 1U) * BIN_FS_HZ;
			uint32_t last_head = banco_sen_head();
			int64_t last_prog = k_uptime_get();

			while (banco_sen_head() < need) {
				k_msleep(20);
				const uint32_t hnow = banco_sen_head();

				if (hnow != last_head) {
					last_head = hnow;
					last_prog = k_uptime_get();
				} else if (k_uptime_get() - last_prog > ADC_WAIT_MS || !banco_sen_running()) {
					rc = -ETIMEDOUT;
					*stage = BANCO_SD_ET_ADC;
					break;
				}
			}
			if (rc != 0) {
				break;
			}
			uint8_t flags = tflag;

			for (uint32_t s = 0; s < BIN_FS_HZ; s++) {
				const uint32_t i = idx0 + k * BIN_FS_HZ + s;
				uint16_t e, dc, ac;
				bool lo;

				if (!banco_sen_get(i, &e, &dc, &ac, &lo)) {
					ecg_buf[s] = SDF_NO_DATA;
					lost++;
					continue;
				}
				ecg_buf[s] = (uint16_t)((e & SDF_ECG_CODE_MASK) | (lo ? SDF_ECG_LEADOFF : 0U));
				if (lo) {
					flags |= FLAG_LEADOFF;
				}
				if (prs && ((k * BIN_FS_HZ + s) % BIN_PRS_DECIM) == 0U) {
					if (np == 0U) {
						prs_idx = k * BIN_FS_HZ + s;
					}
					prs_dc[np] = dc;
					prs_ac[np] = ac;
					np++;
				}
			}
			sdf_ecg_begin(blk);
			sdf_ecg_put(blk, 0, ecg_buf, SDF_ECG_PER_FRAME);
			sdf_finish(blk, SDF_TYPE_ECG, flags, t_unix + k, k * BIN_FS_HZ);
			rc = put_frame(&f, &frames, stage);
			if (rc == 0 && np >= BIN_PRS_GROUP) {
				sdf_build_pressure(blk, tflag, t_unix + k, prs_idx, np, prs_dc, prs_ac);
				rc = put_frame(&f, &frames, stage);
				np = 0;
			}
		}
		if (rc == 0 && np > 0U) {
			sdf_build_pressure(blk, tflag, t_unix + secs, prs_idx, np, prs_dc, prs_ac);
			rc = put_frame(&f, &frames, stage);
		}
		if (rc == 0) {
			struct sdf_close_info c = { 0 };

			c.end_epoch = t_unix ? t_unix + secs : 0U;
			c.reason = 0;   /* SD_STOP_NORMAL */
			c.total_samples = (uint32_t)secs * BIN_FS_HZ;
			c.frames = frames;
			c.dropped_ecg = lost;
			c.min_pack_mv = SDF_NO_PACK_MV;
			sdf_build_close(blk, c.end_epoch, &c);
			rc = put_frame(&f, &frames, stage);
		}
		const int src = fs_sync(&f);

		if (rc == 0 && src != 0) {
			rc = src;
			*stage = BANCO_SD_ET_ESCRIBIR;
		}
		(void)fs_close(&f);
	}
	t_ms = (uint32_t)(k_uptime_get() - t0);
	fs_close_all();
	if (started_here) {
		banco_sen_stop();
	}
	if (rc == 0) {
		LOG_INF("SD .BIN: %s listo, %u tramas (%u B) en %u ms, %u muestras perdidas", path + sizeof(MOUNT_POINT),
			frames, frames * SDF_FRAME_SIZE, t_ms, lost);
	} else {
		LOG_WRN("SD .BIN: falló en la etapa %u (rc=%d) tras %u tramas", *stage, rc, frames);
	}
	banco_put_u8(w, *stage);
	banco_put_u32(w, frames);
	banco_put_u32(w, frames * SDF_FRAME_SIZE);
	banco_put_u32(w, t_ms);
	banco_put_cstr(w, path[0] ? path + sizeof(MOUNT_POINT) : "");
	return rc;
}

static int job_list(banco_wr_t *w, uint8_t *stage)
{
	struct fs_dir_t dir;
	struct fs_dirent ent;
	int rc = fs_open_all(stage);
	uint8_t n = 0;
	const size_t pos = w->n;

	banco_put_u8(w, *stage);
	banco_put_u8(w, 0);
	fs_dir_t_init(&dir);
	if (rc == 0) {
		rc = fs_opendir(&dir, MOUNT_POINT);
		if (rc != 0) {
			*stage = BANCO_SD_ET_ABRIR;
		}
	}
	if (rc == 0) {
		while (fs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
			const size_t len = strlen(ent.name);

			if (w->n + 4U + len + 1U > w->cap) {
				break;
			}
			banco_put_u32(w, ent.type == FS_DIR_ENTRY_DIR ? 0xFFFFFFFFU : (uint32_t)ent.size);
			banco_put_cstr(w, ent.name);
			n++;
		}
		(void)fs_closedir(&dir);
	}
	fs_close_all();
	if (!w->ovf) {
		w->b[pos] = *stage;
		w->b[pos + 1U] = n;
	}
	LOG_INF("SD: %u entradas en la raíz", n);
	return rc;
}

static bool name_ok(const char *s, size_t len)
{
	if (len < 6U || len > 12U || strncasecmp(s, "BANCO", 5) != 0) {
		return false;
	}
	for (size_t i = 0; i < len; i++) {
		if (!isalnum((unsigned char)s[i]) && s[i] != '.' && s[i] != '_') {
			return false;
		}
	}
	return true;
}

static int job_borrar(banco_wr_t *w, uint8_t *stage, const uint8_t *a, uint8_t na)
{
	char name[16];
	size_t len = 0;

	while (len < na && len < sizeof(name) - 1U && a[len] != 0U) {
		name[len] = (char)a[len];
		len++;
	}
	name[len] = '\0';
	if (!name_ok(name, len)) {
		banco_put_u8(w, BANCO_SD_ET_NINGUNA);
		return -EINVAL;
	}
	char path[32];
	int rc = fs_open_all(stage);

	if (rc == 0) {
		snprintf(path, sizeof(path), MOUNT_POINT "/%s", name);
		rc = fs_unlink(path);
		if (rc != 0) {
			*stage = BANCO_SD_ET_ABRIR;
		} else {
			LOG_INF("SD: %s borrado", name);
		}
	}
	fs_close_all();
	banco_put_u8(w, *stage);
	return rc;
}

static void sd_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	static sd_job_t j;

	for (;;) {
		(void)k_msgq_get(&sd_q, &j, K_FOREVER);
		const int64_t t0 = k_uptime_get();
		uint8_t stage = BANCO_SD_ET_NINGUNA;
		banco_wr_t w;
		int rc;

		banco_wr_init(&w, tx, sizeof(tx));
		banco_resp_begin(&w, j.seq, j.op, BANCO_RC_OK, 0);
		switch (j.op) {
		case BANCO_OP_SD_INFO:
			rc = job_info(&w, &stage);
			break;
		case BANCO_OP_SD_TEST:
			rc = job_test(&w, &stage, banco_get_u16(j.a));
			break;
		case BANCO_OP_SD_BIN:
			rc = job_bin(&w, &stage, banco_get_u16(j.a));
			break;
		case BANCO_OP_SD_LIST:
			rc = job_list(&w, &stage);
			break;
		default:
			rc = job_borrar(&w, &stage, j.a, j.na);
			break;
		}
		/* El resultado va en la cabecera: [seq][op][rc][errno]. Los datos ya están escritos. */
		tx[2] = (uint8_t)rc_of(rc);
		tx[3] = (uint8_t)((uint16_t)(int16_t)rc & 0xFF);
		tx[4] = (uint8_t)((uint16_t)(int16_t)rc >> 8);
		last_op = j.op;
		last_stage = stage;
		last_errno = (int16_t)rc;
		last_ms = (uint32_t)(k_uptime_get() - t0);
		atomic_set(&busy, 0);
		if (j.seq != 0U) {
			send_resp(&w);
		}
	}
}

void banco_sd_init(void)
{
	k_thread_create(&sd_tid, sd_stack, SD_STACK_SIZE, sd_thread, NULL, NULL, NULL, SD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&sd_tid, "banco_sd");
}

int banco_sd_post(uint8_t seq, uint8_t op, const uint8_t *a, uint8_t na)
{
	sd_job_t j = { .seq = seq, .op = op, .na = (uint8_t)MIN((size_t)na, sizeof(j.a)) };

	if ((op == BANCO_OP_SD_TEST || op == BANCO_OP_SD_BIN) && na < 2U) {
		return -EINVAL;
	}
	if (op == BANCO_OP_SD_TEST) {
		const uint16_t kb = banco_get_u16(a);

		if (kb == 0U || kb > BANCO_SD_KB_MAX) {
			return -EINVAL;
		}
	}
	if (op == BANCO_OP_SD_BIN) {
		const uint16_t s = banco_get_u16(a);

		if (s == 0U || s > BIN_SECONDS_MAX) {
			return -EINVAL;
		}
	}
	if (op == BANCO_OP_SD_BORRAR && na == 0U) {
		return -EINVAL;
	}
	if (!atomic_cas(&busy, 0, 1)) {
		return -EBUSY;
	}
	memcpy(j.a, a, j.na);
	if (k_msgq_put(&sd_q, &j, K_NO_WAIT) != 0) {
		atomic_set(&busy, 0);
		return -EBUSY;
	}
	return 0;
}

bool banco_sd_busy(void)
{
	return atomic_get(&busy) != 0;
}

void banco_sd_status(banco_wr_t *w)
{
	banco_sd_t s = {
		.ocupada = banco_sd_busy() ? 1U : 0U,
		.ult_op = last_op,
		.ult_etapa = last_stage,
		.ult_errno = last_errno,
		.ult_ms = last_ms,
	};

	s.estado = s.ocupada ? BANCO_EST_EN_CURSO
		 : (last_op == 0U) ? BANCO_EST_APAGADA
		 : (last_errno == 0) ? BANCO_EST_OK : BANCO_EST_FALLA;
	banco_enc_sd(w, &s);
}
