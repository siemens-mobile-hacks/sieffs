// SPDX-License-Identifier: MIT
// Count guest data loads in the memory-mapped FFS_0 window, excluding instruction fetches.
#include <qemu-plugin.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
static uint64_t lo, hi, *bytes;

static void load(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t addr, void *arg) {
	/* Both phones also map the A0000000 flash at B0000000. */
	addr &= ~UINT64_C(0x10000000);
	if (addr >= lo && addr < hi)
		*bytes += UINT64_C(1) << qemu_plugin_mem_size_shift(info);
}

static void translate(struct qemu_plugin_tb *tb, void *arg) {
	for (size_t i = 0; i < qemu_plugin_tb_n_insns(tb); i++)
		qemu_plugin_register_vcpu_mem_cb(qemu_plugin_tb_get_insn(tb, i), load,
			QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_R, NULL);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                          int argc, char **argv) {
	if (argc != 3 || strncmp(argv[0], "lo=", 3) || strncmp(argv[1], "hi=", 3) || strncmp(argv[2], "out=", 4))
		return -1;
	lo = strtoull(argv[0] + 3, NULL, 0);
	hi = strtoull(argv[1] + 3, NULL, 0);
	int fd = open(argv[2] + 4, O_RDWR);
	if (fd < 0)
		return -1;
	bytes = mmap(NULL, sizeof(*bytes), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (bytes == MAP_FAILED)
		return -1;
	qemu_plugin_register_vcpu_tb_trans_cb(id, translate, NULL);
	return 0;
}
