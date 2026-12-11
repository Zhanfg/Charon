// SPDX-License-Identifier: GPL-2.0-only
/* Disposable initramfs smoke test; never touches a pre-existing ZRAM disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <sys/random.h>
#include <pthread.h>
#include <signal.h>
#include <sys/time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define CONTROL "/sys/class/zram-control/"
#define PAGE_BYTES 4096
#define DEVICE_BYTES (16 * 1024 * 1024)
static int fd = -1, id = -1, owned_dev, swap_active;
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


/* A single known scratch swap area; reject unrelated or malformed rows. */
static int swap_used(int active, unsigned long *used)
{
	char buf[1024], path[128], type[24], extra;
	unsigned long size;
	int prio;
	char *entry, *end;

	if (read_text("/proc/swaps", buf, sizeof(buf)) ||
	    strncmp(buf, "Filename", 8))
		return -1;
	entry = strchr(buf, '\n');
	if (!entry)
		return -1;
	entry++;
	*used = 0;
	if (!active)
		return *entry ? -1 : 0;
	end = strchr(entry, '\n');
	if (!end || end[1])
		return -1;
	*end = '\0';
	if (sscanf(entry, "%127s %23s %lu %lu %d %c",
		   path, type, &size, used, &prio, &extra) != 5 ||
	    strcmp(path, node) || strcmp(type, "partition") ||
	    !size || *used > size)
		return -1;
	return 0;
}

static unsigned char swap_byte(size_t off)
{
	return (unsigned char)((off / 128 + off / PAGE_BYTES * 19) % 251);
}

#define OWNER_CGROUP "/charon-owner-cg"

struct swap_group {
	char path[128];
	int created;
	int joined;
	unsigned long long before_bytes;
};

static int group_memory(const struct swap_group *group, unsigned long long *value)
{
	char path[160], buf[80];

	snprintf(path, sizeof(path), "%s/memory.current", group->path);
	return read_text(path, buf, sizeof(buf)) || sscanf(buf, "%llu", value) != 1;
}

static int group_leave(struct swap_group *group)
{
	if (group->joined) {
		if (write_text(OWNER_CGROUP "/cgroup.procs", "0"))
			return -1;
		group->joined = 0;
	}
	if (group->created) {
		if (rmdir(group->path))
			return -1;
		group->created = 0;
	}
	return 0;
}

/* Remove the charging cgroup with the test mapping still resident and live. */
static int group_retire(struct swap_group *group, size_t mapped_bytes)
{
	unsigned long long bytes;

	if (!group->joined || group_memory(group, &bytes) ||
	    bytes < group->before_bytes || bytes - group->before_bytes < mapped_bytes / 2)
		return -1;
	return group_leave(group);
}

static int swap_smoke(struct swap_group *retiring)
{
	enum { NR_PAGES = 128, MAP_BYTES = NR_PAGES * PAGE_BYTES };
	static unsigned char hdr[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	const uint32_t version = 1, last_page = DEVICE_BYTES / PAGE_BYTES - 1;
	unsigned char residency[NR_PAGES], *mapping = MAP_FAILED;
	unsigned long used;
	size_t i;
	int attempt, nonresident, ret = -1;

	if (swap_used(0, &used))
		return -1;

	/*
	 * Linux swap_header.info starts after the 1024-byte bootbits area.
	 * Version and last_page use native byte order; remaining fields are zero.
	 */
	memcpy(hdr + 1024, &version, sizeof(version));
	memcpy(hdr + 1028, &last_page, sizeof(last_page));
	memcpy(hdr + PAGE_BYTES - 10, "SWAPSPACE2", 10);
	if (pwrite(fd, hdr, sizeof(hdr), 0) != sizeof(hdr))
		return -1;
	ret = close(fd);
	fd = -1;
	if (ret || swapon(node, 0))
		return -1;
	ret = -1;
	swap_active = 1;
	if (swap_used(1, &used) || used)
		goto out;

	mapping = mmap(NULL, MAP_BYTES, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mapping == MAP_FAILED || madvise(mapping, MAP_BYTES, MADV_NOHUGEPAGE))
		goto out;
	for (i = 0; i < MAP_BYTES; i++)
		mapping[i] = swap_byte(i);
	if (retiring && group_retire(retiring, MAP_BYTES))
		goto out;

	for (attempt = 0; attempt < 30; attempt++) {
		if (madvise(mapping, MAP_BYTES, MADV_PAGEOUT))
			goto out;
		usleep(20000);
		if (mincore(mapping, MAP_BYTES, residency) || swap_used(1, &used))
			goto out;
		nonresident = 0;
		for (i = 0; i < NR_PAGES; i++)
			nonresident += !(residency[i] & 1);
		if (used && nonresident)
			break;
	}
	if (attempt == 30)
		goto out;
	for (i = 0; i < MAP_BYTES; i++)
		if (mapping[i] != swap_byte(i))
			goto out;

	/* Page freshly swapped data in via swapoff before validating it again. */
	for (i = 0; i < MAP_BYTES; i++)
		mapping[i] = swap_byte(i) ^ 0xff;
	for (attempt = 0; attempt < 30; attempt++) {
		if (madvise(mapping, MAP_BYTES, MADV_PAGEOUT))
			goto out;
		usleep(20000);
		if (mincore(mapping, MAP_BYTES, residency) || swap_used(1, &used))
			goto out;
		nonresident = 0;
		for (i = 0; i < NR_PAGES; i++)
			nonresident += !(residency[i] & 1);
		if (used && nonresident)
			break;
	}
	if (attempt == 30 || swapoff(node))
		goto out;
	swap_active = 0;
	if (swap_used(0, &used))
		goto out;
	for (i = 0; i < MAP_BYTES; i++)
		if (mapping[i] != (unsigned char)(swap_byte(i) ^ 0xff))
			goto out;
	puts("CHARON_SDDC_SWAP_PASS");
	ret = 0;
out:
	if (mapping != MAP_FAILED && munmap(mapping, MAP_BYTES))
		ret = -1;
	return ret;
}



static int owner_count(unsigned long long *value)
{
	char buf[80], more;

	return attr_read("charon_swap_owner_stat", buf, sizeof(buf)) ||
	       sscanf(buf, "observed=%llu %c", value, &more) != 1;
}

static int owner_tag_count(unsigned long long *value)
{
	char buf[80], more;

	return attr_read("charon_swap_owner_tags", buf, sizeof(buf)) ||
	       sscanf(buf, "tagged=%llu %c", value, &more) != 1;
}

static int owner_group_trial(dev_t expected, const char *name, int retire)
{
	struct swap_group group = {0};
	unsigned long long before, after, tags_before, tags_after;
	char path[160];
	struct stat dev;
	int ret = -1;

	if (owner_count(&before) || owner_tag_count(&tags_before))
		return -1;
	snprintf(group.path, sizeof(group.path), OWNER_CGROUP "/%s", name);
	if (mkdir(group.path, 0700))
		return -1;
	group.created = 1;
	snprintf(path, sizeof(path), "%s/cgroup.procs", group.path);
	if (write_text(path, "0"))
		goto out;
	group.joined = 1;
	if (group_memory(&group, &group.before_bytes))
		goto out;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &dev) || !S_ISBLK(dev.st_mode) ||
	    dev.st_rdev != expected || swap_smoke(retire ? &group : NULL))
		goto out;
	if (owner_count(&after) || owner_tag_count(&tags_after) ||
	    (retire ? after != before || tags_after != tags_before :
		      after <= before || tags_after <= tags_before))
		goto out;
	ret = 0;
out:
	if (group_leave(&group))
		ret = -1;
	return ret;
}

static int owned_swap_smoke(dev_t expected)
{
	unsigned long long before, tags;
	int ret = -1;

	if (owner_count(&before) || before || owner_tag_count(&tags) || tags)
		return -1; /* Raw disk writes and root-MemCG swap must not count. */
	if (mkdir(OWNER_CGROUP, 0700))
		return -1;
	if (mount("none", OWNER_CGROUP, "cgroup2",
		  MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL))
		goto out;
	if (!write_text(OWNER_CGROUP "/cgroup.subtree_control", "+memory") &&
	    !owner_group_trial(expected, "test-a", 0) &&
	    !owner_group_trial(expected, "test-b", 0) &&
	    !owner_group_trial(expected, "test-retired", 1) &&
	    !owner_group_trial(expected, "test-retired", 0))
		ret = 0;
	if (umount(OWNER_CGROUP))
		ret = -1;
out:
	if (rmdir(OWNER_CGROUP))
		ret = -1;
	if (!ret) {
		puts("CHARON_SDDC_OWNER_RETIRE_PASS");
		puts("CHARON_SDDC_OWNER_PASS");
		puts("CHARON_SWAP_OWNER_TAGS_PASS sampled=1 root_excluded=1 retired_excluded=1");
	}
	return ret;
}


struct zram_bytes {
	unsigned long long logical, compressed, pool;
};

static int mm_bytes(struct zram_bytes *n)
{
	char buf[256];

	return attr_read("mm_stat", buf, sizeof(buf)) ||
	       sscanf(buf, "%llu %llu %llu", &n->logical, &n->compressed,
		      &n->pool) != 3;
}

/* Deterministic mixed corpus, not a workload benchmark or app trace. */
static void recompress_page(unsigned char *page, unsigned int slot)
{
	uint32_t x = UINT32_C(0x9e3779b9) ^ (slot + 1);
	size_t i;

	for (i = 0; i < PAGE_BYTES; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		switch (slot % 4) {
		case 0:
			page[i] = (unsigned char)(x & 7);
			break;
		case 1:
			page[i] = (unsigned char)(x & 31);
			break;
		case 2:
			page[i] = (i % 16 < 13) ? (unsigned char)(i / 128) :
				  (unsigned char)x;
			break;
		default:
			page[i] = (unsigned char)x;
		}
	}
}

static int recompress_trial(dev_t expected, const char *algo, unsigned int slots,
			    int require_savings)
{
	static unsigned char written[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char readback[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	struct zram_bytes before, after;
	char buf[512], selected[32], option[80];
	struct stat dev;
	struct timespec start, stop;
	unsigned long long start_ns, stop_ns;
	size_t i;
	int rc;

	if (swap_active)
		return -1;
	snprintf(option, sizeof(option), "algo=%s priority=1", algo);
	snprintf(selected, sizeof(selected), "[%s]", algo);
	if (attr_read("comp_algorithm", buf, sizeof(buf)) || !strstr(buf, "[lz4]") ||
	    attr_write("recomp_algorithm", option) ||
	    attr_read("recomp_algorithm", buf, sizeof(buf)) || !strstr(buf, selected) ||
	    attr_write("disksize", "16777216"))
		return -1;
	owned_dev = 1;

	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &dev) || !S_ISBLK(dev.st_mode) || dev.st_rdev != expected)
		return -1;

	for (i = 0; i < slots; i++) {
		recompress_page(written, i);
		if (pwrite(fd, written, PAGE_BYTES, i * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	snprintf(option, sizeof(option), "type=idle algo=%s", algo);
	if (mm_bytes(&before) || before.logical != slots * PAGE_BYTES ||
	    !before.compressed || !before.pool || attr_write("idle", "all") ||
	    clock_gettime(CLOCK_MONOTONIC, &start) || attr_write("recompress", option) ||
	    clock_gettime(CLOCK_MONOTONIC, &stop) || mm_bytes(&after) ||
	    after.logical != before.logical || after.compressed > before.compressed ||
	    (require_savings && after.compressed == before.compressed))
		return -1;

	for (i = 0; i < slots; i++) {
		recompress_page(written, i);
		if (pread(fd, readback, PAGE_BYTES, i * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(written, readback, PAGE_BYTES))
			return -1;
	}

	start_ns = (unsigned long long)start.tv_sec * 1000000000ULL + start.tv_nsec;
	stop_ns = (unsigned long long)stop.tv_sec * 1000000000ULL + stop.tv_nsec;
	if (stop_ns <= start_ns)
		return -1;
	printf("CHARON_NATIVE_RECOMP algo=%s slots=%u compressed=%llu->%llu pool=%llu->%llu elapsed_ns=%llu\n",
	       algo, slots, before.compressed, after.compressed, before.pool, after.pool,
	       stop_ns - start_ns);
	rc = close(fd);
	fd = -1;
	if (rc || attr_write("reset", "1"))
		return -1;
	owned_dev = 0;
	return 0;
}

static int recompress_matrix(dev_t expected)
{
	static const unsigned int sizes[] = {256, 1024, 3072};
	size_t i;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
		if (recompress_trial(expected, "zstd-page", sizes[i], 1) ||
		    recompress_trial(expected, "lz4kd", sizes[i], 0))
			return -1;
	puts("CHARON_NATIVE_RECOMP_MATRIX_PASS");
	return 0;
}



/* The reader covers target slots; the writer never changes the reader's bytes. */
struct window_io {
	atomic_uint reads, writes;
	atomic_bool stop, failed;
};

static void *window_reader(void *opaque)
{
	struct window_io *io = opaque;
	unsigned char expected[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char got[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned int i = 0;

	while (!atomic_load(&io->stop)) {
		recompress_page(expected, i);
		if (pread(fd, got, PAGE_BYTES, (off_t)i * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(expected, got, PAGE_BYTES)) {
			atomic_store(&io->failed, 1);
			break;
		}
		atomic_fetch_add(&io->reads, 1);
		i = (i + 1) % 256;
	}
	return NULL;
}

static void *window_writer(void *opaque)
{
	struct window_io *io = opaque;
	unsigned char page[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char got[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned int generation = 0;
	const off_t offset = 300 * PAGE_BYTES;

	while (!atomic_load(&io->stop)) {
		recompress_page(page, 300 + (generation++ % 251));
		if (pwrite(fd, page, PAGE_BYTES, offset) != PAGE_BYTES ||
		    pread(fd, got, PAGE_BYTES, offset) != PAGE_BYTES ||
		    memcmp(page, got, PAGE_BYTES)) {
			atomic_store(&io->failed, 1);
			break;
		}
		atomic_fetch_add(&io->writes, 1);
	}
	return NULL;
}

static int concurrent_scan(void)
{
	struct window_io io = { 0 };
	struct zram_bytes before, after;
	pthread_t reader, writer;
	unsigned int reads, writes, during_reads, during_writes;
	unsigned char page[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	int rc = -1, i;

	/* Seed the writer's slot before taking a baseline so logical size is fixed. */
	recompress_page(page, 300);
	if (pwrite(fd, page, PAGE_BYTES, 300 * PAGE_BYTES) != PAGE_BYTES ||
	    mm_bytes(&before) || pthread_create(&reader, NULL, window_reader, &io))
		return -1;
	if (pthread_create(&writer, NULL, window_writer, &io)) {
		atomic_store(&io.stop, 1);
		pthread_join(reader, NULL);
		return -1;
	}
	for (i = 0; i < 1000 && !atomic_load(&io.failed); i++) {
		if (atomic_load(&io.reads) >= 8 && atomic_load(&io.writes) >= 8)
			break;
		usleep(1000);
	}
	reads = atomic_load(&io.reads);
	writes = atomic_load(&io.writes);
	if (reads >= 8 && writes >= 8 && !atomic_load(&io.failed)) {
		for (i = 0; i < 4; i++) {
			char command[120];

			snprintf(command, sizeof(command),
				 "type=idle algo=zstd-page charon_scan_start=%d charon_scan_slots=64",
				 64 * i);
			if (attr_write("idle", "all") || attr_write("recompress", command))
				break;
			/* Bounded yield between windows, not part of the syscall. */
			usleep(1000);
		}
		if (i == 4)
			rc = 0;
	}
	during_reads = atomic_load(&io.reads) - reads;
	during_writes = atomic_load(&io.writes) - writes;
	atomic_store(&io.stop, 1);
	if (pthread_join(reader, NULL))
		rc = -1;
	if (pthread_join(writer, NULL))
		rc = -1;
	if (rc || atomic_load(&io.failed) || !during_reads || !during_writes ||
	    mm_bytes(&after) || after.logical != before.logical ||
	    after.compressed >= before.compressed)
		return -1;
	printf("CHARON_RECOMP_CONCURRENT_PASS read_ops=%u write_ops=%u\n",
	       during_reads, during_writes);
	return 0;
}

static int bounded_scan_smoke(dev_t expected)
{
	enum { SLOTS = 256 };
	static unsigned char written[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char readback[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	const char *base = "type=idle algo=zstd-page";
	struct zram_bytes before, first, replay, second;
	char buf[160], command[160];
	struct stat dev;
	size_t i;
	int rc;

	if (swap_active || attr_read("charon_recompress_scan_max", buf, sizeof(buf)) ||
	    strcmp(buf, "4096\n") ||
	    attr_write("recomp_algorithm", "algo=zstd-page priority=1") ||
	    attr_write("disksize", "16777216"))
		return -1;
	owned_dev = 1;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &dev) || !S_ISBLK(dev.st_mode) || dev.st_rdev != expected)
		return -1;

	for (i = 0; i < SLOTS; i++) {
		recompress_page(written, i);
		if (pwrite(fd, written, PAGE_BYTES, i * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	if (mm_bytes(&before) || attr_write("idle", "all") ||
	    !attr_write("recompress", "type=idle charon_scan_start=0") ||
	    !attr_write("recompress", "type=idle charon_scan_start=0 charon_scan_slots=0") ||
	    !attr_write("recompress", "type=idle charon_scan_start=0 charon_scan_slots=4097") ||
	    !attr_write("recompress", "type=idle charon_scan_start=4096 charon_scan_slots=1") ||
	    !attr_write("recompress", "type=idle charon_scan_start=0 charon_scan_start=1 charon_scan_slots=1") ||
	    mm_bytes(&first) || first.compressed != before.compressed)
		return -1;

	snprintf(command, sizeof(command), "%s charon_scan_start=0 charon_scan_slots=128", base);
	if (attr_write("recompress", command) || mm_bytes(&first) ||
	    first.compressed >= before.compressed || attr_write("idle", "all") ||
	    attr_write("recompress", command) || mm_bytes(&replay) ||
	    replay.compressed != first.compressed)
		return -1;

	snprintf(command, sizeof(command), "%s charon_scan_start=128 charon_scan_slots=128", base);
	if (attr_write("recompress", command) || mm_bytes(&second) ||
	    second.compressed >= first.compressed || second.logical != before.logical)
		return -1;
	for (i = 0; i < SLOTS; i++) {
		recompress_page(written, i);
		if (pread(fd, readback, PAGE_BYTES, i * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(written, readback, PAGE_BYTES))
			return -1;
	}
	/* Rewrite the same bytes as fresh LZ4 objects for the concurrent trial. */
	for (i = 0; i < SLOTS; i++) {
		recompress_page(written, i);
		if (pwrite(fd, written, PAGE_BYTES, i * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	if (concurrent_scan())
		return -1;
	for (i = 0; i < SLOTS; i++) {
		recompress_page(written, i);
		if (pread(fd, readback, PAGE_BYTES, i * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(written, readback, PAGE_BYTES))
			return -1;
	}
	rc = close(fd);
	fd = -1;
	if (rc || attr_write("reset", "1"))
		return -1;
	owned_dev = 0;
	puts("CHARON_RECOMP_WINDOW_PASS");
	return 0;
}


static volatile sig_atomic_t scan_alarm;

static void scan_alarm_handler(int signum)
{
	(void)signum;
	scan_alarm = 1;
}

static int interrupt_scan_smoke(dev_t expected)
{
	enum { SLOTS = 1024 };
	static unsigned char page[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char got[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	const char *cmd = "type=idle algo=zstd-page charon_scan_start=0 charon_scan_slots=1024";
	const struct itimerval disarm = { 0 };
	struct sigaction action = { .sa_handler = scan_alarm_handler }, old;
	struct zram_bytes before, partial, final;
	struct stat dev;
	char attr[256];
	int ctl, trial, i, rc, saved_errno;
	ssize_t written;

	if (swap_active || attr_write("recomp_algorithm", "algo=zstd-page priority=1") ||
	    attr_write("disksize", "16777216"))
		return -1;
	owned_dev = 1;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &dev) || !S_ISBLK(dev.st_mode) || dev.st_rdev != expected)
		return -1;
	for (i = 0; i < SLOTS; i++) {
		recompress_page(page, i);
		if (pwrite(fd, page, PAGE_BYTES, (off_t)i * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	if (mm_bytes(&before) || attr_write("idle", "all"))
		return -1;
	snprintf(attr, sizeof(attr), "%s/recompress", dir);
	ctl = open(attr, O_WRONLY | O_CLOEXEC);
	if (ctl < 0)
		return -1;
	if (sigemptyset(&action.sa_mask) || sigaction(SIGALRM, &action, &old)) {
		close(ctl);
		return -1;
	}

	/* No restart on EINTR. Reject a signal that only preempted the write. */
	rc = -1;
	for (trial = 0; trial < 5; trial++) {
		struct itimerval alarm = { .it_value = { .tv_usec = 1000L << trial } };

		scan_alarm = 0;
		if (setitimer(ITIMER_REAL, &alarm, NULL))
			break;
		written = write(ctl, cmd, strlen(cmd));
		saved_errno = errno;
		if (setitimer(ITIMER_REAL, &disarm, NULL))
			break;
		if (written >= 0 || saved_errno != EINTR || !scan_alarm ||
		    mm_bytes(&partial) || partial.logical != before.logical)
			break;
		if (partial.compressed < before.compressed) {
			rc = 0;
			break;
		}
	}
	/* No further timer delivery before restoring the disposition. */
	if (setitimer(ITIMER_REAL, &disarm, NULL))
		rc = -1;
	if (sigaction(SIGALRM, &old, NULL))
		rc = -1;
	if (close(ctl) || rc || attr_write("recompress", cmd) ||
	    mm_bytes(&final) || final.logical != before.logical ||
	    final.compressed >= partial.compressed)
		return -1;
	for (i = 0; i < SLOTS; i++) {
		recompress_page(page, i);
		if (pread(fd, got, PAGE_BYTES, (off_t)i * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(page, got, PAGE_BYTES))
			return -1;
	}
	rc = close(fd);
	fd = -1;
	if (rc || attr_write("reset", "1"))
		return -1;
	owned_dev = 0;
	printf("CHARON_RECOMP_INTERRUPT_PASS before=%llu partial=%llu final=%llu\n",
	       before.compressed, partial.compressed, final.compressed);
	return 0;
}


static int age_scan_smoke(dev_t expected)
{
	enum { SLOTS = 256, HALF = 128 };
	static unsigned char page[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char got[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	const char *cold = "type=idle algo=zstd-page charon_scan_start=0 charon_scan_slots=128 charon_idle_age_sec=1";
	const char *fresh = "type=idle algo=zstd-page charon_scan_start=128 charon_scan_slots=128 charon_idle_age_sec=1";
	struct zram_bytes before, first, warm, final;
	struct stat dev;
	char cap[24];
	int i, rc;

	if (swap_active ||
	    attr_read("charon_recompress_idle_age_max", cap, sizeof(cap)) ||
	    strcmp(cap, "86400\n") ||
	    attr_write("recomp_algorithm", "algo=zstd-page priority=1") ||
	    attr_write("disksize", "16777216"))
		return -1;
	owned_dev = 1;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &dev) || !S_ISBLK(dev.st_mode) || dev.st_rdev != expected)
		return -1;
	for (i = 0; i < HALF; i++) {
		recompress_page(page, i);
		if (pwrite(fd, page, PAGE_BYTES, (off_t)i * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	if (sleep(2))
		return -1;
	for (i = HALF; i < SLOTS; i++) {
		recompress_page(page, i);
		if (pwrite(fd, page, PAGE_BYTES, (off_t)i * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	if (mm_bytes(&before) ||
	    !attr_write("recompress", "type=idle charon_idle_age_sec=1") ||
	    !attr_write("recompress", "type=huge charon_scan_start=0 charon_scan_slots=128 charon_idle_age_sec=1") ||
	    !attr_write("recompress", "type=idle charon_scan_start=0 charon_scan_slots=128 charon_idle_age_sec=0") ||
	    !attr_write("recompress", "type=idle charon_scan_start=0 charon_scan_slots=128 charon_idle_age_sec=86401") ||
	    mm_bytes(&first) || first.compressed != before.compressed ||
	    attr_write("recompress", fresh) || mm_bytes(&warm) ||
	    warm.compressed != before.compressed ||
	    attr_write("recompress", cold) || mm_bytes(&first) ||
	    first.compressed >= before.compressed || sleep(2) ||
	    attr_write("recompress", fresh) || mm_bytes(&final) ||
	    final.compressed >= first.compressed || final.logical != before.logical)
		return -1;
	for (i = 0; i < SLOTS; i++) {
		recompress_page(page, i);
		if (pread(fd, got, PAGE_BYTES, (off_t)i * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(page, got, PAGE_BYTES))
			return -1;
	}
	rc = close(fd);
	fd = -1;
	if (rc || attr_write("reset", "1"))
		return -1;
	owned_dev = 0;
	printf("CHARON_RECOMP_AGE_PASS before=%llu fresh=%llu old=%llu final=%llu\n",
	       before.compressed, warm.compressed, first.compressed, final.compressed);
	return 0;
}


#define WB_DM_NAME "charon-guest-wb-test"
#define WB_DM_NODE "/dev/charon-guest-wb-crypt"
#define WB_RAM_NODE "/dev/ram0"

union dm_message {
	struct dm_ioctl io;
	unsigned char data[4096];
};

static void dm_message_init(union dm_message *m)
{
	memset(m, 0, sizeof(*m));
	m->io.version[0] = DM_VERSION_MAJOR;
	m->io.data_size = sizeof(*m);
	m->io.data_start = sizeof(m->io);
	strcpy(m->io.name, WB_DM_NAME);
}

static int wb_crypt_load(int ctl)
{
	union dm_message m;
	unsigned char key[64];
	char hex[2 * sizeof(key) + 1];
	struct dm_target_spec *spec;
	char *params;
	int n, rc;

	if (getrandom(key, sizeof(key), 0) != sizeof(key)) {
		explicit_bzero(key, sizeof(key));
		return -1;
	}
	for (size_t i = 0; i < sizeof(key); i++)
		snprintf(hex + 2 * i, 3, "%02x", (unsigned int)key[i]);
	dm_message_init(&m);
	m.io.target_count = 1;
	spec = (void *)(m.data + m.io.data_start);
	spec->length = 2048; /* only the first 1 MiB of disposable RAM */
	strcpy(spec->target_type, "crypt");
	params = (char *)(spec + 1);
	n = snprintf(params, 256, "aes-xts-plain64 %s 0 1:0 0", hex);
	explicit_bzero(hex, sizeof(hex));
	explicit_bzero(key, sizeof(key));
	if (n < 0 || n >= 256) {
		explicit_bzero(&m, sizeof(m));
		return -1;
	}
	spec->next = (sizeof(*spec) + (size_t)n + 1 + 7) & ~7U;
	rc = ioctl(ctl, DM_TABLE_LOAD, &m);
	explicit_bzero(&m, sizeof(m));
	return rc;
}

static int bd_numbers(unsigned long long *blocks, unsigned long long *reads,
		      unsigned long long *writes)
{
	char text[128], extra;

	if (attr_read("bd_stat", text, sizeof(text)))
		return -1;
	return sscanf(text, "%llu %llu %llu %c", blocks, reads, writes, &extra) == 3
		? 0 : -1;
}

static void pack_overflow_page(unsigned char *page, unsigned int slot)
{
	uint32_t x = UINT32_C(0x9e3779b9) ^ (slot + 1);

	/* Both pages compress, but the two payloads will not fit one block. */
	for (size_t i = 0; i < PAGE_BYTES; ++i) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		page[i] = i % 16 < 10 ? (unsigned char)(i / 128) : (unsigned char)x;
	}
}

/*
 * Use the real block-layer failure hook for one bio submitted by this task
 * to the freshly created scratch mapper. No underlying RAM node is armed.
 */
static int packed_bio_fault(dev_t mapper)
{
#define FAIL_DISK "/sys/kernel/debug/fail_make_request/"
	char dev_fault[128], remaining[16];
	int err, rejected, rc = -1;

	if (!isolated_guest() ||
	    snprintf(dev_fault, sizeof(dev_fault), "/sys/dev/block/%u:%u/make-it-fail",
		     major(mapper), minor(mapper)) >= (int)sizeof(dev_fault) ||
	    mount("none", "/sys/kernel/debug", "debugfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL))
		return -1;
	if (write_text(FAIL_DISK "probability", "0") ||
	    write_text(FAIL_DISK "verbose", "0") ||
	    write_text(FAIL_DISK "task-filter", "Y") ||
	    write_text(FAIL_DISK "interval", "1") ||
	    write_text(FAIL_DISK "space", "0") ||
	    write_text(FAIL_DISK "times", "1") ||
	    write_text("/proc/self/make-it-fail", "1") ||
	    write_text(dev_fault, "1") ||
	    write_text(FAIL_DISK "probability", "100"))
		goto out;

	rejected = attr_write("charon_pack_fixture", "1");
	err = errno;
	if (rejected == -1 && err == EIO &&
	    !read_text(FAIL_DISK "times", remaining, sizeof(remaining)) &&
	    !strcmp(remaining, "0\n"))
		rc = 0;
out:
	if (write_text(FAIL_DISK "probability", "0"))
		rc = -1;
	if (write_text(dev_fault, "0"))
		rc = -1;
	if (write_text("/proc/self/make-it-fail", "0"))
		rc = -1;
	if (umount("/sys/kernel/debug"))
		rc = -1;
	return rc;
#undef FAIL_DISK
}

enum { PACK_PEER_READS = 64 };

struct packed_peer_io {
	pthread_barrier_t start;
	unsigned int reads;
	int failed;
};

/* The peer stays packed throughout; only slot 1 is replaced by the writer. */
static void *packed_peer_reader(void *opaque)
{
	struct packed_peer_io *io = opaque;
	unsigned char wanted[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char actual[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	int started = pthread_barrier_wait(&io->start);

	if (started != 0 && started != PTHREAD_BARRIER_SERIAL_THREAD) {
		io->failed = 1;
		return NULL;
	}
	recompress_page(wanted, 6);
	for (unsigned int i = 0; i < PACK_PEER_READS; ++i) {
		if (pread(fd, actual, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(wanted, actual, PAGE_BYTES)) {
			io->failed = 1;
			break;
		}
		io->reads++;
	}
	return NULL;
}

static int packed_peer_overwrite(const unsigned char *replacement)
{
	struct packed_peer_io io = { 0 };
	pthread_t reader;
	int started, rc = -1;

	if (pthread_barrier_init(&io.start, NULL, 2))
		return -1;
	if (pthread_create(&reader, NULL, packed_peer_reader, &io))
		goto done;
	started = pthread_barrier_wait(&io.start);
	if (started == 0 || started == PTHREAD_BARRIER_SERIAL_THREAD)
		rc = pwrite(fd, replacement, PAGE_BYTES, PAGE_BYTES) == PAGE_BYTES ? 0 : -1;
	if (pthread_join(reader, NULL))
		abort(); /* Never let a worker outlive its stack-owned test state. */
	if (io.failed || io.reads != PACK_PEER_READS)
		rc = -1;
done:
	if (pthread_barrier_destroy(&io.start))
		rc = -1;
	return rc;
}

enum { PACK_COMPARE_SAMPLES = 128 };

static int packed_now_ns(uint64_t *ns)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return -1;
	*ns = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
	return 0;
}

static int cmp_ns(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

static uint64_t pack_percentile(const uint64_t *samples, unsigned int pct)
{
	return samples[(PACK_COMPARE_SAMPLES * pct + 99) / 100 - 1];
}

/* Same two compressible pages, same encrypted RAM path; ABBA blocks of four. */
static int packed_pair_comparison(dev_t expected, int aligned)
{
	unsigned char want[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char got[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	uint64_t program[2][PACK_COMPARE_SAMPLES], readback[2][PACK_COMPARE_SAMPLES];
	unsigned int seen[2] = { 0 };
	unsigned long long base_blocks, base_reads, base_writes, blocks, reads, writes;
	struct stat st;

	recompress_page(want[0], 2);
	recompress_page(want[1], 6);
	for (unsigned int i = 0; i < 2 * PACK_COMPARE_SAMPLES; ++i) {
		unsigned int packed = (i % 4 == 1 || i % 4 == 2);
		unsigned int sample = seen[packed]++;
		const unsigned long long entries = packed ? 1 : 2;
		const unsigned long long back_reads = aligned && packed ? 1 : 2;
		uint64_t start, stop;
		int closed;

		if (fd < 0 || bd_numbers(&base_blocks, &base_reads, &base_writes) || base_blocks)
			return -1;
		for (unsigned int slot = 0; slot < 2; ++slot)
			if (pwrite(fd, want[slot], PAGE_BYTES, (slot + 1) * PAGE_BYTES) != PAGE_BYTES)
				return -1;
		closed = close(fd);
		fd = -1;
		if (closed || packed_now_ns(&start))
			return -1;
		if (packed) {
			if (attr_write("charon_pack_fixture", "1"))
				return -1;
		} else if (attr_write("writeback", "page_index=1") ||
			   attr_write("writeback", "page_index=2")) {
			return -1;
		}
		if (packed_now_ns(&stop) || stop <= start ||
		    bd_numbers(&blocks, &reads, &writes) || blocks != entries ||
		    reads != base_reads || writes != base_writes + entries)
			return -1;
		program[packed][sample] = stop - start;
		fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
		if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected ||
		    packed_now_ns(&start))
			return -1;
		if (aligned) {
			if (pread(fd, got, sizeof(got), PAGE_BYTES) != sizeof(got))
				return -1;
		} else {
			for (unsigned int slot = 0; slot < 2; ++slot)
				if (pread(fd, got[slot], PAGE_BYTES, (slot + 1) * PAGE_BYTES) != PAGE_BYTES)
					return -1;
		}
		if (packed_now_ns(&stop) || stop <= start || memcmp(got, want, sizeof(want)) ||
		    bd_numbers(&blocks, &reads, &writes) || blocks != entries ||
		    reads != base_reads + back_reads || writes != base_writes + entries)
			return -1;
		readback[packed][sample] = stop - start;
		{
			uint64_t range[2] = { PAGE_BYTES, 2 * PAGE_BYTES };

			if (ioctl(fd, BLKDISCARD, range) || bd_numbers(&blocks, &reads, &writes) ||
			    blocks || reads != base_reads + back_reads || writes != base_writes + entries)
				return -1;
		}
	}
	for (unsigned int p = 0; p < 2; ++p) {
		if (seen[p] != PACK_COMPARE_SAMPLES)
			return -1;
		qsort(program[p], seen[p], sizeof(uint64_t), cmp_ns);
		qsort(readback[p], seen[p], sizeof(uint64_t), cmp_ns);
		printf("%s mode=%s pairs=%u writes_per_pair=%u reads_per_pair=%u "
		       "write_p50_ns=%" PRIu64 " write_p95_ns=%" PRIu64 " write_p99_ns=%" PRIu64 " "
		       "read_p50_ns=%" PRIu64 " read_p95_ns=%" PRIu64 " read_p99_ns=%" PRIu64 "\n",
		       aligned ? "CHARON_PACKED_ALIGNED_COMPARE_PASS" : "CHARON_PACKED_COMPARE_PASS",
		       p ? "packed" : "single", seen[p], p ? 1 : 2, aligned && p ? 1 : 2,
		       pack_percentile(program[p], 50), pack_percentile(program[p], 95),
		       pack_percentile(program[p], 99), pack_percentile(readback[p], 50),
		       pack_percentile(readback[p], 95), pack_percentile(readback[p], 99));
	}
	return 0;
}

struct packed_hotplug_io {
	atomic_uint completed;
	atomic_bool stop, failed;
};

static void *packed_hotplug_reader(void *opaque)
{
	struct packed_hotplug_io *io = opaque;
	unsigned char want[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char got[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));

	recompress_page(want[0], 2);
	recompress_page(want[1], 6);
	for (unsigned int i = 0; i < 4096 && !atomic_load(&io->stop); ++i) {
		if (pread(fd, got, sizeof(got), PAGE_BYTES) != sizeof(got) ||
		    memcmp(want, got, sizeof(want))) {
			atomic_store(&io->failed, 1);
			break;
		}
		atomic_fetch_add(&io->completed, 1);
	}
	return NULL;
}

static int await_packed_reads(struct packed_hotplug_io *io, unsigned int target)
{
	for (unsigned int i = 0; i < 3000 && !atomic_load(&io->failed); ++i) {
		if (atomic_load(&io->completed) >= target)
			return 0;
		usleep(1000);
	}
	return -1;
}

static int read_cpu1_online(char expected)
{
	char text[16];

	if (read_text("/sys/devices/system/cpu/cpu1/online", text, sizeof(text)) ||
	    text[0] != expected)
		return -1;
	return 0;
}

static int packed_pair_cpu_hotplug(void)
{
	const char *path = "/sys/devices/system/cpu/cpu1/online";
	struct packed_hotplug_io io = { 0 };
	unsigned long long blocks, reads, writes, before_reads, before_writes;
	unsigned int offline_start, online_start, offline_done = 0, online_done = 0;
	int rc = -1, touched = 0;
	pthread_t worker;

	if (!isolated_guest() || swap_active || fd < 0 || read_cpu1_online('1') ||
	    bd_numbers(&blocks, &before_reads, &before_writes) || blocks != 1 ||
	    pthread_create(&worker, NULL, packed_hotplug_reader, &io))
		return -1;

	if (await_packed_reads(&io, 4))
		goto done;
	touched = 1;
	if (write_text(path, "0") || read_cpu1_online('0'))
		goto done;
	offline_start = atomic_load(&io.completed);
	if (await_packed_reads(&io, offline_start + 4) || read_cpu1_online('0'))
		goto done;
	offline_done = atomic_load(&io.completed) - offline_start;
	if (write_text(path, "1") || read_cpu1_online('1'))
		goto done;
	touched = 0;
	online_start = atomic_load(&io.completed);
	if (await_packed_reads(&io, online_start + 4))
		goto done;
	online_done = atomic_load(&io.completed) - online_start;
	rc = 0;
done:
	atomic_store(&io.stop, 1);
	if (touched && (write_text(path, "1") || read_cpu1_online('1')))
		rc = -1;
	if (pthread_join(worker, NULL))
		abort(); /* Never allow stack-owned I/O state to outlive this test. */
	if (rc || read_cpu1_online('1') || atomic_load(&io.failed) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 ||
	    reads != before_reads + atomic_load(&io.completed) || writes != before_writes)
		return -1;
	printf("CHARON_PACKED_HOTPLUG_PASS offline_pairs=%u online_pairs=%u restored=1 exact_readback=1\n",
	       offline_done, online_done);
	return 0;
}

static int packed_aligned_batch_read(dev_t expected)
{
	unsigned char want[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char got[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned long long blocks, reads, writes, before_reads, before_writes;
	uint64_t range[2] = { PAGE_BYTES, 2 * PAGE_BYTES };
	struct stat st;
	int closed;

	if (fd < 0 || bd_numbers(&blocks, &before_reads, &before_writes) || blocks)
		return -1;
	for (unsigned int i = 0; i < 2; ++i) {
		recompress_page(want[i], i * 4 + 2);
		if (pwrite(fd, want[i], PAGE_BYTES, (i + 1) * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	closed = close(fd);
	fd = -1;
	if (closed || attr_write("charon_pack_fixture", "1"))
		return -1;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected ||
	    pread(fd, got, sizeof(got), PAGE_BYTES) != sizeof(got) ||
	    memcmp(got, want, sizeof(want)) || bd_numbers(&blocks, &reads, &writes) ||
	    blocks != 1 || reads != before_reads + 1 || writes != before_writes + 1)
		return -1;

	if (packed_pair_cpu_hotplug() || bd_numbers(&blocks, &before_reads, &writes) ||
	    blocks != 1 || writes != before_writes + 1)
		return -1;
	/* After replacement, an aligned read must fall back for mixed slots. */
	recompress_page(want[0], 17);
	if (pwrite(fd, want[0], PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    pread(fd, got, sizeof(got), PAGE_BYTES) != sizeof(got) ||
	    memcmp(got, want, sizeof(want)) || bd_numbers(&blocks, &reads, &writes) ||
	    blocks != 1 || reads != before_reads + 1 || writes != before_writes + 1 ||
	    ioctl(fd, BLKDISCARD, range) || bd_numbers(&blocks, &reads, &writes) || blocks)
		return -1;
	return 0;
}

static int failed_read_count(unsigned long long *count)
{
	char stat[128];

	if (attr_read("io_stat", stat, sizeof(stat)))
		return -1;
	return sscanf(stat, "%llu", count) == 1 ? 0 : -1;
}

/* Only the disposable mapper created by the isolated guest is writable here. */
static int packed_corruption_smoke(int mapper, dev_t mapper_id, dev_t expected)
{
	unsigned char saved[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char damaged[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char io[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned char sentinel[PAGE_BYTES];
	unsigned char pair[2][PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	unsigned long long blocks, reads, writes, before_fail, after_fail, before_reads;
	struct stat st;
	int closed, rejected = 0, batch_rejected = 0;
	uint64_t range[2] = { PAGE_BYTES, 2 * PAGE_BYTES };

	if (!isolated_guest() || swap_active || fd < 0 ||
	    fstat(mapper, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != mapper_id ||
	    failed_read_count(&before_fail))
		return -1;
	for (unsigned int slot = 1; slot <= 2; ++slot) {
		recompress_page(io, slot * 4 - 2);
		if (pwrite(fd, io, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES)
			return -1;
	}
	closed = close(fd);
	fd = -1;
	if (closed || attr_write("charon_pack_fixture", "1") ||
	    bd_numbers(&blocks, &before_reads, &writes) || blocks != 1 ||
	    pread(mapper, saved, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(saved, "ZWP1\2\0\0\0", 8))
		return -1;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected)
		return -1;
	memcpy(damaged, saved, sizeof(damaged));
	damaged[PAGE_BYTES - 1] ^= 1; /* Alter only the stored CRC, not compressed data. */
	memset(sentinel, 0x73, sizeof(sentinel));
	if (pwrite(mapper, damaged, PAGE_BYTES, PAGE_BYTES) == PAGE_BYTES &&
	    pread(mapper, io, PAGE_BYTES, PAGE_BYTES) == PAGE_BYTES &&
	    !memcmp(damaged, io, PAGE_BYTES)) {
		ssize_t result;
		int err;

		memset(pair, 0x73, sizeof(pair));
		result = pread(fd, pair, sizeof(pair), PAGE_BYTES);
		err = errno;
		if (result == -1 && (err == EILSEQ || err == EIO) &&
		    !memcmp(pair[0], sentinel, PAGE_BYTES) && !memcmp(pair[1], sentinel, PAGE_BYTES) &&
		    !bd_numbers(&blocks, &reads, &writes) && blocks == 1 &&
		    reads == before_reads + 1 && !failed_read_count(&after_fail) &&
		    after_fail == before_fail + 2)
			batch_rejected = 1;
		for (unsigned int slot = 1; slot <= 2; ++slot) {
			int err;

			memcpy(io, sentinel, PAGE_BYTES);
			ssize_t result = pread(fd, io, PAGE_BYTES, slot * PAGE_BYTES);
			err = errno;
			if (result == -1 && (err == EILSEQ || err == EIO) &&
			    !memcmp(io, sentinel, PAGE_BYTES))
				rejected++;
		}
	}
	/* Always put back the verified original frame before returning. */
	if (pwrite(mapper, saved, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    !batch_rejected || rejected != 2 ||
	    failed_read_count(&after_fail) || after_fail != before_fail + 4 ||
	    pread(fd, pair, sizeof(pair), PAGE_BYTES) != sizeof(pair) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 || reads != before_reads + 4)
		return -1;
	for (unsigned int slot = 1; slot <= 2; ++slot) {
		recompress_page(damaged, slot * 4 - 2);
		if (pread(fd, io, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(damaged, io, PAGE_BYTES) ||
		    memcmp(damaged, pair[slot - 1], PAGE_BYTES))
			return -1;
	}
	if (ioctl(fd, BLKDISCARD, range) || bd_numbers(&blocks, &reads, &writes) || blocks)
		return -1;
	return 0;
}

static int encrypted_writeback_smoke(dev_t expected)
{
	static unsigned char wanted[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char actual[PAGE_BYTES] __attribute__((aligned(PAGE_BYTES)));
	static unsigned char zero[PAGE_BYTES];
	union dm_message m;
	struct stat st;
	unsigned long long ram_size, blocks, reads, writes;
	int ctl = -1, raw = -1, mapped = -1, made_mapping = 0, made_node = 0, rc = -1, saved_errno = 0;
	const char *stage = "isolation";

	if (!isolated_guest() || swap_active || owned_dev || fd >= 0)
		return -1;
	stage = "ram-device";
	raw = open(WB_RAM_NODE, O_RDONLY | O_DIRECT | O_NOFOLLOW | O_CLOEXEC);
	if (raw < 0 || fstat(raw, &st) || !S_ISBLK(st.st_mode) ||
	    st.st_rdev != makedev(1, 0) || ioctl(raw, BLKGETSIZE64, &ram_size) ||
	    ram_size < 1024 * 1024)
		goto done;
	stage = "mapper-create";
	ctl = open("/dev/mapper/control", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (ctl < 0)
		goto done;
	dm_message_init(&m);
	if (ioctl(ctl, DM_DEV_CREATE, &m))
		goto done;
	made_mapping = 1;
	stage = "crypt-table";
	if (wb_crypt_load(ctl))
		goto done;
	stage = "crypt-resume";
	dm_message_init(&m);
	if (ioctl(ctl, DM_DEV_SUSPEND, &m) || !m.io.dev ||
	    !(m.io.flags & DM_ACTIVE_PRESENT_FLAG))
		goto done;
	stage = "crypt-node";
	if (mknod(WB_DM_NODE, S_IFBLK | 0600, (dev_t)m.io.dev))
		goto done;
	made_node = 1;
	stage = "zram-attach";
	if (!attr_write("charon_wb_compressed", "1") ||
	    attr_write("backing_dev", WB_DM_NODE))
		goto done;
	owned_dev = 1; /* reset detaches backing even when disksize setup fails */
	if (attr_write("charon_wb_compressed", "1") ||
	    attr_write("charon_sddc_shadow", "1") ||
	    attr_write("recomp_algorithm", "algo=zstd-page priority=1") ||
	    attr_write("disksize", "16777216"))
		goto done;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected)
		goto done;
	if (!attr_write("charon_wb_compressed", "0"))
		goto done;
	stage = "quota-refusal";
	/* Class 2 has repeated runs; class 3 drives the raw fallback. */
	recompress_page(wanted, 2);
	if (pwrite(fd, wanted, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    attr_write("writeback_limit", "0") || attr_write("writeback_limit_enable", "1"))
		goto done;
	if (!attr_write("writeback", "page_index=1") || errno != EIO ||
	    bd_numbers(&blocks, &reads, &writes) || blocks || reads || writes ||
	    pread(fd, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES))
		goto done;
	stage = "ciphertext-and-readback";
	if (attr_write("writeback_limit_enable", "0") ||
	    attr_write("writeback", "page_index=1") ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 || reads || writes != 1)
		goto done;
	/* 6.6 reserves backing page zero; this scratch device has one write. */
	if (pread(raw, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    !memcmp(actual, wanted, PAGE_BYTES) || !memcmp(actual, zero, PAGE_BYTES) ||
	    pread(fd, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 || reads != 1 || writes != 1)
		goto done;
	stage = "frame-device-open";
	mapped = open(WB_DM_NODE, O_RDWR | O_DIRECT | O_NOFOLLOW | O_CLOEXEC);
	if (mapped < 0)
		goto done;
	stage = "frame-device-read";
	if (pread(mapped, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES)
		goto done;
	stage = "frame-header";
	if (memcmp(actual, "ZWC1\1\0\0\0", 8) || actual[10] || actual[11])
		goto done;
	{
		size_t length = (size_t)actual[8] | (size_t)actual[9] << 8;

		if (!length || length > PAGE_BYTES - 16)
			goto done;
		stage = "frame-padding";
		for (size_t off = 16 + length; off < PAGE_BYTES; off++)
			if (actual[off])
				goto done;
	}
	/* Keep one framed slot live while an incompressible neighbor uses raw storage. */
	stage = "mixed-raw-write";
	recompress_page(wanted, 3);
	if (pwrite(fd, wanted, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    attr_write("writeback", "page_index=2") ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 2 || reads != 1 || writes != 2)
		goto done;
	stage = "mixed-raw-read";
	if (pread(mapped, actual, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES) ||
	    pread(raw, actual, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    !memcmp(actual, wanted, PAGE_BYTES) || !memcmp(actual, zero, PAGE_BYTES) ||
	    pread(fd, actual, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 2 || reads != 2 || writes != 2)
		goto done;
	stage = "mixed-frame-read";
	recompress_page(wanted, 2);
	if (pread(fd, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 2 || reads != 3 || writes != 2)
		goto done;
	stage = "second-codec-recompress";
	recompress_page(wanted, 6);
	if (pwrite(fd, wanted, PAGE_BYTES, 3 * PAGE_BYTES) != PAGE_BYTES ||
	    attr_write("idle", "all") ||
	    attr_write("recompress",
		       "type=idle algo=zstd-page charon_scan_start=3 charon_scan_slots=1"))
		goto done;
	stage = "second-codec-write";
	if (attr_write("writeback", "page_index=3") ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 3 || reads != 3 || writes != 3)
		goto done;
	stage = "second-codec-header";
	if (pread(mapped, actual, PAGE_BYTES, 3 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, "ZWC1\3\0\0\0", 8) || actual[10] != 1 || actual[11])
		goto done;
	stage = "second-codec-readback";
	if (pread(fd, actual, PAGE_BYTES, 3 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 3 || reads != 4 || writes != 3)
		goto done;
	stage = "overwrite-releases-framed-backing";
	recompress_page(wanted, 17);
	if (pwrite(fd, wanted, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 2 ||
	    pread(fd, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES))
		goto done;
	stage = "overwrite-releases-raw-backing";
	recompress_page(wanted, 18);
	if (pwrite(fd, wanted, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 ||
	    pread(fd, actual, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES))
		goto done;
	stage = "overwrite-releases-second-codec";
	recompress_page(wanted, 19);
	if (pwrite(fd, wanted, PAGE_BYTES, 3 * PAGE_BYTES) != PAGE_BYTES ||
	    bd_numbers(&blocks, &reads, &writes) || blocks ||
	    pread(fd, actual, PAGE_BYTES, 3 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES))
		goto done;

	stage = "packed-fill";
	{
		uint64_t range[2] = { 0, 16777216 };

		if (ioctl(fd, BLKDISCARD, range))
			goto done;
	}
	stage = "packed-overflow-fill";
	for (unsigned int slot = 1; slot <= 2; ++slot) {
		pack_overflow_page(wanted, slot);
		if (pwrite(fd, wanted, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES)
			goto done;
	}
	stage = "packed-overflow-close";
	{
		int closed = close(fd);

		fd = -1;
		if (closed)
			goto done;
	}
	stage = "packed-overflow-refusal";
	if (!attr_write("charon_pack_fixture", "1") || errno != ENOSPC ||
	    bd_numbers(&blocks, &reads, &writes) || blocks || reads != 4 || writes != 3)
		goto done;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected)
		goto done;
	stage = "packed-overflow-preserved";
	for (unsigned int slot = 1; slot <= 2; ++slot) {
		pack_overflow_page(wanted, slot);
		if (pread(fd, actual, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(actual, wanted, PAGE_BYTES))
			goto done;
		recompress_page(wanted, 4 * slot - 2);
		if (pwrite(fd, wanted, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES)
			goto done;
	}
	stage = "packed-open-refusal";
	if (!attr_write("charon_pack_fixture", "1") || errno != EBUSY ||
	    bd_numbers(&blocks, &reads, &writes) || blocks || reads != 4 || writes != 3)
		goto done;
	{
		int closed = close(fd);

		fd = -1;
		if (closed)
			goto done;
	}
	stage = "packed-real-bio-error";
	if (packed_bio_fault((dev_t)m.io.dev) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks || reads != 4 || writes != 3)
		goto done;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected)
		goto done;
	stage = "packed-real-bio-error-preserved";
	for (unsigned int slot = 1; slot <= 2; ++slot) {
		recompress_page(wanted, 4 * slot - 2);
		if (pread(fd, actual, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(actual, wanted, PAGE_BYTES))
			goto done;
	}
	{
		int closed = close(fd);

		fd = -1;
		if (closed)
			goto done;
	}
	stage = "packed-write";
	if (attr_write("charon_pack_fixture", "1") ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 || reads != 4 || writes != 4)
		goto done;
	stage = "packed-encryption";
	if (pread(mapped, wanted, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(wanted, "ZWP1\2\0\0\0", 8) ||
	    pread(raw, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    !memcmp(actual, wanted, PAGE_BYTES) || !memcmp(actual, zero, PAGE_BYTES))
		goto done;
	fd = open(node, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
	if (fd < 0 || fstat(fd, &st) || !S_ISBLK(st.st_mode) || st.st_rdev != expected)
		goto done;
	stage = "packed-exact-native-reads";
	for (unsigned int slot = 1; slot <= 2; ++slot) {
		recompress_page(wanted, 4 * slot - 2);
		if (pread(fd, actual, PAGE_BYTES, slot * PAGE_BYTES) != PAGE_BYTES ||
		    memcmp(actual, wanted, PAGE_BYTES))
			goto done;
	}
	stage = "packed-concurrent-peer-partial-release";
	recompress_page(wanted, 17);
	if (packed_peer_overwrite(wanted) ||
	    bd_numbers(&blocks, &reads, &writes) || blocks != 1 ||
	    reads != 6 + PACK_PEER_READS || writes != 4 ||
	    pread(fd, actual, PAGE_BYTES, PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES))
		goto done;
	recompress_page(wanted, 6);
	if (pread(fd, actual, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    memcmp(actual, wanted, PAGE_BYTES))
		goto done;
	stage = "packed-final-release";
	recompress_page(wanted, 18);
	if (pwrite(fd, wanted, PAGE_BYTES, 2 * PAGE_BYTES) != PAGE_BYTES ||
	    bd_numbers(&blocks, &reads, &writes) || blocks ||
	    reads != 7 + PACK_PEER_READS || writes != 4)
		goto done;
	stage = "packed-matched-comparison";
	if (packed_pair_comparison(expected, 0))
		goto done;
	stage = "packed-aligned-comparison";
	if (packed_pair_comparison(expected, 1))
		goto done;
	stage = "packed-aligned-batch-read";
	if (packed_aligned_batch_read(expected))
		goto done;
	stage = "packed-corruption";
	if (packed_corruption_smoke(mapped, (dev_t)m.io.dev, expected))
		goto done;
	rc = 0;
done:
	saved_errno = errno;
	if (fd >= 0) {
		if (close(fd))
			rc = -1;
		fd = -1;
	}
	if (owned_dev) {
		if (attr_write("reset", "1"))
			rc = -1;
		else
			owned_dev = 0;
	}
	if (mapped >= 0 && close(mapped))
		rc = -1;
	if (made_mapping) {
		dm_message_init(&m);
		if (ioctl(ctl, DM_DEV_REMOVE, &m))
			rc = -1;
	}
	if (made_node && unlink(WB_DM_NODE))
		rc = -1;
	if (ctl >= 0 && close(ctl))
		rc = -1;
	if (raw >= 0 && close(raw))
		rc = -1;
	if (rc) {
		fprintf(stderr, "CHARON_ENCRYPTED_WRITEBACK_FAIL stage=%s errno=%d\n",
			stage, saved_errno);
		return -1;
	}
	puts("CHARON_ENCRYPTED_WRITEBACK_PASS blocks=1 reads=1 writes=1");
	puts("CHARON_COMPRESSED_WRITEBACK_PASS frame=ZWC1");
	puts("CHARON_MIXED_WRITEBACK_PASS framed=1 raw=1 reads=3 writes=2");
	puts("CHARON_SECOND_CODEC_WRITEBACK_PASS priority=1 reads=4 writes=3");
	puts("CHARON_PACKED_WRITEBACK_PASS slots=2 physical_writes=1 exact_readback=1 final_release=1");
	puts("CHARON_PACKED_OVERFLOW_PASS resident_slots=2 extra_writes=0 exact_readback=1");
	puts("CHARON_PACKED_BIO_ERROR_PASS consumed=1 reserved_blocks=0 exact_readback=1 retry=1");
	printf("CHARON_PACKED_PEER_PASS exact_reads=%u physical_writes=1 retained_and_freed=1\n",
	       (unsigned int)PACK_PEER_READS);
	puts("CHARON_PACKED_CORRUPTION_PASS rejected_reads=2 healthy_reads=2 final_release=1");
	puts("CHARON_PACKED_BATCH_READ_PASS pages=2 backing_reads=1 exact_readback=1 final_release=1");
	puts("CHARON_PACKED_BATCH_CONTROLS_PASS mixed_fallback=1 corrupted_batch=1 recovered_batch=1");
	return 0;
}

static int close_device(void)
{
	char num[24];
	int ret = 0;

	if (fd >= 0) {
		ret |= close(fd);
		fd = -1;
	}
	if (swap_active) {
		if (swapoff(node))
			return -1; /* Never reset/remove an active swap device. */
		swap_active = 0;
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


struct meta_bytes {
	unsigned long long slots, entry, stamp, payload, backing, pool;
	unsigned long long slab, queue, scratch;
};

static int read_meta(struct meta_bytes *m)
{
	char buf[384], extra;

	if (attr_read("charon_meta_stat", buf, sizeof(buf)))
		return -1;
	return sscanf(buf, "slots=%llu entry_bytes=%llu timestamp_bytes_per_slot=%llu "
		      "table_payload_bytes=%llu table_backing_bytes=%llu pool_backing_bytes=%llu "
		      "shadow_slab_bytes=%llu shadow_queue_payload_bytes=%llu shadow_scratch_bytes=%llu %c",
		      &m->slots, &m->entry, &m->stamp, &m->payload, &m->backing,
		      &m->pool, &m->slab, &m->queue, &m->scratch, &extra) == 9 ? 0 : -1;
}

static int empty_meta(void)
{
	struct meta_bytes m;

	if (read_meta(&m) || m.slots || m.payload || m.backing || m.pool ||
	    m.slab || m.queue || m.scratch || m.stamp != 8 || m.entry != 24)
		return -1;
	return 0;
}

static int measured_meta(int filled)
{
	struct meta_bytes m;
	struct zram_bytes basic;

	if (read_meta(&m) || mm_bytes(&basic) || m.slots != DEVICE_BYTES / PAGE_BYTES ||
	    m.entry != 24 || m.stamp != 8 || m.payload != m.slots * m.entry ||
	    m.backing != (m.payload + PAGE_BYTES - 1) / PAGE_BYTES * PAGE_BYTES ||
	    m.pool != basic.pool || !!m.pool != !!filled ||
	    !m.slab || !m.queue || m.queue > m.slab || m.scratch != PAGE_BYTES)
		return -1;
	if (filled)
		printf("CHARON_META_ACCOUNT_PASS table=%llu pool=%llu stamp=%llu slab=%llu queue_subset=%llu scratch=%llu\n",
		       m.backing, m.pool, m.stamp * m.slots, m.slab, m.queue, m.scratch);
	return 0;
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

	if (empty_meta() || attr_write("charon_sddc_shadow", "1") ||
	    attr_write("disksize", "16777216"))
		return -1;
	owned_dev = 1;
	if (measured_meta(0) || attr_write("charon_sddc_shadow", "0") == 0)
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

	if (measured_meta(1))
		return -1;
	if (swap_smoke(NULL)) {
		fputs("CHARON_SDDC_SWAP_FAIL\n", stderr);
		return -1;
	}
	if (!attr_read("charon_swap_owner_stat", buf, sizeof(buf)) &&
	    owned_swap_smoke(makedev(maj, min))) {
		fputs("CHARON_SDDC_OWNER_FAIL\n", stderr);
		return -1;
	}
	if (attr_write("reset", "1"))
		return -1;
	owned_dev = 0;
	if (empty_meta() || attr_read("initstate", buf, sizeof(buf)) || strcmp(buf, "0\n") ||
	    attr_read("charon_sddc_shadow", buf, sizeof(buf)) || strcmp(buf, "0\n") ||
	    attr_read("charon_sddc_shadow_stat", buf, sizeof(buf)) ||
	    strcmp(buf, "accepted=0 completed=0 stale=0 failed=0 full=0\n"))
		return -1;
	if (recompress_matrix(makedev(maj, min)) || bounded_scan_smoke(makedev(maj, min)) ||
	    interrupt_scan_smoke(makedev(maj, min)) ||
	    age_scan_smoke(makedev(maj, min)) ||
	    encrypted_writeback_smoke(makedev(maj, min))) {
		fputs("CHARON_NATIVE_RECOMP_FAIL\n", stderr);
		return -1;
	}
	puts("CHARON_NATIVE_RECOMP_PASS");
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
