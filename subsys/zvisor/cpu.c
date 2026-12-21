/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <ksched.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/zvisor/zvisor.h>
#include <zephyr/zvisor_generated.h>

#include "zvisor_internal.h"

LOG_MODULE_REGISTER(zvisor_cpu, CONFIG_ZVISOR_LOG_LEVEL);

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= 32,
	     "ZVisor CPU masks support at most 32 CPUs");

#if defined(CONFIG_TIMESLICING) && ZVISOR_GENERATED_VCPU_COUNT > 0
BUILD_ASSERT(CONFIG_TIMESLICE_SIZE == 0 ||
	     MIN(CONFIG_ZVISOR_VCPU_THREAD_PRIORITY, CONFIG_NUM_PREEMPT_PRIORITIES - 1) <
		     CONFIG_TIMESLICE_PRIORITY,
	     "Exclude vCPU threads from global time slicing");
#endif

#define ZVISOR_MAX_BOOT_THREADS 16U

static struct k_thread handoff;
static K_KERNEL_STACK_DEFINE(handoff_stack, CONFIG_MAIN_STACK_SIZE);
static atomic_t handoff_aborted;

struct boot_thread {
	k_tid_t thread;
	uint32_t original_mask;
};

struct host_check {
	struct boot_thread *threads;
	size_t capacity;
	size_t count;
	uint32_t guests;
	uint32_t hosts;
	bool conflict;
};

static int pin_boot_thread(k_tid_t thread, unsigned int cpu)
{
	int ret;

	k_thread_suspend(thread);
	ret = k_thread_cpu_pin(thread, (int)cpu);
	k_thread_resume(thread);
	return ret;
}

static void restore_thread_mask(k_tid_t thread, uint32_t original_mask)
{
	if (original_mask == 0U) {
		return;
	}

	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		(void)pin_boot_thread(thread, u32_count_trailing_zeros(original_mask));
		return;
	}

	k_thread_suspend(thread);
	if (k_thread_cpu_mask_clear(thread) == 0) {
		for (unsigned int cpu = 0U; cpu < CONFIG_MP_MAX_NUM_CPUS; cpu++) {
			if ((original_mask & BIT(cpu)) != 0U) {
				(void)k_thread_cpu_mask_enable(thread, (int)cpu);
			}
		}
	}
	k_thread_resume(thread);
}

static uint32_t thread_cpu_mask_get(const struct k_thread *thread)
{
	uint32_t mask = 0U;

	LOCK_SCHED_SPINLOCK {
		mask = thread->base.cpu_mask;
	}

	return mask;
}

static void check_thread(const struct k_thread *thread, void *arg)
{
	struct host_check *check = arg;
	uint32_t mask = 0U;
	bool suspended = false;
	bool sleeping = false;

	if ((thread == k_current_get()) || z_is_idle_thread_object(thread)) {
		return;
	}

	LOCK_SCHED_SPINLOCK {
		mask = thread->base.cpu_mask;
		suspended = z_is_thread_suspended(thread);
		sleeping = z_is_thread_state_set(thread, _THREAD_SLEEPING);
	}

	if ((mask & check->guests) == 0U) {
		return;
	}

	if (check->hosts == 0U) {
		if ((thread == k_work_queue_thread_get(&k_sys_work_q)) && !suspended) {
			return;
		}
		check->conflict = true;
		return;
	}

	if (suspended || sleeping) {
		check->conflict = true;
		return;
	}

	if (IS_ENABLED(CONFIG_SCHED_CPU_MASK_PIN_ONLY)) {
		if (mask != BIT(0)) {
			check->conflict = true;
			return;
		}
	} else {
		if ((mask & check->hosts) == 0U) {
			check->conflict = true;
			return;
		}
	}

	if (check->count >= check->capacity) {
		check->conflict = true;
		return;
	}

	check->threads[check->count].thread = (k_tid_t)thread;
	check->threads[check->count].original_mask = mask;
	check->count++;
}

static void move_boot_thread(void *boot, void *result, void *unused)
{
	ARG_UNUSED(unused);
	*(int *)result = pin_boot_thread(boot, arch_curr_cpu()->id);
}

static void finish_boot(void *boot, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	/* Stop requests can still cancel pending starts while main is running. */
	if (k_thread_join(boot, K_FOREVER) == 0) {
		zvisor_vcpu_threads_boot_complete();
	}
}

static int move_main(unsigned int cpu)
{
	int result = -EIO;
	int ret;

	/* The essential main thread cannot suspend or repin itself. */
	k_thread_create(&handoff, handoff_stack, K_KERNEL_STACK_SIZEOF(handoff_stack),
			move_boot_thread, k_current_get(), &result, NULL,
			K_PRIO_PREEMPT(0), 0, K_FOREVER);
	ret = k_thread_cpu_pin(&handoff, (int)cpu);
	if (ret != 0) {
		k_thread_abort(&handoff);
		return ret;
	}
	k_thread_start(&handoff);
	ret = k_thread_join(&handoff, K_FOREVER);
	return ret != 0 ? ret : result;
}

static int prepare_host_threads(uint32_t guests, uint32_t hosts, unsigned int cpu)
{
	struct boot_thread threads[ZVISOR_MAX_BOOT_THREADS];
	struct host_check check = {
		.threads = threads,
		.capacity = ARRAY_SIZE(threads),
		.guests = guests,
		.hosts = hosts,
	};
	uint32_t main_mask = 0U;
	size_t moved = 0U;
	int ret;

	if ((hosts == 0U) &&
	    (IS_ENABLED(CONFIG_SHELL) || IS_ENABLED(CONFIG_LOG_PROCESS_THREAD))) {
		LOG_ERR("Host shell and deferred logging require a Host CPU");
		return -ENOTSUP;
	}
#if defined(CONFIG_ZVISOR_SHELL_THREAD_CPU) && CONFIG_ZVISOR_SHELL_THREAD_CPU >= 0
	if ((guests & BIT(CONFIG_ZVISOR_SHELL_THREAD_CPU)) != 0U) {
		LOG_ERR("UART shell assigned to a Guest CPU");
		return -EINVAL;
	}
#endif
	k_thread_foreach_unlocked(check_thread, &check);
	if (check.conflict) {
		LOG_ERR("Bind Host threads outside the Guest CPU mask %#x", guests);
		return -EBUSY;
	}

	if (hosts == 0U) {
		uint32_t workq_mask = thread_cpu_mask_get(k_work_queue_thread_get(&k_sys_work_q));

		/* Even an empty queue needs its worker to acknowledge the drain. */
		if ((workq_mask & guests) == 0U) {
			LOG_ERR("System workqueue requires an online CPU for handoff");
			return -ENODEV;
		}
		ret = k_work_queue_drain(&k_sys_work_q, true);
		if (ret < 0) {
			return ret;
		}
		k_thread_create(&handoff, handoff_stack, K_KERNEL_STACK_SIZEOF(handoff_stack),
				finish_boot, k_current_get(), NULL, NULL,
				K_PRIO_PREEMPT(0), 0, K_FOREVER);
		return 0;
	}

	for (; moved < check.count; moved++) {
		ret = pin_boot_thread(threads[moved].thread, cpu);
		if (ret != 0) {
			goto rollback;
		}
	}
	main_mask = thread_cpu_mask_get(k_current_get());
	if ((main_mask & guests) == 0U) {
		return 0;
	}
	ret = move_main(cpu);
	if (ret == 0) {
		return 0;
	}

rollback:
	while (moved > 0U) {
		const struct boot_thread *entry = &threads[--moved];

		restore_thread_mask(entry->thread, entry->original_mask);
	}
	return ret;
}

int zvisor_cpu_init(uint32_t *hosts)
{
	static const uint64_t physical[] = {
		DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_PATH(cpus), DT_REG_ADDR, (,))
	};
	uint32_t online = 0U;
	uint32_t guests = 0U;
	unsigned int timer_cpu;
	int ret;

	(void)atomic_clear(&handoff_aborted);

	for (size_t i = 0; i < ARRAY_SIZE(physical); i++) {
		unsigned int cpu;

		if (zvisor_arch_cpu_phys_to_logical(physical[i], &cpu) == 0 &&
		    cpu < CONFIG_MP_MAX_NUM_CPUS) {
			online |= BIT(cpu);
		}
	}
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		for (size_t i = 0; i < vm->config->vcpu_count; i++) {
			unsigned int cpu = vm->config->vcpus[i].data->lcpu;

			if (cpu >= CONFIG_MP_MAX_NUM_CPUS || (online & BIT(cpu)) == 0U) {
				LOG_ERR("Guest CPU unavailable at partition handoff");
				return -ENODEV;
			}
			if ((guests & BIT(cpu)) != 0U) {
				return -EINVAL;
			}
			guests |= BIT(cpu);
		}
	}
	*hosts = online & ~guests;
	timer_cpu = *hosts != 0U ? u32_count_trailing_zeros(*hosts) : 0U;
	ret = prepare_host_threads(guests, *hosts, timer_cpu);
	if (ret != 0) {
		return ret;
	}
	zvisor_arch_timer_cpu_set(timer_cpu);
	return 0;
}

void zvisor_cpu_release(uint32_t hosts)
{
	if (hosts == 0U) {
		k_thread_start(&handoff);
	} else {
		zvisor_vcpu_threads_boot_complete();
	}
}

void zvisor_cpu_abort(uint32_t hosts)
{
	if (hosts == 0U) {
		(void)atomic_set(&handoff_aborted, 1);
		k_thread_abort(&handoff);
		(void)k_work_queue_unplug(&k_sys_work_q);
	}
}

bool zvisor_cpu_handoff_aborted(void)
{
	return atomic_get(&handoff_aborted) != 0;
}
