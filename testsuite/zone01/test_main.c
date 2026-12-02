/* SPDX-License-Identifier: BSD-2-Clause */

/**
 * @file
 *
 * The zone(9) function uma_zalloc() with M_NOWAIT returns NULL if the page
 * allocator cannot provide a slab.
 */

/*
 * Copyright (C) 2026 embedded brains GmbH & Co. KG
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <machine/rtems-bsd-kernel-space.h>

#include <sys/param.h>
#include <sys/types.h>
#include <sys/systm.h>
#include <sys/malloc.h>

#include <vm/uma.h>

#include <stdlib.h>

#include <rtems.h>
#include <rtems/bspIo.h>
#include <rtems/test.h>
#include <rtems/bsd/bsd.h>

#define TEST_NAME "LIBBSD ZONE 1"

/*
 * The item of the zone is larger than the page allocator domain, so every
 * slab allocation fails.  uma_zalloc() with M_NOWAIT returns NULL.  A zone
 * with a small item still works afterwards.
 */
T_TEST_CASE(ZoneNoWaitWithoutSlab)
{
	uma_zone_t zone;
	uintptr_t size;
	void *item;

	size = rtems_bsd_get_allocator_domain_size(
	    RTEMS_BSD_ALLOCATOR_DOMAIN_PAGE) + PAGE_SIZE;
	zone = uma_zcreate("zone01-large", size, NULL, NULL, NULL, NULL,
	    UMA_ALIGN_PTR, 0);
	T_assert_not_null(zone);

	item = uma_zalloc(zone, M_NOWAIT);
	T_null(item);

	uma_zdestroy(zone);

	zone = uma_zcreate("zone01-small", 64, NULL, NULL, NULL, NULL,
	    UMA_ALIGN_PTR, 0);
	T_assert_not_null(zone);

	item = uma_zalloc(zone, M_NOWAIT);
	T_not_null(item);
	uma_zfree(zone, item);

	uma_zdestroy(zone);
}

static char buffer[512];

static const T_config config = {
	.name = "ZONE01",
	.buf = buffer,
	.buf_size = sizeof(buffer),
	.putchar = rtems_put_char,
	.verbosity = T_NORMAL,
	.now = T_now_clock
};

static void
test_main(void)
{
	int exit_code;

	T_register();
	exit_code = T_main(&config);
	exit(exit_code);
}

#include <rtems/bsd/test/default-init.h>
