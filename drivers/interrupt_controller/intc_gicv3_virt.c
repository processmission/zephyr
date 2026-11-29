/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>

#include "intc_gic_common_priv.h"
#include "intc_gicv3_priv.h"
#include "intc_gicv3_virt_priv.h"

BUILD_ASSERT(sizeof(struct gicv3_state) <= sizeof(((struct gicv3_virt_state *)NULL)->opaque));
BUILD_ASSERT(sizeof(struct gicv3_cpu_state) <=
	     sizeof(((struct gicv3_virt_cpu_state *)NULL)->opaque));
BUILD_ASSERT(sizeof(struct gicv3_host_state) <=
	     sizeof(((struct gicv3_virt_cpuif_host_state *)NULL)->opaque));

bool gicv3_any_resident(const struct gicv3_state *gic)
{
	for (uint32_t cpu = 0U; (size_t)cpu < gic->cpu_count; cpu++) {
		if (gicv3_cpu_data(gic, cpu)->cpuif.resident) {
			return true;
		}
	}
	return false;
}

static void bank_reset(struct gicv3_irq_bank *bank)
{
	memset(bank, 0, sizeof(*bank));
	memset(bank->priority, GICV3_VIRT_DEFAULT_PRIORITY, sizeof(bank->priority));
}


static void spi_reset_locked(struct gicv3_state *gic)
{
	for (size_t word = 0U; word < GICV3_VIRT_MAX_SPI_WORDS; word++) {
		gic->spi_enable[word] = 0U;
		gic->spi_pending[word] = 0U;
		gic->spi_level[word] = 0U;
		gic->spi_active[word] = 0U;
	}
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		gic->spi_config[intid] = 0U;
		gic->spi_priority[intid] = gicv3_spi_accessible(gic, intid) ?
					   gic->spi_init_priority[intid] : (uint8_t)0U;
	}
}

static void spi_route_reset_locked(struct gicv3_state *gic, uint32_t boot_cpu)
{
	uint64_t affinity = ((size_t)boot_cpu < gic->cpu_count) ?
			    gicv3_cpu_data(gic, boot_cpu)->affinity : 0ULL;

	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_MAX_INTID; intid++) {
		gic->spi_route[intid] = affinity;
	}
}


static bool spi_pending_lr_any(const struct gicv3_state *gic, uint32_t intid)
{
	for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
		const struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		/*
		 * A resident local vCPU is inspected through the live hardware
		 * list registers; its saved copy is only a load-time snapshot.
		 */
		if (gicv3_cpuif_irq_is_pending_lr(state, intid)) {
			return true;
		}
	}
	return false;
}


static int cpu_reset_locked(struct gicv3_state *gic, uint32_t index, bool preserve_spis)
{
	struct gicv3_cpu_state *cpu = gicv3_cpu_data(gic, index);
	struct gicv3_cpuif_state *state = &cpu->cpuif;
	uint32_t maintenance_irq = state->maintenance_irq;

	if (state->resident) {
		return -EBUSY;
	}
	/* A single-CPU reset must leave shared pending deliveries in the distributor. */
	if (preserve_spis) {
		for (size_t slot = 0U; slot < state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];
			uint32_t irq = gicv3_lr_vintid(lr);

			if (((lr & ICH_LR_EL2_HW) == 0ULL) &&
			    ((lr & ICH_LR_EL2_STATE_PENDING) != 0ULL) &&
			    ((state->level_lrs & gicv3_bit32((uint32_t)slot)) == 0U) &&
			    gicv3_intid_is_spi(irq)) {
				gic->spi_pending[gicv3_spi_word(irq)] |= gicv3_spi_mask(irq);
			}
		}
	}
	cpu->gicr_ctlr = 0U;
	cpu->gicr_waker = 0U;
	bank_reset(&cpu->private);
	cpu->private.config[0] = 0xaaaaaaaaU;
	return gicv3_cpuif_state_init(state, maintenance_irq);
}

uint64_t gicv3_affinity_to_irouter(uint64_t affinity)
{
	return affinity & (GENMASK64(39, 32) | GENMASK64(23, 0));
}

uint64_t gicv3_irouter_to_affinity(uint64_t route)
{
	return route & (GENMASK64(39, 32) | GENMASK64(23, 0));
}

int32_t gicv3_affinity_to_vcpu_locked(const struct gicv3_state *gic,
				      uint64_t route)
{
	uint32_t aff0 = (uint32_t)(route & 0xffULL);
	uint32_t aff1 = (uint32_t)((route >> 8U) & 0xffULL);
	uint32_t aff2 = (uint32_t)((route >> 16U) & 0xffULL);
	uint32_t aff3 = (uint32_t)((route >> 32U) & 0xffULL);

	for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
		uint64_t affinity = gicv3_cpu_data(gic, index)->affinity;

		if (((uint32_t)(affinity & 0xffULL) == aff0) &&
		    ((uint32_t)((affinity >> 8U) & 0xffULL) == aff1) &&
		    ((uint32_t)((affinity >> 16U) & 0xffULL) == aff2) &&
		    ((uint32_t)((affinity >> 32U) & 0xffULL) == aff3)) {
			return (int32_t)index;
		}
	}
	return -1;
}


static void default_ownership_locked(struct gicv3_state *gic)
{
	memset(gic->vspi_mask, 0, sizeof(gic->vspi_mask));
	memset(gic->spi_init_priority, 0, sizeof(gic->spi_init_priority));
	for (uint32_t intid = GICV3_VIRT_SPI_BASE;
	     intid < GICV3_VIRT_IRQ_COUNT; intid++) {
		gic->vspi_mask[gicv3_spi_word(intid)] |= gicv3_spi_mask(intid);
		gic->spi_init_priority[intid] = GICV3_VIRT_DEFAULT_PRIORITY;
	}
	gic->lifecycle = true;
}

int gicv3_virt_init(struct gicv3_virt_state *gic,
		    struct gicv3_virt_cpu_state *cpus, size_t cpu_count,
		    const uint64_t *affinities, uint32_t maintenance_irq,
		    uint64_t deliverable_irqs)
{
	struct gicv3_state *state;
	int ret;

	if ((gic == NULL) || (cpus == NULL) || (affinities == NULL) ||
	    (cpu_count == 0U) || (cpu_count > 64U) || (deliverable_irqs == 0ULL)) {
		return -EINVAL;
	}
	for (size_t i = 0U; i < cpu_count; i++) {
		if ((affinities[i] & ~(GENMASK64(39, 32) | GENMASK64(23, 0))) != 0ULL) {
			return -EINVAL;
		}
		/*
		 * The emulated GICD_TYPER does not advertise RSS, so the
		 * Guest can only select Aff0 0..15.
		 */
		if ((affinities[i] & GENMASK64(7, 4)) != 0ULL) {
			return -EINVAL;
		}
		for (size_t j = 0U; j < i; j++) {
			if (affinities[i] == affinities[j]) {
				return -EINVAL;
			}
		}
	}
	memset(gic, 0, sizeof(*gic));
	memset(cpus, 0, sizeof(*cpus) * cpu_count);
	state = gicv3_data(gic);
	state->cpus = cpus;
	state->cpu_count = cpu_count;
	state->sync_owner = -1;
	state->boot_cpu = 0U;
	state->deliverable_irqs = deliverable_irqs;
	for (size_t i = 0U; i < cpu_count; i++) {
		struct gicv3_cpu_state *cpu = gicv3_cpu_data(state, (uint32_t)i);

		cpu->affinity = affinities[i];
		cpu->cpuif.maintenance_irq = maintenance_irq;
		ret = cpu_reset_locked(state, (uint32_t)i, false);
		if (ret != 0) {
			return ret;
		}
	}
	state->prio_mask = gicv3_cpu_data(state, 0U)->cpuif.prio_mask;
	default_ownership_locked(state);
	spi_reset_locked(state);
	spi_route_reset_locked(state, 0U);
	return 0;
}

int gicv3_virt_reset(struct gicv3_virt_state *gic)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || (gicv3_data(gic)->cpus == NULL) ||
	    (gicv3_data(gic)->cpu_count == 0U)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_any_resident(state) || (state->sync_owner != -1)) {
		ret = -EBUSY;
		goto out;
	}
	state->gicd_ctlr = 0U;
	state->sync_owner = -1;
	default_ownership_locked(state);
	spi_reset_locked(state);
	spi_route_reset_locked(state, state->boot_cpu);
	for (size_t i = 0U; i < state->cpu_count; i++) {
		ret = cpu_reset_locked(state, (uint32_t)i, false);
		if (ret != 0) {
			goto out;
		}
	}
out:
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_cpu_reset(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (state->sync_owner != -1) {
		ret = -EBUSY;
	} else {
		ret = cpu_reset_locked(state, cpu, true);
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_sync_begin(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = -EAGAIN;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if ((state->sync_owner != -1) && (state->sync_owner != (int32_t)cpu)) {
		ret = -EBUSY;
	} else {
		state->sync_owner = (int32_t)cpu;
		if (!gicv3_any_resident(state)) {
			ret = 0;
		}
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

void gicv3_virt_sync_end(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state = gicv3_data(gic);
	k_spinlock_key_t key = k_spin_lock(&state->lock);

	if (state->sync_owner == (int32_t)cpu) {
		state->sync_owner = -1;
	}
	k_spin_unlock(&state->lock, key);
}

void gicv3_virt_set_ppi_pending(struct gicv3_virt_state *gic,
				uint32_t cpu, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_irq_is_deliverable(state, irq)) {
		struct gicv3_cpu_state *cpu_state = gicv3_cpu_data(state, cpu);

		/*
		 * A re-arm cancels a pending save_released() cancellation.
		 * This must happen even when the live list register below
		 * already owns the delivery and returns early.
		 */
		if (cpu_state->cpuif.resident) {
			cpu_state->cpuif.cancelled_ppis &= ~gicv3_bit32(irq);
		}
		/*
		 * A saved list register that already carries the pending
		 * instance owns the delivery.  Promote it to software-owned
		 * state instead of recording a duplicate shadow bit that would
		 * be delivered again after the first completion.
		 */
		if (gicv3_promote_pending_lr_locked(state, cpu, irq)) {
			k_spin_unlock(&state->lock, key);
			return;
		}
		cpu_state->private.pending |= gicv3_bit32(irq);
	}
	k_spin_unlock(&state->lock, key);
}

/*
 * Retract the level-backed pending half of the saved list registers of one
 * vCPU.  A software-pending instance keeps the pending bit so the interrupt
 * remains deliverable through the distributor shadow state.
 */
static void level_lr_clear_locked(struct gicv3_state *gic, uint32_t cpu,
				  uint32_t irq)
{
	struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, cpu)->cpuif;
	bool software_pending =
		(irq < GICV3_VIRT_PPI_COUNT) ?
			((gicv3_cpu_data(gic, cpu)->private.pending &
			  gicv3_bit32(irq)) != 0U) :
			((gic->spi_pending[gicv3_spi_word(irq)] &
			  gicv3_spi_mask(irq)) != 0U);
	bool kept_pending = false;

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t *lr = &state->ich_lr_el2[slot];

		if (((state->level_lrs & gicv3_bit32((uint32_t)slot)) == 0U) ||
		    !gicv3_lr_matches_irq(*lr, irq)) {
			continue;
		}
		state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
		if (!software_pending) {
			*lr &= ~ICH_LR_EL2_STATE_PENDING;
		} else if ((*lr & ICH_LR_EL2_STATE_PENDING) != 0ULL) {
			/* The saved LR still owns a pending instance, so the
			 * duplicate software bit can be dropped below.
			 */
			kept_pending = true;
		} else {
			/* Software-pending already inactive in LR. */
		}
		if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
			*lr = 0ULL;
		}
	}

	if (kept_pending) {
		/*
		 * The saved LR now carries the only remaining pending
		 * instance.  Drop the duplicate software bit so completing
		 * the LR cannot queue a second delivery.
		 */
		if (irq < GICV3_VIRT_PPI_COUNT) {
			gicv3_cpu_data(gic, cpu)->private.pending &= ~gicv3_bit32(irq);
		} else {
			gic->spi_pending[gicv3_spi_word(irq)] &=
				~gicv3_spi_mask(irq);
		}
	}
}

int gicv3_virt_set_ppi_level(struct gicv3_virt_state *gic, uint32_t cpu,
			     uint32_t irq, bool asserted)
{
	struct gicv3_irq_bank *bank;
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (!gicv3_irq_is_deliverable(state, irq)) {
		ret = -EINVAL;
		goto out;
	}
	bank = &gicv3_cpu_data(state, cpu)->private;
	if (asserted) {
		bank->level |= gicv3_bit32(irq);
	} else {
		bank->level &= ~gicv3_bit32(irq);
		/*
		 * A deasserted level must not fall back to a software-pending
		 * instance, so drop the level-backed list register entries.
		 * While the vCPU is resident the LRs are live in hardware and
		 * are read back by save_released(); keep level_lrs so a dropped
		 * unacknowledged LR is not promoted to software pending.
		 */
		if (gicv3_cpu_data(state, cpu)->cpuif.resident) {
			goto out;
		}
		level_lr_clear_locked(state, cpu, irq);
	}
out:
	k_spin_unlock(&state->lock, key);
	return ret;
}

void gicv3_virt_clear_ppi_pending(struct gicv3_virt_state *gic,
				  uint32_t cpu, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_irq_is_deliverable(state, irq)) {
		gicv3_clear_pending_locked(state, cpu, irq);
	}
	k_spin_unlock(&state->lock, key);
}

uint64_t gicv3_virt_send_sgi(struct gicv3_virt_state *gic, uint32_t source,
			     uint64_t value)
{
	struct gicv3_state *state = gicv3_data(gic);
	k_spinlock_key_t key;
	uint64_t targets = 0ULL;
	uint32_t irq = (uint32_t)((value >> 24U) & 0xfULL);
	uint64_t affinity = (((value >> 16U) & 0xffULL) << 8U) |
			    (((value >> 32U) & 0xffULL) << 16U) |
			    (((value >> 48U) & 0xffULL) << 32U);
	uint32_t range = (uint32_t)((value >> 44U) & 0xfULL);

	if (!gicv3_irq_is_deliverable(state, irq)) {
		return 0ULL;
	}

	key = k_spin_lock(&state->lock);
	for (uint32_t index = 0U; (size_t)index < state->cpu_count; index++) {
		struct gicv3_cpu_state *cpu = gicv3_cpu_data(state, index);
		uint32_t aff0 = (uint32_t)(cpu->affinity & 0xffULL);
		bool selected;

		if ((value & BIT64(40)) != 0ULL) {
			selected = (index != source);
		} else {
			selected = ((cpu->affinity & ~0xffULL) == affinity) &&
				   ((aff0 / 16U) == range) &&
				   ((value & BIT64(aff0 % 16U)) != 0ULL);
		}
		if (selected) {
			/* Coalesce with an already pending saved or live LR. */
			if (!gicv3_promote_pending_lr_locked(state, index, irq)) {
				cpu->private.pending |= gicv3_bit32(irq);
			}
			/* A re-arm cancels a pending save_released() cancellation. */
			if (cpu->cpuif.resident) {
				cpu->cpuif.cancelled_ppis &= ~gicv3_bit32(irq);
			}
			targets |= BIT64(index);
		}
	}
	k_spin_unlock(&state->lock, key);
	return targets;
}

int gicv3_virt_irq_set_level(struct gicv3_virt_state *gic,
			     uint32_t irq, bool asserted)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	size_t word;
	uint32_t mask;
	bool was_asserted;

	if ((gic == NULL) || !gicv3_intid_is_spi(irq)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (!gicv3_spi_accessible(state, irq)) {
		k_spin_unlock(&state->lock, key);
		return -EINVAL;
	}
	word = gicv3_spi_word(irq);
	mask = gicv3_spi_mask(irq);
	was_asserted = (state->spi_level[word] & mask) != 0U;
	if (asserted) {
		state->spi_level[word] |= mask;
		if (gicv3_spi_is_edge(state, irq) && !was_asserted &&
		    !spi_pending_lr_any(state, irq)) {
			/*
			 * Latch the rising edge.  A pending saved LR already
			 * owns the delivery, so coalesce instead of queueing a
			 * duplicate that would fire again after completion.
			 */
			state->spi_pending[word] |= mask;
		}
	} else {
		state->spi_level[word] &= ~mask;
		if (!gicv3_spi_is_edge(state, irq)) {
			/*
			 * A deasserted level SPI must not keep a phantom
			 * pending instance in the saved list registers of an
			 * idle vCPU.  A resident vCPU retracts it when
			 * save_released() reads the live list registers back.
			 */
			for (uint32_t cpu = 0U; (size_t)cpu < state->cpu_count; cpu++) {
				if (!gicv3_cpu_data(state, cpu)->cpuif.resident) {
					level_lr_clear_locked(state, cpu, irq);
				}
			}
		}
	}
	k_spin_unlock(&state->lock, key);
	return 0;
}

int gicv3_virt_irq_set_pending(struct gicv3_virt_state *gic, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || !gicv3_intid_is_spi(irq)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (!gicv3_spi_virtual(state, irq)) {
		k_spin_unlock(&state->lock, key);
		return -EINVAL;
	}
	/*
	 * A software-pending instance does not depend on the trigger mode, so
	 * it is neither dropped by a level deassert nor by the Guest changing
	 * GICD_ICFGR.  A list register that is already pending owns the
	 * delivery: make it software-owned instead of queueing a duplicate.
	 */
	if (!gicv3_promote_pending_lr_locked(state, 0U, irq)) {
		state->spi_pending[gicv3_spi_word(irq)] |= gicv3_spi_mask(irq);
	}
	k_spin_unlock(&state->lock, key);
	return 0;
}


int gicv3_irq_is_active_locked(const struct gicv3_state *gic,
			       uint32_t cpu, uint32_t irq, bool *active)
{
	uint32_t first;
	uint32_t end;

	if (active == NULL) {
		return -EINVAL;
	}
	*active = false;
	first = (irq < 32U) ? cpu : 0U;
	end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	if (irq < 32U) {
		if ((gicv3_cpu_data(gic, cpu)->private.active &
		     gicv3_bit32(irq)) != 0U) {
			*active = true;
			return 0;
		}
	} else if (gicv3_intid_is_spi(irq) &&
		   ((gic->spi_active[gicv3_spi_word(irq)] &
		     gicv3_spi_mask(irq)) != 0U)) {
		*active = true;
		return 0;
	}
	/* Unassigned INTIDs have no shadow active state. */
	for (uint32_t index = first; index < end; index++) {
		const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;
		bool lr_active = false;
		int ret;

		/*
		 * A resident local PE has newer live list registers than the
		 * shadow copy. A remote resident PE owns its own registers,
		 * which cannot be read from here; gicv3_cpuif_irq_is_active_lr()
		 * reports that the state is not observable.
		 */
		ret = gicv3_cpuif_irq_is_active_lr(state, irq, &lr_active);
		if (ret != 0) {
			return ret;
		}
		if (lr_active) {
			*active = true;
			return 0;
		}
	}
	return 0;
}


int gicv3_virt_irq_is_active(struct gicv3_virt_state *gic,
			     uint32_t cpu, uint32_t intid, bool *active)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || (active == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count) ||
	    (intid >= GICV3_VIRT_MAX_INTID)) {
		return -EINVAL;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	ret = gicv3_irq_is_active_locked(state, cpu, intid, active);
	k_spin_unlock(&state->lock, key);

	return ret;
}

static void clear_lr_state(struct gicv3_state *gic, uint32_t cpu,
			   uint32_t irq, uint64_t mask)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(*lr, irq)) {
				*lr &= ~mask;
				if ((mask & ICH_LR_EL2_STATE_PENDING) != 0ULL) {
					state->level_lrs &=
						~gicv3_bit32((uint32_t)slot);
				}
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
						}
			}
		}
	}
}

bool gicv3_promote_pending_lr_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t irq)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;
	bool promoted = false;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;
		bool live = state->resident &&
			    (state->resident_mpidr == read_mpidr_el1());

		/*
		 * ICH_LRn_EL2 is PE-private. A vCPU resident on another PE
		 * cannot be inspected here; its pending state is left to the
		 * software bank and coalesced by save_released() when it
		 * exits residency.
		 */
		if (state->resident && !live) {
			continue;
		}

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *saved = &state->ich_lr_el2[slot];
			uint64_t lr = live ? gicv3_virt_cpuif_lr_read(slot) : *saved;

			if (!gicv3_lr_matches_irq(lr, irq) ||
			    ((lr & ICH_LR_EL2_STATE_PENDING) == 0ULL)) {
				continue;
			}
			/*
			 * The list register already owns a pending instance.
			 * Make it software-owned so a level deassert cannot
			 * drop it, and let the caller omit the duplicate
			 * shadow bit.
			 */
			state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
			promoted = true;
		}
	}
	return promoted;
}

uint32_t gicv3_promote_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
					   uint32_t base_irq, uint32_t mask)
{
	uint32_t first = (base_irq < 32U) ? cpu : 0U;
	uint32_t end = (base_irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;
	uint32_t promoted = 0U;

	if (mask == 0U) {
		return 0U;
	}
	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];
			uint32_t irq;
			uint32_t bit_mask;

			if ((lr & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(lr);
			if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
				continue;
			}
			bit_mask = gicv3_bit32(irq - base_irq);
			if ((mask & bit_mask) == 0U) {
				continue;
			}
			state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
			promoted |= bit_mask;
		}
	}
	return promoted;
}

void gicv3_unqueue_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
				       uint32_t base_irq, uint32_t mask)
{
	uint32_t first = (base_irq < 32U) ? cpu : 0U;
	uint32_t end = (base_irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	if (mask == 0U) {
		return;
	}
	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];
			uint32_t irq;
			uint32_t bit_mask;
			uint32_t slot_bit = gicv3_bit32((uint32_t)slot);

			if ((*lr & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(*lr);
			if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
				continue;
			}
			bit_mask = gicv3_bit32(irq - base_irq);
			if ((mask & bit_mask) == 0U) {
				continue;
			}
			if ((state->level_lrs & slot_bit) == 0U) {
				if (irq < 32U) {
					gicv3_cpu_data(gic, index)->private.pending |=
						gicv3_bit32(irq);
				} else if (gicv3_intid_is_spi(irq)) {
					gic->spi_pending[gicv3_spi_word(irq)] |=
						gicv3_spi_mask(irq);
				} else {
					/* Unused INTID range. */
				}
			}
			state->level_lrs &= ~slot_bit;
			*lr &= ~ICH_LR_EL2_STATE_PENDING;
			if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				*lr = 0ULL;
				}
		}
	}
}

void gicv3_unqueue_pending_lr_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t irq)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(*lr, irq) &&
			    ((*lr & ICH_LR_EL2_STATE_PENDING) != 0ULL)) {
				if ((state->level_lrs &
				     gicv3_bit32((uint32_t)slot)) == 0U) {
					if (irq < 32U) {
						gicv3_cpu_data(gic, index)->private.pending |=
							gicv3_bit32(irq);
					} else if (gicv3_intid_is_spi(irq)) {
						gic->spi_pending[gicv3_spi_word(irq)] |=
							gicv3_spi_mask(irq);
					} else {
						/* Unused INTID range. */
					}
				}
				state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
				*lr &= ~ICH_LR_EL2_STATE_PENDING;
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
						}
			}
		}
	}
}

void gicv3_clear_pending_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq)
{
	if (irq < 32U) {
		struct gicv3_cpu_state *state = gicv3_cpu_data(gic, cpu);

		state->private.pending &= ~gicv3_bit32(irq);
		/*
		 * While resident, the live hardware LR still reports pending.
		 * Remember the cancellation so save_released() can drop it
		 * instead of resurrecting the interrupt from the hardware copy.
		 */
		if (state->cpuif.resident) {
			state->cpuif.cancelled_ppis |= gicv3_bit32(irq);
		}
	} else if (gicv3_intid_is_spi(irq)) {
		gic->spi_pending[gicv3_spi_word(irq)] &= ~gicv3_spi_mask(irq);
	} else {
		/* Unused INTID range. */
	}
	clear_lr_state(gic, cpu, irq, ICH_LR_EL2_STATE_PENDING);
}

void gicv3_clear_pending_word_locked(struct gicv3_state *gic, uint32_t cpu,
				     uint32_t base_irq, uint32_t mask)
{
	if (mask == 0U) {
		return;
	}
	if (base_irq < 32U) {
		struct gicv3_cpu_state *cpu_state = gicv3_cpu_data(gic, cpu);
		struct gicv3_cpuif_state *state = &cpu_state->cpuif;

		cpu_state->private.pending &= ~mask;
		if (state->resident) {
			state->cancelled_ppis |= mask;
		}
		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];
			uint32_t irq;

			if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(*lr);
			if ((irq < 32U) && ((mask & gicv3_bit32(irq)) != 0U)) {
				*lr &= ~ICH_LR_EL2_STATE_PENDING;
				state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
						}
			}
		}
	} else if (gicv3_intid_is_spi(base_irq)) {
		size_t word = gicv3_spi_word(base_irq);

		for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
			struct gicv3_cpuif_state *state =
				&gicv3_cpu_data(gic, index)->cpuif;

			for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
				uint64_t *lr = &state->ich_lr_el2[slot];
				uint32_t irq;
				uint32_t bit_mask;

				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					continue;
				}
				irq = gicv3_lr_vintid(*lr);
				if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
					continue;
				}
				bit_mask = gicv3_bit32(irq - base_irq);
				if ((mask & bit_mask) == 0U) {
					continue;
				}
				*lr &= ~ICH_LR_EL2_STATE_PENDING;
				state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
						}
			}
		}
		gic->spi_pending[word] &= ~mask;
	} else {
		/* Unused INTID range. */
	}
}

void gicv3_clear_active_word_locked(struct gicv3_state *gic, uint32_t cpu,
				    uint32_t base_irq, uint32_t mask)
{
	if (mask == 0U) {
		return;
	}
	if (base_irq < 32U) {
		struct gicv3_cpu_state *cpu_state = gicv3_cpu_data(gic, cpu);
		struct gicv3_cpuif_state *state = &cpu_state->cpuif;

		cpu_state->private.active &= ~mask;
		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];
			uint32_t irq;

			if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				continue;
			}
			irq = gicv3_lr_vintid(*lr);
			if ((irq < 32U) && ((mask & gicv3_bit32(irq)) != 0U)) {
				*lr &= ~ICH_LR_EL2_STATE_ACTIVE;
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
						}
			}
		}
	} else if (gicv3_intid_is_spi(base_irq)) {
		size_t word = gicv3_spi_word(base_irq);

		for (uint32_t index = 0U; (size_t)index < gic->cpu_count; index++) {
			struct gicv3_cpuif_state *state =
				&gicv3_cpu_data(gic, index)->cpuif;

			for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
				uint64_t *lr = &state->ich_lr_el2[slot];
				uint32_t irq;
				uint32_t bit_mask;

				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					continue;
				}
				irq = gicv3_lr_vintid(*lr);
				if ((irq < base_irq) || (irq >= (base_irq + 32U))) {
					continue;
				}
				bit_mask = gicv3_bit32(irq - base_irq);
				if ((mask & bit_mask) == 0U) {
					continue;
				}
				*lr &= ~ICH_LR_EL2_STATE_ACTIVE;
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
						}
			}
		}
		gic->spi_active[word] &= ~mask;
	} else {
		/* Unused INTID range. */
	}
}

uint64_t gicv3_access_mask(size_t size)
{
	return (size == sizeof(uint64_t)) ? UINT64_MAX :
		(BIT64(size * (size_t)8U) - 1ULL);
}

bool gicv3_mmio_access_size_valid(size_t size)
{
	return (size == sizeof(uint8_t)) || (size == sizeof(uint16_t)) ||
	       (size == sizeof(uint32_t)) || (size == sizeof(uint64_t));
}

bool gicv3_reg_word(uint32_t offset, uint32_t base, size_t count,
		    size_t size, size_t *index)
{
	uint32_t relative;

	if ((size != sizeof(uint32_t)) || (offset < base)) {
		return false;
	}

	relative = offset - base;
	if ((relative % (uint32_t)sizeof(uint32_t)) != 0U) {
		return false;
	}

	*index = (size_t)relative / sizeof(uint32_t);
	return *index < count;
}

bool gicv3_priority_read(const uint8_t *priority, size_t count,
			 uint32_t offset, size_t size, uint64_t *value)
{
	uint32_t relative;
	uint64_t data = 0ULL;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICD_IPRIORITYR)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICD_IPRIORITYR;
	if (((size_t)relative >= count) || (size > (count - (size_t)relative))) {
		return false;
	}

	for (size_t index = 0U; index < size; index++) {
		data |= (uint64_t)priority[(size_t)relative + index] <<
			((uint32_t)index * 8U);
	}
	*value = data;

	return true;
}

bool gicv3_priority_write(uint8_t *priority, size_t count,
			  uint32_t offset, size_t size, uint64_t value,
			  uint8_t prio_mask)
{
	uint32_t relative;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICD_IPRIORITYR)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICD_IPRIORITYR;
	if (((size_t)relative >= count) || (size > (count - (size_t)relative))) {
		return false;
	}

	for (size_t index = 0U; index < size; index++) {
		priority[(size_t)relative + index] =
			(uint8_t)(value >> ((uint32_t)index * 8U)) & prio_mask;
	}

	return true;
}

bool gicv3_id_read(uint32_t offset, uint8_t pidr0, uint64_t *value)
{
	static const uint8_t ids[] = {
		0x44U, 0x00U, 0x00U, 0x00U,
		0x92U, 0xb4U, 0x0bU, 0x00U,
		0x0dU, 0xf0U, 0x05U, 0xb1U,
	};
	size_t index;

	if ((offset < GICV3_VIRT_ID_BASE) ||
	    (offset > GICV3_VIRT_ID_LAST) || ((offset & 0x3U) != 0U)) {
		return false;
	}

	index = ((size_t)offset - (size_t)GICV3_VIRT_ID_BASE) / sizeof(uint32_t);
	*value = ids[index];
	if (index == (size_t)GICV3_VIRT_ID_PIDR0_INDEX) {
		*value = pidr0;
	} else if (index == (size_t)GICV3_VIRT_ID_PIDR2_INDEX) {
		*value |= (uint64_t)GICV3_VIRT_ARCH_REVISION << 4U;
	} else {
		/* Keep fixed ID value from table. */
	}

	return true;
}
