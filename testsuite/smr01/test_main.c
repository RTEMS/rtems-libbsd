/* SPDX-License-Identifier: BSD-2-Clause */

/**
 * @file
 *
 * The safe memory reclamation functions smr_create(), smr_enter(),
 * smr_exit(), smr_lazy_enter(), smr_lazy_exit(), smr_advance(), smr_poll(),
 * smr_wait() and smr_synchronize() are tested with a reader on each online
 * processor.  A zone with UMA_ZONE_SMR is tested with uma_zalloc_smr() and
 * uma_zfree_smr().  A stress test runs a writer against a reader on each
 * other online processor.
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
#include <sys/kernel.h>
#include <sys/pcpu.h>
#include <sys/smp.h>
#include <sys/smr.h>
#include <machine/atomic.h>

#include <vm/uma.h>

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <rtems.h>
#include <rtems/bspIo.h>
#include <rtems/test.h>

#define TEST_NAME "LIBBSD SMR 1"

#define CPU_COUNT 32

#define READER_PRIORITY 2

#define STRESS_PRIORITY (RTEMS_MAXIMUM_PRIORITY - 1)

#ifndef STRESS_DURATION_MS
#define STRESS_DURATION_MS 2000
#endif

#define WAIT_TIMEOUT_S 10

#define ZONE_ITEM_COUNT 1024

#define ZONE_ALLOC_COUNT (2 * ZONE_ITEM_COUNT)

#define OBJ_COUNT 32

#define PAYLOAD_COUNT 15

#define GEN_DEAD 0xdeadbeefU

#define LONG_PERIOD 256

#define LONG_READS 4096

#define LAZY_LONG_PERIOD 16384

#define LAZY_LONG_MS 100

typedef struct {
	smr_t smr;
	bool lazy;
	rtems_id id;
	volatile u_int inside;
	volatile u_int release;
	volatile u_int trigger;
	volatile u_int exiting;
	volatile u_int done;
	rtems_interval trigger_ticks;
	smr_seq_t seq;
} reader_context;

typedef struct {
	volatile u_int gen;
	volatile u_int payload[PAYLOAD_COUNT];
} stress_obj;

typedef enum {
	STRESS_WAIT,
	STRESS_SYNCHRONIZE,
	STRESS_POLL,
	STRESS_DEFERRED,
	STRESS_LAZY,
	STRESS_ZONE
} stress_mode;

typedef struct {
	rtems_id id;
	uint32_t cpu;
	volatile u_int done;
	uint64_t sections;
	uint64_t errors;
} stress_reader;

typedef struct {
	stress_obj *obj;
	smr_seq_t goal;
} stress_retired;

typedef struct {
	smr_t smr;
	bool lazy;
	volatile u_int stop;
	volatile uintptr_t current;
	uint32_t reader_count;
	stress_reader readers[CPU_COUNT];
	stress_obj objs[OBJ_COUNT];
	stress_obj *free_objs[OBJ_COUNT];
	size_t free_count;
	stress_retired retired[OBJ_COUNT];
	size_t retired_head;
	size_t retired_count;
	uint64_t updates;
	uint64_t poll_failures;
	u_int gen;
} stress_context;

static uint32_t cpu_max;

static uint32_t online_cpus[CPU_COUNT];

static uint32_t online_count;

static reader_context *active_reader;

static stress_context stress_instance;

static void *zone_items[ZONE_ITEM_COUNT];

static void *zone_allocs[ZONE_ALLOC_COUNT];

static void
set_affinity(rtems_id id, uint32_t cpu)
{
	rtems_status_code sc;
	cpu_set_t cpuset;

	CPU_ZERO(&cpuset);
	CPU_SET((int)cpu, &cpuset);
	sc = rtems_task_set_affinity(id, sizeof(cpuset), &cpuset);
	T_quiet_rsc_success(sc);
}

static void
pin_self(uint32_t cpu)
{

	set_affinity(RTEMS_SELF, cpu);
	T_assert_eq_u32(rtems_scheduler_get_processor(), cpu);
}

static void
restore_affinity(void)
{
	rtems_status_code sc;
	cpu_set_t cpuset;

	CPU_FILL(&cpuset);
	sc = rtems_task_set_affinity(RTEMS_SELF, sizeof(cpuset), &cpuset);
	T_quiet_rsc_success(sc);
}

static uint32_t
other_cpu(uint32_t cpu)
{
	uint32_t i;

	for (i = 0; i < online_count; ++i) {
		if (online_cpus[i] != cpu) {
			return (online_cpus[i]);
		}
	}

	T_unreachable();
}

static bool
have_two_processors(void)
{

	if (online_count < 2) {
		T_log(T_NORMAL, "one online processor, no reader on another "
		    "processor");
		return (false);
	}

	return (true);
}

static void
wait_for(volatile u_int *flag)
{
	rtems_interval start;
	rtems_interval timeout;

	start = rtems_clock_get_ticks_since_boot();
	timeout = WAIT_TIMEOUT_S * rtems_clock_get_ticks_per_second();

	while (atomic_load_acq_int(flag) == 0 &&
	    rtems_clock_get_ticks_since_boot() - start < timeout) {
		/* Wait */
	}

	T_assert_ne_uint(atomic_load_acq_int(flag), 0);
}

static void
check_slots(smr_t smr, const char *name, int limit, int flags)
{
	smr_t c0;
	uint32_t i;

	T_assert_eq_u32(mp_maxid + 1, cpu_max);

	c0 = zpcpu_get_cpu(smr, 0);
	T_assert_not_null(c0->c_shared);
	T_assert_eq_str(c0->c_shared->s_name, name);

	for (i = 0; i < cpu_max; ++i) {
		smr_t c;

		c = zpcpu_get_cpu(smr, i);
		T_assert_eq_ptr(c->c_shared, c0->c_shared);
		T_assert_eq_u32(c->c_seq, SMR_SEQ_INVALID);
		T_assert_eq_int(c->c_deferred, 0);

		if (limit >= 0) {
			T_assert_eq_int(c->c_limit, limit);
		}

		if (flags >= 0) {
			T_assert_eq_int(c->c_flags, flags);
		}
	}
}

static void
reader_task(rtems_task_argument arg)
{
	reader_context *ctx;

	ctx = (reader_context *)arg;

	if (ctx->lazy) {
		smr_lazy_enter(ctx->smr);
	} else {
		smr_enter(ctx->smr);
	}

	ctx->seq = atomic_load_int(&zpcpu_get(ctx->smr)->c_seq);
	atomic_store_rel_int(&ctx->inside, 1);

	while (atomic_load_acq_int(&ctx->release) == 0) {
		if (atomic_load_acq_int(&ctx->trigger) != 0 &&
		    rtems_clock_get_ticks_since_boot() - ctx->trigger_ticks >=
		    2) {
			break;
		}
	}

	atomic_store_rel_int(&ctx->exiting, 1);

	if (ctx->lazy) {
		smr_lazy_exit(ctx->smr);
	} else {
		smr_exit(ctx->smr);
	}

	atomic_store_rel_int(&ctx->done, 1);
	rtems_task_exit();
}

static void
start_reader(reader_context *ctx, smr_t smr, bool lazy, uint32_t cpu)
{
	rtems_status_code sc;

	memset(ctx, 0, sizeof(*ctx));
	ctx->smr = smr;
	ctx->lazy = lazy;

	sc = rtems_task_create(rtems_build_name('S', 'M', 'R', 'R'),
	    READER_PRIORITY, RTEMS_MINIMUM_STACK_SIZE, RTEMS_DEFAULT_MODES,
	    RTEMS_DEFAULT_ATTRIBUTES, &ctx->id);
	T_assert_rsc_success(sc);

	set_affinity(ctx->id, cpu);
	active_reader = ctx;

	sc = rtems_task_start(ctx->id, reader_task, (rtems_task_argument)ctx);
	T_assert_rsc_success(sc);

	wait_for(&ctx->inside);
	T_quiet_ne_u32(ctx->seq, SMR_SEQ_INVALID);
}

static void
trigger_reader(reader_context *ctx)
{

	ctx->trigger_ticks = rtems_clock_get_ticks_since_boot();
	atomic_store_rel_int(&ctx->trigger, 1);
}

static void
finish_reader(reader_context *ctx)
{

	atomic_store_rel_int(&ctx->release, 1);
	wait_for(&ctx->done);
	active_reader = NULL;
}

static void
fixture_setup(void *arg)
{
	uint32_t i;

	(void)arg;
	cpu_max = rtems_scheduler_get_processor_maximum();
	T_assert_le_u32(cpu_max, CPU_COUNT);
	online_count = 0;

	for (i = 0; i < cpu_max; ++i) {
		rtems_status_code sc;
		rtems_id id;

		sc = rtems_scheduler_ident_by_processor(i, &id);
		if (sc == RTEMS_SUCCESSFUL) {
			online_cpus[online_count] = i;
			++online_count;
		}
	}

	T_assert_ge_u32(online_count, 1);

}

static void
fixture_teardown(void *arg)
{
	reader_context *ctx;

	(void)arg;
	atomic_store_rel_int(&stress_instance.stop, 1);
	ctx = active_reader;

	if (ctx != NULL) {
		atomic_store_rel_int(&ctx->release, 1);
		wait_for(&ctx->done);
		active_reader = NULL;
	}

	restore_affinity();
}

static const T_fixture fixture = {
	.setup = fixture_setup,
	.teardown = fixture_teardown
};

/*
 * smr_create() initializes the slot of every processor, so that smr_enter()
 * on any processor finds the shared state.
 */
T_TEST_CASE_FIXTURE(SMRCreateInitializesAllProcessors, &fixture)
{
	smr_t smr;

	pin_self(online_cpus[0]);
	smr = smr_create("smr01-default", 0, 0);
	check_slots(smr, "smr01-default", 0, 0);
	smr_destroy(smr);

	smr = smr_create("smr01-deferred", 5, SMR_DEFERRED);
	check_slots(smr, "smr01-deferred", 5, SMR_DEFERRED);
	smr_destroy(smr);

	smr = smr_create("smr01-lazy", 0, SMR_LAZY);
	check_slots(smr, "smr01-lazy", 0, SMR_LAZY);
	smr_destroy(smr);
}

static void
enter_exit_on(smr_t smr, uint32_t cpu, bool lazy)
{
	smr_seq_t seq[CPU_COUNT];
	smr_seq_t current;
	smr_seq_t after;
	uint32_t self;
	uint32_t i;

	if (lazy) {
		smr_lazy_enter(smr);
	} else {
		smr_enter(smr);
	}

	self = rtems_scheduler_get_processor();
	current = smr_current(smr);

	for (i = 0; i < cpu_max; ++i) {
		seq[i] = atomic_load_int(&zpcpu_get_cpu(smr, i)->c_seq);
	}

	if (lazy) {
		smr_lazy_exit(smr);
	} else {
		smr_exit(smr);
	}

	after = atomic_load_int(&zpcpu_get_cpu(smr, cpu)->c_seq);

	T_eq_u32(self, cpu);
	T_ne_u32(seq[cpu], SMR_SEQ_INVALID);
	T_eq_u32(seq[cpu], current);
	T_eq_u32(after, SMR_SEQ_INVALID);

	for (i = 0; i < cpu_max; ++i) {
		if (i != cpu) {
			T_quiet_eq_u32(seq[i], SMR_SEQ_INVALID);
		}
	}
}

/*
 * smr_enter() and smr_lazy_enter() store the current write sequence in the
 * slot of the executing processor, and only there.  The exit functions clear
 * that slot.  The objects are created on the first processor, so that the
 * per-processor caches of the zone of the objects stay on that processor.
 */
T_TEST_CASE_FIXTURE(SMREnterExitOnEachProcessor, &fixture)
{
	smr_t smr;
	smr_t lazy;
	uint32_t i;

	pin_self(online_cpus[0]);
	smr = smr_create("smr01-enter", 0, 0);
	check_slots(smr, "smr01-enter", 0, 0);
	lazy = smr_create("smr01-enter-lazy", 0, SMR_LAZY);
	check_slots(lazy, "smr01-enter-lazy", 0, SMR_LAZY);

	for (i = 0; i < online_count; ++i) {
		pin_self(online_cpus[i]);
		enter_exit_on(smr, online_cpus[i], false);
		enter_exit_on(lazy, online_cpus[i], true);
	}

	pin_self(online_cpus[0]);
	smr_destroy(lazy);
	smr_destroy(smr);
}

/*
 * smr_poll() fails for a goal while a reader on any other processor is in a
 * section which started before smr_advance().  It succeeds once the reader
 * left the section.
 */
T_TEST_CASE_FIXTURE(SMRPollSeesReaderOnEachProcessor, &fixture)
{
	reader_context reader;
	uint32_t i;

	if (!have_two_processors()) {
		return;
	}

	for (i = 0; i < online_count; ++i) {
		uint32_t cpu;
		smr_seq_t goal;
		smr_t smr;

		cpu = online_cpus[i];
		pin_self(other_cpu(cpu));
		smr = smr_create("smr01-poll", 0, 0);
		check_slots(smr, "smr01-poll", 0, 0);

		start_reader(&reader, smr, false, cpu);
		goal = smr_advance(smr);
		T_true(SMR_SEQ_LT(reader.seq, goal));
		T_false(smr_poll(smr, goal, false));
		T_false(smr_poll(smr, goal, false));
		finish_reader(&reader);
		T_true(smr_poll(smr, goal, false));

		smr_destroy(smr);
	}
}

/*
 * A reader which enters after smr_advance() observes a sequence at or after
 * the goal, so it does not hold that goal back.  It holds back the goal of
 * the next smr_advance().
 */
T_TEST_CASE_FIXTURE(SMRReaderAfterAdvanceDoesNotBlockGoal, &fixture)
{
	reader_context reader;
	uint32_t i;

	if (!have_two_processors()) {
		return;
	}

	for (i = 0; i < online_count; ++i) {
		uint32_t cpu;
		smr_seq_t goal;
		smr_seq_t next;
		smr_t smr;

		cpu = online_cpus[i];
		pin_self(other_cpu(cpu));
		smr = smr_create("smr01-after", 0, 0);
		check_slots(smr, "smr01-after", 0, 0);

		goal = smr_advance(smr);
		start_reader(&reader, smr, false, cpu);
		T_true(SMR_SEQ_GEQ(reader.seq, goal));
		T_true(smr_poll(smr, goal, false));
		next = smr_advance(smr);
		T_false(smr_poll(smr, next, false));
		finish_reader(&reader);
		T_true(smr_poll(smr, next, false));

		smr_destroy(smr);
	}
}

static void
wait_for_reader(bool synchronize)
{
	reader_context reader;
	uint32_t i;

	for (i = 0; i < online_count; ++i) {
		uint32_t cpu;
		smr_t smr;

		cpu = online_cpus[i];
		pin_self(other_cpu(cpu));
		smr = smr_create("smr01-wait", 0, 0);
		check_slots(smr, "smr01-wait", 0, 0);

		start_reader(&reader, smr, false, cpu);
		trigger_reader(&reader);

		if (synchronize) {
			smr_synchronize(smr);
		} else {
			smr_wait(smr, smr_advance(smr));
		}

		T_eq_u32(atomic_load_acq_int(&reader.exiting), 1);
		finish_reader(&reader);

		smr_destroy(smr);
	}
}

/*
 * smr_wait() returns only after a reader on another processor left the
 * section which started before smr_advance().
 */
T_TEST_CASE_FIXTURE(SMRWaitWaitsForReader, &fixture)
{

	if (!have_two_processors()) {
		return;
	}

	wait_for_reader(false);
}

/*
 * smr_synchronize() returns only after a reader on another processor left
 * its section.
 */
T_TEST_CASE_FIXTURE(SMRSynchronizeWaitsForReader, &fixture)
{

	if (!have_two_processors()) {
		return;
	}

	wait_for_reader(true);
}

/*
 * With SMR_DEFERRED, smr_advance() increments the write sequence only on
 * every limit call of a processor.  A non-blocking smr_poll() fails for a
 * deferred goal.  smr_wait() advances the write sequence and waits for the
 * readers.
 */
T_TEST_CASE_FIXTURE(SMRDeferred, &fixture)
{
	reader_context reader;
	smr_seq_t current;
	smr_seq_t goal_0;
	smr_seq_t goal_1;
	smr_seq_t goal_2;
	smr_seq_t goal;
	smr_t smr;

	pin_self(online_cpus[0]);
	smr = smr_create("smr01-deferred", 3, SMR_DEFERRED);
	check_slots(smr, "smr01-deferred", 3, SMR_DEFERRED);

	current = smr_current(smr);
	goal_0 = smr_advance(smr);
	T_eq_u32(smr_current(smr), current);
	T_false(smr_poll(smr, goal_0, false));
	goal_1 = smr_advance(smr);
	T_eq_u32(smr_current(smr), current);
	T_eq_u32(goal_1, goal_0);
	goal_2 = smr_advance(smr);
	T_eq_u32(smr_current(smr), goal_0);
	T_eq_u32(goal_2, goal_0);
	T_true(smr_poll(smr, goal_0, false));

	if (have_two_processors()) {
		start_reader(&reader, smr, false, online_cpus[1]);
		goal = smr_advance(smr);
		T_false(smr_poll(smr, goal, false));
		trigger_reader(&reader);
		smr_wait(smr, goal);
		T_eq_u32(atomic_load_acq_int(&reader.exiting), 1);
		T_true(smr_poll(smr, goal, false));
		finish_reader(&reader);
	}

	smr_destroy(smr);
}

static bool
poll_lazy_until(smr_t smr, smr_seq_t goal, int max_ticks)
{
	rtems_interval timeout;
	rtems_interval start;
	int ticks_start;

	ticks_start = ticks;
	start = rtems_clock_get_ticks_since_boot();
	timeout = WAIT_TIMEOUT_S * rtems_clock_get_ticks_per_second();

	while (!smr_poll(smr, goal, false)) {
		if (ticks - ticks_start > max_ticks) {
			return (false);
		}

		if (rtems_clock_get_ticks_since_boot() - start >= timeout) {
			T_unreachable();
		}

		(void)rtems_task_wake_after(1);
	}

	return (true);
}

/*
 * With SMR_LAZY, the write sequence follows the ticks.  A goal of
 * smr_advance() is reached two ticks later, but not while a reader on another
 * processor is in a section which started before.
 */
T_TEST_CASE_FIXTURE(SMRLazy, &fixture)
{
	reader_context reader;
	uint32_t i;

	if (!have_two_processors()) {
		return;
	}

	for (i = 0; i < online_count; ++i) {
		uint32_t cpu;
		smr_seq_t goal;
		smr_t smr;

		cpu = online_cpus[i];
		pin_self(other_cpu(cpu));
		smr = smr_create("smr01-lazy", 0, SMR_LAZY);
		check_slots(smr, "smr01-lazy", 0, SMR_LAZY);

		start_reader(&reader, smr, true, cpu);
		goal = smr_advance(smr);
		T_false(poll_lazy_until(smr, goal, 5));
		finish_reader(&reader);
		T_true(poll_lazy_until(smr, goal, 20));

		goal = smr_advance(smr);
		T_true(poll_lazy_until(smr, goal, 20));

		smr_destroy(smr);
	}
}

static int
compare_pointers(const void *a, const void *b)
{
	uintptr_t x;
	uintptr_t y;

	x = (uintptr_t)*(void * const *)a;
	y = (uintptr_t)*(void * const *)b;

	return ((x > y) - (x < y));
}

/*
 * uma_zalloc_smr() does not return an item which uma_zfree_smr() freed while
 * a reader on another processor is in a section of the zone.
 */
T_TEST_CASE_FIXTURE(SMRZoneDoesNotReuseItemsWhileReaderInside, &fixture)
{
	reader_context reader;
	uma_zone_t zone;
	size_t reused;
	size_t i;
	smr_t smr;

	if (!have_two_processors()) {
		return;
	}

	pin_self(online_cpus[0]);
	zone = uma_zcreate("smr01", sizeof(stress_obj), NULL, NULL, NULL, NULL,
	    UMA_ALIGN_PTR, UMA_ZONE_SMR);
	T_assert_not_null(zone);
	smr = uma_zone_get_smr(zone);
	T_assert_not_null(smr);
	check_slots(smr, "smr01", 0, 0);

	for (i = 0; i < ZONE_ITEM_COUNT; ++i) {
		zone_items[i] = uma_zalloc_smr(zone, M_WAITOK);
		T_assert_not_null(zone_items[i]);
	}

	start_reader(&reader, smr, false, online_cpus[1]);

	for (i = 0; i < ZONE_ITEM_COUNT; ++i) {
		uma_zfree_smr(zone, zone_items[i]);
	}

	for (i = 0; i < ZONE_ALLOC_COUNT; ++i) {
		zone_allocs[i] = uma_zalloc_smr(zone, M_WAITOK);
		T_assert_not_null(zone_allocs[i]);
	}

	finish_reader(&reader);

	qsort(zone_items, ZONE_ITEM_COUNT, sizeof(zone_items[0]),
	    compare_pointers);
	reused = 0;

	for (i = 0; i < ZONE_ALLOC_COUNT; ++i) {
		if (bsearch(&zone_allocs[i], zone_items, ZONE_ITEM_COUNT,
		    sizeof(zone_items[0]), compare_pointers) != NULL) {
			++reused;
		}
	}

	T_eq_sz(reused, 0);

	for (i = 0; i < ZONE_ALLOC_COUNT; ++i) {
		uma_zfree_smr(zone, zone_allocs[i]);
	}

	uma_zdestroy(zone);
}

static void
fill_obj(stress_obj *obj, u_int gen)
{
	u_int i;

	for (i = 0; i < PAYLOAD_COUNT; ++i) {
		obj->payload[i] = gen ^ i;
	}

	obj->gen = gen;
}

static void
poison_obj(stress_obj *obj)
{
	u_int i;

	obj->gen = GEN_DEAD;

	for (i = 0; i < PAYLOAD_COUNT; ++i) {
		obj->payload[i] = GEN_DEAD;
	}
}

static uint32_t
next_random(uint32_t v)
{

	return (v * 1664525 + 1013904223);
}

static void
stress_reader_task(rtems_task_argument arg)
{
	stress_context *ctx;
	stress_reader *r;
	uint64_t sections;
	uint64_t errors;
	uint32_t seed;
	rtems_interval start;
	rtems_interval hold;

	ctx = &stress_instance;
	r = (stress_reader *)arg;
	sections = 0;
	errors = 0;
	seed = r->cpu + 1;

	while (atomic_load_acq_int(&ctx->stop) == 0) {
		stress_obj *obj;
		u_int gen;
		u_int n;
		u_int k;

		seed = next_random(seed);
		n = 1 + ((seed >> 16) % 64);
		hold = 0;

		if (ctx->lazy) {
			if (sections % LAZY_LONG_PERIOD == LAZY_LONG_PERIOD - 1) {
				hold = RTEMS_MILLISECONDS_TO_TICKS(
				    LAZY_LONG_MS);
			}
		} else if (sections % LONG_PERIOD == LONG_PERIOD - 1) {
			n = LONG_READS;
		}

		if (ctx->lazy) {
			smr_lazy_enter(ctx->smr);
		} else {
			smr_enter(ctx->smr);
		}

		start = rtems_clock_get_ticks_since_boot();

		obj = (stress_obj *)atomic_load_acq_ptr(&ctx->current);
		gen = obj->gen;

		if (gen == GEN_DEAD) {
			++errors;
		}

		for (k = 0; k < n ||
		    rtems_clock_get_ticks_since_boot() - start < hold; ++k) {
			u_int i;

			i = k % PAYLOAD_COUNT;
			if (obj->payload[i] != (gen ^ i)) {
				++errors;
			}
		}

		if (obj->gen != gen) {
			++errors;
		}

		if (ctx->lazy) {
			smr_lazy_exit(ctx->smr);
		} else {
			smr_exit(ctx->smr);
		}

		++sections;
	}

	r->sections = sections;
	r->errors = errors;
	atomic_store_rel_int(&r->done, 1);
	(void)rtems_task_suspend(RTEMS_SELF);
}

static stress_obj *
stress_take(stress_context *ctx)
{
	stress_obj *obj;

	if (ctx->free_count == 0 && ctx->retired_count == 0) {
		T_unreachable();
	}

	while (ctx->free_count == 0) {
		stress_retired *ret;

		ret = &ctx->retired[ctx->retired_head];

		if (ctx->lazy) {
			if (!smr_poll(ctx->smr, ret->goal, false)) {
				++ctx->poll_failures;
				continue;
			}
		} else {
			smr_wait(ctx->smr, ret->goal);
		}

		poison_obj(ret->obj);
		ctx->free_objs[ctx->free_count] = ret->obj;
		++ctx->free_count;
		ctx->retired_head = (ctx->retired_head + 1) % OBJ_COUNT;
		--ctx->retired_count;
	}

	--ctx->free_count;
	obj = ctx->free_objs[ctx->free_count];
	return (obj);
}

static void
stress_retire(stress_context *ctx, stress_mode mode, stress_obj *old)
{
	smr_seq_t goal;

	switch (mode) {
	case STRESS_WAIT:
	case STRESS_DEFERRED:
		smr_wait(ctx->smr, smr_advance(ctx->smr));
		poison_obj(old);
		ctx->free_objs[ctx->free_count] = old;
		++ctx->free_count;
		break;
	case STRESS_SYNCHRONIZE:
		smr_synchronize(ctx->smr);
		poison_obj(old);
		ctx->free_objs[ctx->free_count] = old;
		++ctx->free_count;
		break;
	default:
		goal = smr_advance(ctx->smr);
		ctx->retired[(ctx->retired_head + ctx->retired_count) %
		    OBJ_COUNT].obj = old;
		ctx->retired[(ctx->retired_head + ctx->retired_count) %
		    OBJ_COUNT].goal = goal;
		++ctx->retired_count;

		while (ctx->retired_count > 0) {
			stress_retired *ret;

			ret = &ctx->retired[ctx->retired_head];
			if (!smr_poll(ctx->smr, ret->goal, false)) {
				++ctx->poll_failures;
				break;
			}

			poison_obj(ret->obj);
			ctx->free_objs[ctx->free_count] = ret->obj;
			++ctx->free_count;
			ctx->retired_head = (ctx->retired_head + 1) % OBJ_COUNT;
			--ctx->retired_count;
		}
		break;
	}
}

static const char *
stress_mode_name(stress_mode mode)
{

	switch (mode) {
	case STRESS_WAIT:
		return ("wait");
	case STRESS_SYNCHRONIZE:
		return ("synchronize");
	case STRESS_POLL:
		return ("poll");
	case STRESS_DEFERRED:
		return ("deferred");
	case STRESS_LAZY:
		return ("lazy");
	default:
		return ("zone");
	}
}

static void
stress(stress_mode mode)
{
	stress_context *ctx;
	uma_zone_t zone;
	rtems_interval start;
	rtems_interval duration;
	stress_obj *cur;
	uint64_t sections;
	rtems_status_code sc;
	rtems_id timer_server;
	cpu_set_t cpuset;
	uint32_t writer_cpu;
	uint32_t i;

	if (!have_two_processors()) {
		return;
	}

	ctx = &stress_instance;
	memset(ctx, 0, sizeof(*ctx));
	writer_cpu = online_cpus[0];
	pin_self(writer_cpu);
	zone = NULL;

	/*
	 * The timer server task advances the libbsd ticks.  A reader section
	 * disables thread dispatching on its processor, so the timer server
	 * stays on the processor of the writer.
	 */
	sc = rtems_task_ident(rtems_build_name('T', 'I', 'M', 'E'),
	    RTEMS_SEARCH_LOCAL_NODE, &timer_server);
	T_assert_rsc_success(sc);
	set_affinity(timer_server, writer_cpu);

	switch (mode) {
	case STRESS_DEFERRED:
		ctx->smr = smr_create("smr01-stress", 4, SMR_DEFERRED);
		break;
	case STRESS_LAZY:
		ctx->smr = smr_create("smr01-stress", 0, SMR_LAZY);
		ctx->lazy = true;
		break;
	case STRESS_ZONE:
		zone = uma_zcreate("smr01-stress", sizeof(stress_obj), NULL,
		    NULL, NULL, NULL, UMA_ALIGN_PTR, UMA_ZONE_SMR);
		T_assert_not_null(zone);
		ctx->smr = uma_zone_get_smr(zone);
		break;
	default:
		ctx->smr = smr_create("smr01-stress", 0, 0);
		break;
	}

	T_assert_not_null(ctx->smr);
	check_slots(ctx->smr, "smr01-stress", -1, -1);

	if (zone != NULL) {
		cur = uma_zalloc_smr(zone, M_WAITOK);
	} else {
		for (i = 1; i < OBJ_COUNT; ++i) {
			ctx->free_objs[ctx->free_count] = &ctx->objs[i];
			++ctx->free_count;
		}

		cur = &ctx->objs[0];
	}

	ctx->gen = 1;
	fill_obj(cur, ctx->gen);
	atomic_store_rel_ptr(&ctx->current, (uintptr_t)cur);

	for (i = 0; i < online_count; ++i) {
		stress_reader *r;

		if (online_cpus[i] == writer_cpu) {
			continue;
		}

		r = &ctx->readers[ctx->reader_count];
		++ctx->reader_count;
		r->cpu = online_cpus[i];
		sc = rtems_task_create(rtems_build_name('S', 'M', 'R', 'S'),
		    STRESS_PRIORITY, RTEMS_MINIMUM_STACK_SIZE,
		    RTEMS_DEFAULT_MODES, RTEMS_DEFAULT_ATTRIBUTES, &r->id);
		T_assert_rsc_success(sc);
		set_affinity(r->id, r->cpu);
		sc = rtems_task_start(r->id, stress_reader_task,
		    (rtems_task_argument)r);
		T_assert_rsc_success(sc);
	}

	start = rtems_clock_get_ticks_since_boot();
	duration = RTEMS_MILLISECONDS_TO_TICKS(STRESS_DURATION_MS);

	while (rtems_clock_get_ticks_since_boot() - start < duration) {
		stress_obj *old;
		stress_obj *obj;

		if (zone != NULL) {
			obj = uma_zalloc_smr(zone, M_WAITOK);
		} else {
			obj = stress_take(ctx);
		}

		++ctx->gen;
		if (ctx->gen == GEN_DEAD) {
			++ctx->gen;
		}

		fill_obj(obj, ctx->gen);
		old = (stress_obj *)ctx->current;
		atomic_store_rel_ptr(&ctx->current, (uintptr_t)obj);

		if (zone != NULL) {
			uma_zfree_smr(zone, old);
		} else {
			stress_retire(ctx, mode, old);
		}

		++ctx->updates;
	}

	atomic_store_rel_int(&ctx->stop, 1);
	sections = 0;

	for (i = 0; i < ctx->reader_count; ++i) {
		stress_reader *r;

		r = &ctx->readers[i];
		wait_for(&r->done);
		sc = rtems_task_delete(r->id);
		T_quiet_rsc_success(sc);
		T_quiet_gt_u64(r->sections, 0);
		T_quiet_eq_u64(r->errors, 0);

		if (r->errors != 0) {
			T_log(T_QUIET, "reader on processor %" PRIu32
			    ": %" PRIu64 " errors in %" PRIu64 " sections",
			    r->cpu, r->errors, r->sections);
		}

		sections += r->sections;
	}

	T_gt_u64(ctx->updates, 0);
	T_log(T_NORMAL, "%s: %" PRIu32 " readers, %" PRIu64 " sections, %"
	    PRIu64 " updates, %" PRIu64 " poll failures",
	    stress_mode_name(mode), ctx->reader_count, sections, ctx->updates,
	    ctx->poll_failures);

	if (zone != NULL) {
		uma_zfree_smr(zone, (void *)ctx->current);
		uma_zdestroy(zone);
	} else {
		smr_destroy(ctx->smr);
	}

	CPU_FILL(&cpuset);
	sc = rtems_task_set_affinity(timer_server, sizeof(cpuset), &cpuset);
	T_rsc_success(sc);
}

/*
 * A writer replaces a shared object as fast as it can while a reader on each
 * other online processor checks the object in a section.  The writer poisons
 * an old object after the grace period.  A reader which sees a poisoned or a
 * changed object counts an error.
 */
T_TEST_CASE_FIXTURE(SMRStressWait, &fixture)
{

	stress(STRESS_WAIT);
}

T_TEST_CASE_FIXTURE(SMRStressSynchronize, &fixture)
{

	stress(STRESS_SYNCHRONIZE);
}

T_TEST_CASE_FIXTURE(SMRStressPoll, &fixture)
{

	stress(STRESS_POLL);
}

T_TEST_CASE_FIXTURE(SMRStressDeferred, &fixture)
{

	stress(STRESS_DEFERRED);
}

T_TEST_CASE_FIXTURE(SMRStressLazy, &fixture)
{

	stress(STRESS_LAZY);
}

T_TEST_CASE_FIXTURE(SMRStressZone, &fixture)
{

	stress(STRESS_ZONE);
}

static char buffer[512];

static const T_config config = {
	.name = "SMR01",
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

#ifdef RTEMS_SMP
#define CONFIGURE_MAXIMUM_PROCESSORS CPU_COUNT
#endif

#include <rtems/bsd/test/default-init.h>
