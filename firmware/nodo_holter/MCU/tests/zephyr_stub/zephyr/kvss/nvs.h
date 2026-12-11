#ifndef STUB_NVS_H_
#define STUB_NVS_H_
/* NVS simulada en RAM para test_tech_params.c (nvs_thresholds.c real). La implementa la prueba. */
#include <stdint.h>
#include <stddef.h>
#include <zephyr/device.h>
struct nvs_fs {
	const struct device *flash_device;
	long offset;
	uint32_t sector_size;
	uint32_t sector_count;
};
int nvs_mount(struct nvs_fs *fs);
int nvs_read(struct nvs_fs *fs, uint16_t id, void *data, size_t len);
int nvs_write(struct nvs_fs *fs, uint16_t id, const void *data, size_t len);
int nvs_delete(struct nvs_fs *fs, uint16_t id);
#endif
