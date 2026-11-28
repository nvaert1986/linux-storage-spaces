/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * sspaces_env.h - what the shared core needs, in the kernel and in
 * userspace: fixed-size types, memory, strings and errno values.
 */
#ifndef SSPACES_ENV_H
#define SSPACES_ENV_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

/*
 * charged to the memory cgroup of the process that loads the table: the
 * buffers follow the table's values, up to about 3 GiB per space (review
 * S7), so a limit on the loader stops them, not the whole system
 */
#define ssc_calloc(n, size)	kvcalloc(n, size, GFP_KERNEL_ACCOUNT)
#define ssc_kfree(p)		kvfree(p)

#else /* userspace */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SSPACES_INT_H	/* the library defines them too */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

#define ssc_calloc(n, size)	calloc(n, size)
#define ssc_kfree(p)		free(p)
#ifndef BIT
#define BIT(n)			(1UL << (n))
#endif

static inline unsigned int hweight8(u8 v)
{
	return (unsigned int)__builtin_popcount(v);
}
#endif

#endif /* SSPACES_ENV_H */
