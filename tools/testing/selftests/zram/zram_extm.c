// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/loop.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "../kselftest.h"

#define CONTROL "/sys/class/zram-control/"
#define PAGE_BYTES 4096
#define PAGES 16

static int disk_id = -1, disk_fd = -1, attr_fd = -1, loop_fd = -1;
static _Alignas(PAGE_BYTES) unsigned char input[PAGES][PAGE_BYTES];
static _Alignas(PAGE_BYTES) unsigned char output[sizeof(input)];

static int store(int dir, const char *name, const char *value)
{
	int fd = openat(dir, name, O_WRONLY);
	ssize_t ret;

	if (fd < 0)
		return -errno;
	ret = write(fd, value, strlen(value));
	ret = ret < 0 ? -errno : ((size_t)ret == strlen(value) ? 0 : -EIO);
	close(fd);
	return ret;
}

static void set(const char *name, const char *value)
{
	int ret = store(attr_fd, name, value);

	if (ret)
		ksft_exit_fail_msg("%s = %s - %s\n", name, value, strerror(-ret));
}

static void cleanup(void)
{
	char id[16];

	if (disk_fd >= 0)
		close(disk_fd);
	if (attr_fd >= 0)
		close(attr_fd);
	if (disk_id >= 0) {
		snprintf(id, sizeof(id), "%d", disk_id);
		if (store(AT_FDCWD, CONTROL "hot_remove", id))
			ksft_print_msg("Failed to remove test device zram%s\n", id);
	}
	if (loop_fd >= 0)
		close(loop_fd);
}

static unsigned long counter(const char *name, int field)
{
	char buf[256], *pos = buf, *end;
	unsigned long value;
	int n, fd = openat(attr_fd, name, O_RDONLY);

	if (fd < 0)
		ksft_exit_fail_msg("open %s - %m\n", name);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		ksft_exit_fail_msg("read %s\n", name);
	buf[n] = 0;
	do {
		value = strtoul(pos, &end, 10);
		if (end == pos)
			ksft_exit_fail_msg("Invalid %s\n", name);
		pos = end;
	} while (--field);
	return value;
}

static void prepare_loop(void)
{
	struct loop_config cfg = { .info.lo_flags = LO_FLAGS_AUTOCLEAR };
	int id, fd, control;
	char path[64];

	control = open("/dev/loop-control", O_RDWR);
	if (control < 0)
		ksft_exit_skip("No loop control device\n");
	id = ioctl(control, LOOP_CTL_GET_FREE);
	close(control);
	if (id < 0)
		ksft_exit_skip("No free loop device\n");
	snprintf(path, sizeof(path), "/dev/loop%d", id);
	loop_fd = open(path, O_RDWR);
	fd = memfd_create("zram-writeback", MFD_CLOEXEC);
	if (loop_fd < 0 || fd < 0 || ftruncate(fd, 1024 * 1024))
		ksft_exit_skip("Cannot create private backing store - %m\n");
	cfg.fd = fd;
	if (ioctl(loop_fd, LOOP_CONFIGURE, &cfg))
		ksft_exit_skip("Cannot bind private loop device - %m\n");
	close(fd);
	set("backing_dev", path);
}

static void setup(void)
{
	char path[64];
	struct stat st;
	unsigned int major_id, minor_id;
	FILE *file;

	atexit(cleanup);
	if (getpagesize() != PAGE_BYTES)
		ksft_exit_skip("Requires 4 KiB pages\n");
	file = fopen(CONTROL "hot_add", "r");
	if (!file || fscanf(file, "%d", &disk_id) != 1 || disk_id < 0)
		ksft_exit_skip("Cannot allocate test zram device\n");
	fclose(file);
	snprintf(path, sizeof(path), "/sys/block/zram%d", disk_id);
	attr_fd = open(path, O_DIRECTORY | O_RDONLY);
	if (attr_fd < 0 || faccessat(attr_fd, "new_stat", R_OK, 0) ||
	    faccessat(attr_fd, "compressed_writeback", W_OK, 0))
		ksft_exit_skip("Requires ExtM and compressed writeback\n");

	if (counter("initstate", 1))
		ksft_exit_fail_msg("Test device is already configured\n");
	prepare_loop();
	set("comp_algorithm", "lz4");
	set("recomp_algorithm", "algo=zstd priority=1");
	set("compressed_writeback", "1");
	set("low_compress_ratio", "100");
	set("disksize", "1M");
	snprintf(path, sizeof(path), "/sys/block/zram%d/dev", disk_id);
	file = fopen(path, "r");
	if (!file || fscanf(file, "%u:%u", &major_id, &minor_id) != 2)
		ksft_exit_fail_msg("Cannot identify new disk\n");
	fclose(file);
	snprintf(path, sizeof(path), "/dev/zram%d", disk_id);
	disk_fd = open(path, O_RDWR | O_EXCL | O_DIRECT);
	if (disk_fd < 0 || fstat(disk_fd, &st) || !S_ISBLK(st.st_mode) ||
	    st.st_rdev != makedev(major_id, minor_id))
		ksft_exit_fail_msg("Cannot open private disk - %m\n");
}

static void check_data(void)
{
	if (pread(disk_fd, output, sizeof(output), 0) != sizeof(output) ||
	    memcmp(input, output, sizeof(input)))
		ksft_exit_fail_msg("Readback differs from source\n");
}

int main(void)
{
	unsigned long compressed;
	unsigned int i, j;
	int ret;

	ksft_print_header();
	setup();
	ksft_set_plan(4);
	for (i = 0; i < PAGES; i++)
		for (j = 0; j < PAGE_BYTES; j++)
			input[i][j] = (i + j) % (17 + i);
	if (pwrite(disk_fd, input, sizeof(input), 0) != sizeof(input))
		ksft_exit_fail_msg("Populating test disk - %m\n");

	set("idle", "all");
	set("idle", "all");
	if (counter("idle_stat", 2) != PAGES || counter("new_stat", 1))
		ksft_exit_fail_msg("Incorrect idle generation\n");
	set("new", "all");
	ksft_test_result(counter("new_stat", 1) == PAGES, "ExtM idle and new\n");

	compressed = counter("mm_stat", 2);
	set("recompress", "priority=1 max_pages=0");
	if (counter("mm_stat", 2) != compressed)
		ksft_exit_fail_msg("Zero budget changed storage\n");
	set("recompress", "priority=1");
	check_data();
	ksft_test_result(counter("mm_stat", 2) <= compressed &&
			 store(attr_fd, "recompress", "priority=0") == -EINVAL,
			 "Recompression and parameter checks\n");

	set("writeback_batch_size", "3");
	set("writeback_limit_enable", "1");
	set("writeback_limit", "4");
	set("idle", "all");
	set("writeback", "idle 4 1");
	ret = store(attr_fd, "writeback", "idle");
	if (ret != -EIO || counter("wb_pages_max", 1) != 4)
		ksft_exit_fail_msg("Writeback at quota returned %d, peak %lu, stored %lu, limit %lu\n",
				   ret, counter("wb_pages_max", 1), counter("bd_stat", 1),
				   counter("writeback_limit", 1));
	check_data();
	ksft_test_result(!counter("writeback_limit", 1) &&
			 counter("bd_stat", 1) == 4 && counter("bd_stat", 2) == 4 &&
			 counter("bd_stat", 3) == 4, "Compressed writeback and budget\n");

	if (pwrite(disk_fd, input, sizeof(input), 0) != sizeof(input))
		ksft_exit_fail_msg("Overwrite failed - %m\n");
	check_data();
	ksft_test_result(!counter("bd_stat", 1), "Release backing blocks on overwrite\n");
	ksft_exit(!ksft_cnt.ksft_fail);
}
