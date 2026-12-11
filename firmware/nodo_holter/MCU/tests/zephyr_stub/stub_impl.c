/* Implementación en el PC de lo mínimo que storage_sd.c pide a Zephyr (ver zephyr/kernel.h de esta carpeta). */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/fs/fs.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

int64_t stub_now_ms;
int stub_log_enabled;
const struct device stub_spi_dev;
int stub_disk_init_rc;
int stub_disk_init_fail_count;   /* cantidad de disk_access_init que fallan con -EIO antes de responder */
int stub_fs_fail_writes;   /* cantidad de fs_write que fallan con -EIO (inyección de fallas) */

static const char *root(void)
{
	const char *r = getenv("STUB_SD_ROOT");

	return r ? r : "stub_sd_root";
}

static void host_path(const char *path, char *out, size_t n)
{
	const char *p = strchr(path, ':');   /* "/SD:/YYMMDDnn.BIN" -> "<root>/YYMMDDnn.BIN" */

	snprintf(out, n, "%s%s", root(), p ? p + 1 : path);
}

void fs_file_t_init(struct fs_file_t *f) { f->fp = NULL; }
int fs_mount(struct fs_mount_t *m) { (void)m; mkdir(root(), 0755); return 0; }
int fs_unmount(struct fs_mount_t *m) { (void)m; return 0; }

int fs_stat(const char *path, struct fs_dirent *e)
{
	char hp[128];
	struct stat st;

	(void)e;
	host_path(path, hp, sizeof(hp));
	return stat(hp, &st) == 0 ? 0 : -ENOENT;
}

int fs_statvfs(const char *path, struct fs_statvfs *s)
{
	(void)path;
	s->f_bsize = s->f_frsize = 512;
	s->f_blocks = s->f_bfree = 10UL * 1024 * 1024 * 2;   /* 10 GB libres */
	return 0;
}

int fs_open(struct fs_file_t *f, const char *path, int flags)
{
	char hp[128];

	host_path(path, hp, sizeof(hp));
	f->fp = fopen(hp, (flags & FS_O_READ) ? "w+b" : "wb");
	return f->fp ? 0 : -EIO;
}

ssize_t fs_write(struct fs_file_t *f, const void *p, size_t n)
{
	if (stub_fs_fail_writes > 0) {
		stub_fs_fail_writes--;
		return -EIO;
	}
	return (ssize_t)fwrite(p, 1, n, f->fp);
}

int fs_seek(struct fs_file_t *f, off_t off, int w) { return fseek(f->fp, off, w); }
ssize_t fs_read(struct fs_file_t *f, void *p, size_t n) { return (ssize_t)fread(p, 1, n, f->fp); }
int fs_sync(struct fs_file_t *f) { return fflush(f->fp); }
int fs_close(struct fs_file_t *f) { int r = fclose(f->fp); f->fp = NULL; return r; }

void fs_dir_t_init(struct fs_dir_t *d) { d->d = NULL; d->path[0] = '\0'; }

int fs_opendir(struct fs_dir_t *d, const char *path)
{
	host_path(path, d->path, sizeof(d->path));
	d->d = opendir(d->path);
	return d->d ? 0 : -ENOENT;
}

int fs_readdir(struct fs_dir_t *d, struct fs_dirent *e)
{
	struct dirent *de;

	do {
		de = readdir(d->d);
	} while (de && (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0));
	if (!de) {
		e->name[0] = '\0';   /* fin del directorio, como Zephyr */
		return 0;
	}
	char hp[400];
	struct stat st;

	snprintf(hp, sizeof(hp), "%s/%s", d->path, de->d_name);
	stat(hp, &st);
	e->type = S_ISDIR(st.st_mode) ? FS_DIR_ENTRY_DIR : FS_DIR_ENTRY_FILE;
	e->size = (size_t)st.st_size;
	snprintf(e->name, sizeof(e->name), "%s", de->d_name);
	return 0;
}

int fs_closedir(struct fs_dir_t *d) { int r = d->d ? closedir(d->d) : 0; d->d = NULL; return r; }

int fs_unlink(const char *path)
{
	char hp[128];

	host_path(path, hp, sizeof(hp));
	return unlink(hp) == 0 ? 0 : -EIO;
}
