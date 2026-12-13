/* SPDX-License-Identifier: MIT */
#ifndef SIEFFS_TEST_PHONES_H
#define SIEFFS_TEST_PHONES_H

#include "sieffs.h"

struct phone_volume {
	const char *phone, *name;
	sieffs_layout_t layout;
	uint32_t block_size, count, chunk, first;
};

static const struct phone_volume phones[] = {
#include "phone_profiles.h"
};
#define PHONE_VOLUMES (sizeof(phones) / sizeof(*phones))

#endif
