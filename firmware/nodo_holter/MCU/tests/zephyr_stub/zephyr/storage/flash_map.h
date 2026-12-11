#ifndef STUB_FLASH_MAP_H_
#define STUB_FLASH_MAP_H_
#include <stdint.h>
#include <stddef.h>
#include <zephyr/device.h>
struct flash_area {
	const struct device *fa_dev;
	long fa_off;
	size_t fa_size;
};
#define FIXED_PARTITION_ID(label) 0
int flash_area_open(uint8_t id, const struct flash_area **fa);
#endif
