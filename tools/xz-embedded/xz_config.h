/* SPDX-License-Identifier: 0BSD */

/*
 * Freestanding bare-metal configuration for XZ Embedded in the Apple A5
 * direct kloader stub (0x9f000000 -> 0x80000000).
 */

#ifndef XZ_CONFIG_H
#define XZ_CONFIG_H

#define XZ_DEC_ARM
#define XZ_DEC_SINGLE

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "xz.h"

void *a5_xz_alloc(size_t size);
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);

#define kmalloc_obj(x)		a5_xz_alloc(sizeof(x))
#define kmalloc(size, flags)	a5_xz_alloc(size)
#define kfree(ptr)		((void)(ptr))
#define vmalloc(size)		a5_xz_alloc(size)
#define vfree(ptr)		((void)(ptr))

#define memeq(a, b, size)	(memcmp((a), (b), (size)) == 0)
#define memzero(buf, size)	memset((buf), 0, (size))

#ifndef min
#define min(x, y)		((x) < (y) ? (x) : (y))
#endif
#define min_t(type, x, y)	min((type)(x), (type)(y))

#ifndef fallthrough
#define fallthrough		__attribute__((__fallthrough__))
#endif

#ifndef __always_inline
#define __always_inline		inline __attribute__((__always_inline__))
#endif
#ifndef always_inline
#define always_inline		static __always_inline
#endif

static inline uint32_t
get_unaligned_le32(const uint8_t *buf)
{
	return (uint32_t)buf[0]
	    | ((uint32_t)buf[1] << 8)
	    | ((uint32_t)buf[2] << 16)
	    | ((uint32_t)buf[3] << 24);
}

static inline void
put_unaligned_le32(uint32_t val, uint8_t *buf)
{
	buf[0] = (uint8_t)val;
	buf[1] = (uint8_t)(val >> 8);
	buf[2] = (uint8_t)(val >> 16);
	buf[3] = (uint8_t)(val >> 24);
}

static inline uint32_t
get_le32(const void *buf)
{
	return get_unaligned_le32((const uint8_t *)buf);
}

#endif /* XZ_CONFIG_H */
