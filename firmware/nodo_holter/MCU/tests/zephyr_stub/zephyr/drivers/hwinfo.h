#include <zephyr/kernel.h>
static inline int hwinfo_get_device_id(uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) { b[i] = (uint8_t)(0xA0 + i); } return (int)n; }
