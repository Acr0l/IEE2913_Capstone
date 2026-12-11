#include <zephyr/device.h>
#define PM_DEVICE_ACTION_SUSPEND 1
#define PM_DEVICE_ACTION_RESUME 2
static inline int pm_device_action_run(const struct device *d, int a) { (void)d; (void)a; return 0; }
