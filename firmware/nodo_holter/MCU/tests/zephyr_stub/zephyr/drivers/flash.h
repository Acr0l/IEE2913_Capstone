#ifndef STUB_FLASH_H_
#define STUB_FLASH_H_
#include <stdint.h>
#include <stddef.h>
#include <zephyr/device.h>
struct flash_pages_info {
	long start_offset;
	size_t size;
	uint32_t index;
};
int flash_get_page_info_by_offs(const struct device *dev, long offs, struct flash_pages_info *info);
#endif
