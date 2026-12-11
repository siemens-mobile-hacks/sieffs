/* SPDX-License-Identifier: MIT */
/* T1, T2, T3 and T14.4: the random op driver in its three modes. */
#include "rops.h"
#include "tests.h"

static void run_group(const char *what, uint64_t base, uint32_t seeds, int nops, int mode, int profile_mix) {
	rstats_t st = {0};
	int failures = 0, max_fail = bb_env_int("BB_MAX_SEED_FAILS", 2);
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t i = 0; i < seeds && failures < max_fail; i++) {
			uint64_t seed = bb_seed_fixed() ? bb_seed(0) : base + i;
			int profile = profile_mix < 0 ? (int)(seed % 5 == 4 ? PROF_FILL : PROF_DEFAULT) : profile_mix;
			rcfg_t c = rops_config(seed, layout, mode, profile);
			bb_cur_seed = seed;
			failures += rops_seed(&c, nops, &st);
			if (bb_seed_fixed())
				break;
		}
	}
	bb_note("%s: %ld ops (%ld skipped), %ld NOSPC, %ld remounts, %ld sweeps with %ld cuts, %ld faults (%ld calls returned an error), %ld reads "
	        "a write-only handle answered with data, %ld closes or flushes refused with NOSPC, %ld refused writes left the position where it was",
	        what, st.ops, st.skipped, st.nospc, st.remounts, st.sweeps, st.cuts, st.faults, st.fault_errors, st.wronly_reads, st.nospc_leaks,
	        st.nospc_stay);
}

void t1_random(void) {
	run_group("T1", 1000, bb_iters(30), 300, RM_PLAIN, -1);
}

void t2_cuts(void) {
	run_group("T2", 2000, bb_iters(8), 150, RM_CUTS, -1);
}

void t3_faults(void) {
	run_group("T3", 3000, bb_iters(12), 200, RM_FAULTS, -1);
}

void t14_random(void) {
	run_group("T14.4", 4000, bb_iters(15), 300, RM_PLAIN, PROF_MULTI);
}
