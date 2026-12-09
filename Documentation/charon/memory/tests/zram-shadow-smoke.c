// SPDX-License-Identifier: GPL-2.0-only
/* Disposable initramfs smoke test; never touches a pre-existing ZRAM disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define CONTROL "/sys/class/zram-control/"
#define PAGE_BYTES 4096
#define DEVICE_BYTES (16 * 1024 * 1024)
static int fd = -1, id = -1, owned_dev;
static char dir[128], node[128];

static int read_text(const char *path, char *buf, size_t cap)
{
	int open_fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (open_fd < 0)
		return -1;
	n = read(open_fd, buf, cap - 1);
	close(open_fd);
	if (n < 0 || (size_t)n >= cap - 1)
		return -1;
	buf[n] = '\0';
	return 0;
}

static int attr_read(const char *name, char *buf, size_t cap)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return read_text(path, buf, cap);
}

static int write_text(const char *path, const char *value)
{
	int open_fd = open(path, O_WRONLY | O_CLOEXEC);
	size_t len = strlen(value);
	ssize_t n;

	if (open_fd < 0)
		return -1;
	n = write(open_fd, value, len);
	close(open_fd);
	return n == (ssize_t)len ? 0 : -1;
}

static int attr_write(const char *name, const char *value)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return write_text(path, value);
}

static int isolated_guest(void)
{
	char cmd[4096], *token, *save;
	int found = 0;

	if (getppid() != 1 || read_text("/proc/cmdline", cmd, sizeof(cmd)))
		return 0;
	for (token = strtok_r(cmd, " \t\n", &save); token;
	     token = strtok_r(NULL, " \t\n", &save))
		if (!strcmp(token, "charon_sddc_test=1"))
			found = 1;
	return found;
}

static int close_device(void)
{
	char num[24];
	int ret = 0;

	if (fd >= 0) {
		ret |= close(fd);
		fd = -1;
	}
	if (owned_dev) {
		ret |= attr_write("reset", "1");
	}
	if (id >= 0) {
		snprintf(num, sizeof(num), "%d", id);
		ret |= write_text(CONTROL "hot_remove", num);
	}
	return ret;
}

static int smoke(void)
{
	static unsigned char written[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char got[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	struct stat info;
	uint64_t range[2] = { PAGE_BYTES, PAGE_BYTES };
	unsigned int maj, min;
	unsigned long long accepted, completed, stale, failed, full, previous_completed;
	char buf[512], *end;
	long new_id;
	int trial, i, j;

	if (read_text(CONTROL "hot_add", buf, sizeof(buf)))
		return -1;
	errno = 0;
	new_id = strtol(buf, &end, 10);
	if (errno || end == buf || strcmp(end, "\n") ||
	    new_id < 0 || new_id > 1048575)
		return -1;
	id = (int)new_id;
	snprintf(dir, sizeof(dir), "/sys/block/zram%d", id);
	snprintf(node, sizeof(node), "/dev/zram%d", id);
	if (attr_read("dev", buf, sizeof(buf)) ||
	    sscanf(buf, "%u:%u", &maj, &min) != 2 ||
	    attr_read("initstate", buf, sizeof(buf)) || strcmp(buf, "0\n") ||
	    attr_read("charon_sddc_shadow", buf, sizeof(buf)) || strcmp(buf, "0\n"))
		return -1;

	if (attr_write("charon_sddc_shadow", "1") ||
	    attr_write("disksize", "16777216"))
		return -1;
	owned_dev = 1;
	if (attr_write("charon_sddc_shadow", "0") == 0)
		return -1;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &info) || !S_ISBLK(info.st_mode) ||
	    info.st_rdev != makedev(maj, min))
		return -1;

	for (trial = 0; trial < 64; trial++) {
		/* Require new worker progress for each discard cycle, not an old count. */
		if (!(trial % 4)) {
			if (attr_read("charon_sddc_shadow_stat", buf, sizeof(buf)) ||
			    sscanf(buf, "accepted=%llu completed=%llu stale=%llu failed=%llu full=%llu",
				   &accepted, &previous_completed, &stale, &failed, &full) != 5 || failed)
				return -1;
		}
		for (i = 0; i < PAGE_BYTES; i++)
			written[i] = (unsigned char)(((i / 32) + trial) % 97);
		if (pwrite(fd, written, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
		    pread(fd, got, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(written, got, PAGE_BYTES))
			return -1;
		if (!(trial % 4)) {
			for (j = 0; j < 100; j++) {
				if (attr_read("charon_sddc_shadow_stat", buf, sizeof(buf)) ||
				    sscanf(buf, "accepted=%llu completed=%llu stale=%llu failed=%llu full=%llu",
					   &accepted, &completed, &stale, &failed, &full) != 5 ||
				    failed)
					return -1;
				if (accepted && completed > previous_completed)
					break;
				usleep(10000);
			}
			if (j == 100 || completed <= previous_completed || ioctl(fd, BLKDISCARD, range) ||
			    pread(fd, got, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES)
				return -1;
			for (i = 0; i < PAGE_BYTES; i++)
				if (got[i])
					return -1;
		}
	}

	if (close(fd))
		return -1;
	fd = -1;
	if (attr_write("reset", "1"))
		return -1;
	owned_dev = 0;
	if (attr_read("initstate", buf, sizeof(buf)) || strcmp(buf, "0\n") ||
	    attr_read("charon_sddc_shadow", buf, sizeof(buf)) || strcmp(buf, "0\n") ||
	    attr_read("charon_sddc_shadow_stat", buf, sizeof(buf)) ||
	    strcmp(buf, "accepted=0 completed=0 stale=0 failed=0 full=0\n"))
		return -1;
	return 0;
}

int main(void)
{
	int ret;

	if (!isolated_guest()) {
		fputs("REFUSED: run from guest PID 1 with charon_sddc_test=1\n", stderr);
		return 2;
	}
	ret = smoke();
	if (close_device() || ret) {
		fputs("CHARON_SDDC_SHADOW_FAIL\n", stderr);
		return 1;
	}
	puts("CHARON_SDDC_SHADOW_PASS");
	return 0;
}
