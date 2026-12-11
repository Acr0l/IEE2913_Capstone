#ifndef STUB_FS_H_
#define STUB_FS_H_
#include <zephyr/kernel.h>
#include <sys/types.h>
struct fs_file_t { FILE *fp; };
struct fs_mount_t { int type; const char *mnt_point; void *fs_data; int flags; };
#include <dirent.h>
enum fs_dir_entry_type { FS_DIR_ENTRY_FILE = 0, FS_DIR_ENTRY_DIR };
struct fs_dirent { enum fs_dir_entry_type type; char name[256]; size_t size; };
struct fs_dir_t { DIR *d; char path[128]; };
struct fs_statvfs { unsigned long f_bsize, f_frsize, f_blocks, f_bfree; };
#define FS_FATFS 1
#define FS_MOUNT_FLAG_NO_FORMAT 1
#define FS_O_CREATE 1
#define FS_O_WRITE 2
#define FS_O_READ 4
#define FS_O_RDWR (FS_O_READ | FS_O_WRITE)
#define FS_SEEK_SET 0
#define FS_SEEK_END 2
void fs_file_t_init(struct fs_file_t *f);
int fs_mount(struct fs_mount_t *m);
int fs_unmount(struct fs_mount_t *m);
int fs_stat(const char *path, struct fs_dirent *e);
int fs_statvfs(const char *path, struct fs_statvfs *s);
int fs_open(struct fs_file_t *f, const char *path, int flags);
ssize_t fs_write(struct fs_file_t *f, const void *p, size_t n);
ssize_t fs_read(struct fs_file_t *f, void *p, size_t n);
int fs_seek(struct fs_file_t *f, off_t off, int whence);
int fs_sync(struct fs_file_t *f);
int fs_close(struct fs_file_t *f);
void fs_dir_t_init(struct fs_dir_t *d);
int fs_opendir(struct fs_dir_t *d, const char *path);
int fs_readdir(struct fs_dir_t *d, struct fs_dirent *e);
int fs_closedir(struct fs_dir_t *d);
int fs_unlink(const char *path);
#endif
