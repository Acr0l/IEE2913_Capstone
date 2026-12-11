#ifndef STUB_DEVICE_H_
#define STUB_DEVICE_H_
#include <zephyr/kernel.h>
struct device { int dummy; };
extern const struct device stub_spi_dev;
#define DT_NODELABEL(x) x
#define DEVICE_DT_GET(x) (&stub_spi_dev)
static inline bool device_is_ready(const struct device *d) { (void)d; return true; }
#endif
