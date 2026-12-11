/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "bb.h"

const char *bb_test = "?";
uint64_t bb_cur_seed;
long bb_checks, bb_fails;
int bb_quiet;
int bb_mute; /* failures counted, not printed */
long bb_test_fails;

void rng_seed(rng_t *r, uint64_t seed) {
	r->s = seed * 0x9E3779B97F4A7C15ull + 0x1234567ull;
	if (!r->s)
		r->s = 1;
	for (int i = 0; i < 4; i++)
		rng_next(r);
}

uint64_t rng_next(rng_t *r) {
	uint64_t x = r->s;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	r->s = x;
	return x * 0x2545F4914F6CDD1Dull;
}

uint32_t rng_below(rng_t *r, uint32_t n) {
	return n ? (uint32_t)((rng_next(r) >> 32) % n) : 0;
}

uint32_t rng_range(rng_t *r, uint32_t lo, uint32_t hi) {
	return lo + rng_below(r, hi - lo + 1);
}

int rng_chance(rng_t *r, uint32_t percent) {
	return rng_below(r, 100) < percent;
}

int bb_env_int(const char *name, int dflt) {
	const char *v = getenv(name);
	return v && *v ? atoi(v) : dflt;
}

uint32_t bb_scale(void) {
	int s = bb_env_int("BB_SCALE", 1);
	return s < 1 ? 1 : (uint32_t)s;
}

uint32_t bb_iters(uint32_t base) {
	return base * bb_scale();
}

int bb_seed_fixed(void) {
	const char *v = getenv("BB_SEED");
	return v && *v;
}

uint64_t bb_seed(uint64_t dflt) {
	const char *v = getenv("BB_SEED");
	return v && *v ? strtoull(v, NULL, 0) : dflt;
}

void bb_fail(const char *file, int line, const char *fmt, ...) {
	va_list ap;
	static long printed;
	static const char *printed_for;
	bb_fails++;
	bb_test_fails++;
	if (printed_for != bb_test)
		printed = 0, printed_for = bb_test;
	if (!bb_env_int("BB_ALL_FAILS", 0) && (bb_mute || ++printed > 20))
		return;
	fprintf(stderr, "FAIL [%s seed=%llu] %s:%d: ", bb_test, (unsigned long long)bb_cur_seed, file, line);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	if (printed == 20)
		fprintf(stderr, "  (further failures of %s not printed)\n", bb_test);
}

void bb_note(const char *fmt, ...) {
	va_list ap;
	if (bb_quiet)
		return;
	fprintf(stdout, "  [%s] ", bb_test);
	va_start(ap, fmt);
	vfprintf(stdout, fmt, ap);
	va_end(ap);
	fputc('\n', stdout);
	fflush(stdout);
}

const char *bb_err(int code) {
	static char buf[32];
	switch (code) {
	case SIEFFS_OK: return "OK";
	case SIEFFS_ERR_IO: return "IO";
	case SIEFFS_ERR_INVAL: return "INVAL";
	case SIEFFS_ERR_NOENT: return "NOENT";
	case SIEFFS_ERR_EXIST: return "EXIST";
	case SIEFFS_ERR_NOTDIR: return "NOTDIR";
	case SIEFFS_ERR_ISDIR: return "ISDIR";
	case SIEFFS_ERR_NOTEMPTY: return "NOTEMPTY";
	case SIEFFS_ERR_NOSPC: return "NOSPC";
	case SIEFFS_ERR_ROFS: return "ROFS";
	case SIEFFS_ERR_NAMETOOLONG: return "NAMETOOLONG";
	case SIEFFS_ERR_TOOBIG: return "TOOBIG";
	case SIEFFS_ERR_OVERFLOW: return "OVERFLOW";
	case SIEFFS_ERR_RANGE: return "RANGE";
	case SIEFFS_ERR_BUSY: return "BUSY";
	}
	snprintf(buf, sizeof(buf), "%d", code);
	return buf;
}

int utf8_to_utf16(const char *s, uint16_t *out, int max) {
	const uint8_t *p = (const uint8_t *)s;
	int n = 0;
	while (*p) {
		uint32_t c;
		if (*p < 0x80) {
			c = *p++;
		} else if ((*p & 0xE0) == 0xC0) {
			c = (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F);
			p += 2;
		} else if ((*p & 0xF0) == 0xE0) {
			c = (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
			p += 3;
		} else {
			c = (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12 | (uint32_t)(p[2] & 0x3F) << 6 | (p[3] & 0x3F);
			p += 4;
		}
		if (c >= 0x10000) {
			if (n + 2 > max)
				return -1;
			c -= 0x10000;
			out[n++] = (uint16_t)(0xD800 | c >> 10);
			out[n++] = (uint16_t)(0xDC00 | (c & 0x3FF));
		} else {
			if (n + 1 > max)
				return -1;
			out[n++] = (uint16_t)c;
		}
	}
	return n;
}

int utf16_to_utf8(const uint16_t *u, int n, char *out, int max) {
	int o = 0;
	for (int i = 0; i < n; i++) {
		uint32_t c = u[i];
		if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) {
			c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00);
			i++;
		}
		if (o + 5 > max)
			return -1;
		if (c < 0x80) {
			out[o++] = (char)c;
		} else if (c < 0x800) {
			out[o++] = (char)(0xC0 | c >> 6);
			out[o++] = (char)(0x80 | (c & 0x3F));
		} else if (c < 0x10000) {
			out[o++] = (char)(0xE0 | c >> 12);
			out[o++] = (char)(0x80 | (c >> 6 & 0x3F));
			out[o++] = (char)(0x80 | (c & 0x3F));
		} else {
			out[o++] = (char)(0xF0 | c >> 18);
			out[o++] = (char)(0x80 | (c >> 12 & 0x3F));
			out[o++] = (char)(0x80 | (c >> 6 & 0x3F));
			out[o++] = (char)(0x80 | (c & 0x3F));
		}
	}
	out[o] = 0;
	return o;
}

void bb_isolated(const char *what, void (*fn)(void *), void *arg) {
	int pipefd[2];
	fflush(stdout);
	fflush(stderr);
	if (pipe(pipefd)) {
		fn(arg);
		return;
	}
	pid_t pid = fork();
	if (pid == 0) {
		close(pipefd[0]);
		long f0 = bb_test_fails, c0 = bb_checks;
		fn(arg);
		long d[2] = {bb_test_fails - f0, bb_checks - c0};
		if (write(pipefd[1], d, sizeof(d)) != sizeof(d))
			_exit(3);
		fflush(stdout);
		fflush(stderr);
		_exit(0);
	}
	close(pipefd[1]);
	long d[2] = {0, 0};
	ssize_t got = pid > 0 ? read(pipefd[0], d, sizeof(d)) : -1;
	close(pipefd[0]);
	int status = 0;
	if (pid > 0)
		waitpid(pid, &status, 0);
	if (got == (ssize_t)sizeof(d)) {
		bb_fails += d[0];
		bb_test_fails += d[0];
		bb_checks += d[1];
	}
	if (pid < 0 || got != (ssize_t)sizeof(d) || !WIFEXITED(status) || WEXITSTATUS(status))
		bb_fail(__FILE__, __LINE__, "%s: crashed (%s %d)", what, WIFSIGNALED(status) ? "signal" : "exit status",
		        WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
}
