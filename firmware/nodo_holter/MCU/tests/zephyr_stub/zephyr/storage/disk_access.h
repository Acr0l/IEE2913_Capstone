#include <zephyr/kernel.h>
#define DISK_IOCTL_CTRL_DEINIT 1
extern int stub_disk_init_rc;
extern int stub_disk_init_fail_count;
static inline int disk_access_init(const char *n)
{
	(void)n;
	if (stub_disk_init_fail_count > 0) {
		stub_disk_init_fail_count--;
		return -EIO;
	}
	return stub_disk_init_rc;
}
static inline int disk_access_ioctl(const char *n, int c, void *b) { (void)n; (void)c; (void)b; return 0; }
