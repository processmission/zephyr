---
name: zvisor-arm64-board-bringup
description: >-
  Bring up ZVisor on a new ARM64 board or SoC. Use for EL2 firmware handoff,
  Host and Guest board porting, or debugging hardware-only SMP, timer and
  passthrough failures during first boot.
---
<!--
SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
SPDX-License-Identifier: Apache-2.0
-->

# Bring up an ARM64 ZVisor Host

Work from the Zephyr root in a west workspace. Export `ZEPHYR_BASE="$PWD"`.
Set `BOARD` to the full board target and `APP` to the Host application path.
Record the revision, target, firmware versions and boot command.
Use `doc/services/virtualization/zvisor.rst`
for CPU ownership and `scripts/zvisor/README.rst` for the resource model. Resolve
configuration questions against the current Kconfig and generated images.

## 1. Prove the boot contract

Before advertising EL2 support, check the SoC manual, firmware configuration
and a boot trace or debugger on the target.

- Confirm AArch64 ARMv8-A, Non-secure non-VHE EL2 and 4 KiB translation granules
  for both stages. Capture `CurrentEL` at kernel entry (EL2 reads as `0x8`).
  Check the final U-Boot jump and every PSCI SMC `CPU_ON` secondary entry.
- Inventory MPIDR affinities, GICv3 distributor and redistributor ranges,
  system register CPU interface access (`ICC_SRE_EL2`), virtualization list
  registers (`ICH_VTR_EL2`) and maintenance PPI. Verify the EL2 physical timer
  and virtual timer PPIs and a consistent, nonzero `CNTFRQ_EL0` across cores.
- Mark firmware, bootloader staging buffers, DTB, Host load/entry, usable DRAM
  and peripheral pages on one physical address map. Identify a console that
  can capture the handoff.

Proceed to hardware execution only with a known entry path and disjoint live
regions. If hardware is unavailable, keep build results separate from boot evidence.

## 2. Enable single-core EL2 (`<board>/<soc>/el2`)

Bring up single-core EL2 first before enabling SMP or ZVisor. Follow
`boards/qemu/cortex_a53/` so existing EL1 targets stay untouched.

1. In `boards/<vendor>/<board>/board.yml`, add an `el2` variant under the SoC.
   Add `<board>_<soc>_el2.dts`, `<board>_<soc>_el2.yaml` and
   `<board>_<soc>_el2_defconfig` (see [the board checklist](references/checklist.md#board-variants)).
   Keep `CONFIG_ARM64_KERNEL_EL2=y` and `CONFIG_ARMV8_A_NS=y` in the `el2`
   defconfig without enabling `CONFIG_SMP`.
2. In `boards/<vendor>/<board>/Kconfig`, guard EL2 support per variant:
   `select ARM64_KERNEL_EL2_SUPPORTED if BOARD_<BOARD>_<SOC>_EL2`. Use
   `Kconfig.<board>` for SoC selection.
3. In `dts/arm64/<vendor>/<soc>.dtsi` (or `<board>_<soc>_el2.dts`), encode
   actual MPIDR affinity fields in CPU `reg`, PSCI enable methods with the
   `smc` conduit for EL2, and enabled `arm,gic-v3` with GICD then GICR, four
   interrupt cells and maintenance interrupt at index 0. Order `arm,armv8-timer`
   interrupts as secure physical, non-secure physical, virtual, hypervisor
   physical. Set the board's chosen SRAM and console. Check the Host MMU maps
   GIC and console MMIO as devices.
4. Set the SoC IRQ count in its `soc/<vendor>/.../Kconfig.defconfig*`. Check
   [the board checklist](references/checklist.md) when translating DTS cells,
   choosing defconfig settings or sizing either image for high SPIs.
5. Build and boot `samples/hello_world` and `tests/arch/arm64/arm64_el2` on
   `<board>/<soc>/el2`. Verify `CurrentEL` is EL2, translation tables are
   active, the EL2 timer advances, PSCI version responds and split EOI works.
   A banner alone only proves the console path.

## 3. Enable SMP on EL2 (`<board>/<soc>/smp_el2`)

Add SMP only after single-core `<board>/<soc>/el2` passes on the target.

1. In `boards/<vendor>/<board>/board.yml`, add an `smp_el2` variant under the
   SoC. Add `<board>_<soc>_smp_el2.dts` (include `<board>_<soc>_el2.dts`),
   `<board>_<soc>_smp_el2.yaml` (list `smp` under `supported:`) and
   `<board>_<soc>_smp_el2_defconfig` enabling `CONFIG_SMP=y`,
   `CONFIG_MP_MAX_NUM_CPUS=<N>`, `CONFIG_PM_CPU_OPS=y` and
   `CONFIG_TIMEOUT_64BIT=y` on top of the `el2` defconfig.
2. In `boards/<vendor>/<board>/Kconfig`, add
   `select ARM64_KERNEL_EL2_SUPPORTED if BOARD_<BOARD>_<SOC>_SMP_EL2`.
3. Build and boot `samples/hello_world` and `tests/kernel/smp` on
   `<board>/<soc>/smp_el2`. Confirm every secondary CPU enters at Non-secure
   EL2 through PSCI `CPU_ON`, reports a consistent `CNTFRQ_EL0` and comes
   online before adding ZVisor.

## 4. Enable ZVisor and partition the Host

Build ZVisor on top of the verified `<board>/<soc>/smp_el2` target. Start with
one Guest and keep a Host CPU for diagnostics. Set the Host `prj.conf` from the
checklist. In `boards/<board>_<soc>_smp_el2.overlay` under the Host
application, adapt `samples/subsys/zvisor/passthrough/uart/boards/` or
`samples/subsys/zvisor/multi_vm/boards/` to the physical map.

- Shrink managed SRAM where needed. Reserve private RAM pools under
  `/reserved-memory` with `no-map`. Check Host PA, Guest IPA and size against
  `CONFIG_ARM64_PA_BITS` and `CONFIG_ZVISOR_REGION_ALIGNMENT` (at least 4 KiB).
- Use `dts/bindings/zvisor/zephyr,zvisor{,-vm}.yaml`. Give `/zvisor` cell
  counts 1/0 and each `vm@N` a unique `reg` and explicit address/size counts.
  Pair Guest then Host phandles in `zephyr,zvisor-vcpus` and
  `zephyr,zvisor-memory`. Assign each online physical CPU at most once.
  Select the Guest CPU ID in `zephyr,zvisor-boot-cpu` and private boot RAM
  in `config/zephyr,sram`. Use distinct labels across VMs.
- List the Guest GICv3, timer and PSCI 0.2 HVC nodes in `zephyr,zvisor-virtual`.
  Size virtual GICD at 64 KiB and GICR at 128 KiB per vCPU. Match the Host
  counter frequency and virtual timer INTID.
- For passthrough, prove the device cannot DMA and the entire mapped page is
  exclusive. Disable its Host node and remove Host users. Pair Guest and Host
  devices in `zephyr,zvisor-passthrough` with equal page-aligned window sizes
  and one exclusive level SPI with identical INTID and flags. Supply Guest
  clocks. Reject DMA, IOMMU and shared interrupt dependencies.

Before packaging, account for each CPU, memory range and SPI exactly once
in the ownership map, marking any explicitly shared memory.

### When all CPUs run Guests

Follow `samples/subsys/zvisor/multi_vm`. Disable the shell, deferred logging
and global time slicing. Finish Host work and any manual starts before returning
from `main()`. The system workqueue is drained and plugged. Use Guest counters
or a bounded timer callback to observe progress. Require Host mask zero and
progress on every vCPU. CPU0 still services EL2 deadlines. With spare Host CPUs,
pin additional threads to `zvisor_host_cpu_mask_get()` members before starting them.

## 5. Bind the EL1 payload

Build the Guest for `boards/zvisor/zvisor_vm/`. In `guest/boards/zvisor_vm.overlay`
mirror the VM's native node paths, CPU IDs, timebases, compatible lists, named
register windows, interrupts and chosen RAM. Disable unassigned default devices.
In `guest/prj.conf`, keep XIP and counter programming off. For an SMP Guest,
match `CONFIG_MP_MAX_NUM_CPUS` to the vCPU count and verify PSCI CPU operations.

Wire `sysbuild.cmake` and the Host `CMakeLists.txt` using the
[Sysbuild example](references/checklist.md#sysbuild). Run
`west build -p always --sysbuild -d build/vm -b "$BOARD" "$APP"`.
Check both images' `zephyr/.config` and `zephyr/zephyr.dts`. The Host EDT
excludes VM declarations. Compare `zephyr/zvisor/zephyr.zvisor.dts` and
`zephyr/zvisor/zvisor.json` under the Host image with the map. Require Guest
resource validation and embedding to succeed for every VM, with the payload
and entry inside private executable RAM. Boot the Host image from `domains.yaml`.

## 6. Verify each boundary

Run the [QEMU controls and hardware procedure](references/checklist.md#verification)
in order. On silicon, port the fixtures before running them. Stop at the first
failed boundary and retain its serial log, generated configuration and DTS.

| Stage | Target variant | Evidence to collect |
| --- | --- | --- |
| EL2 boot → `arm64_el2` | `<board>/<soc>/el2` | Current EL, translation, timer scheduling, PSCI version and split EOI checks pass. |
| EL2 + SMP → `kernel/smp` | `<board>/<soc>/smp_el2` | Every secondary CPU enters at EL2 via PSCI `CPU_ON` with consistent `CNTFRQ_EL0` and passes SMP tests. |
| `gic_v3_virt` | `<board>/<soc>/el2` | Pending SPI reaches the CPU interface and completes with correct EOI. |
| `zvisor/vcpu` | `<board>/<soc>/smp_el2` | EL1 entry, HVC return, trapped WFI, Stage-2 fault and FP context tests pass. |
| `vm_runtime` | `<board>/<soc>/smp_el2` | Secondary boots, timer wake, stop, reset and restart pass. |
| `passthrough` | `<board>/<soc>/smp_el2` | Guest receives the owned SPI and receives it again after restart. Polling output alone cannot prove routing. |
| SMP and benchmark | `<board>/<soc>/smp_el2` | Check each vCPU heartbeat, expected Host mask and the selected workload's completion marker. |

Report board, revision, commands, image paths, test results and unverified
stages. Check `zvisor_boot_status_get()` and each VM's state and fault status.
One successful auto-start can coexist with a failed VM.

## Diagnose the first failure

| Symptom | Check |
| --- | --- |
| Silent reset after U-Boot | Inspect `CurrentEL` at the payload entry. If EL1, change the firmware handoff to preserve NS EL2. Check load and link addresses. |
| `ZVISOR` resolves to `n` | Trace `ARCH_SUPPORTS_ZVISOR` through `arch/arm64/core/zvisor/Kconfig`. The Host requires `CONFIG_FPU_SHARING=y` even when the Guest disables FP. |
| Guest creation fails | For `-ENOTSUP` check EL2, CPU PARange and cache maintenance. Check PA width and alignment for invalid mappings. Size `CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES` for roots plus children. |
| Only high SPIs fail | Convert the SPI offset to an INTID and check all three exclusive limits in the checklist. The GIC unit test overrides the production default. |
| One big.LITTLE cluster stalls | Compare full MPIDR affinity with GICR affinity and PSCI targets. Trace `CNTHCTL_EL2` on that CPU through `arch/arm64/core/zvisor/switch.c` (Guest `EL1PCTEN`, Host restore). |
| Only secondaries lose PPIs | Trace `K_SMP_CPU_INIT(zvisor_arch_secondary_cpu_init)` in `subsys/zvisor/arch/arm64/arm64.c` before scheduling. Check banked maintenance and timer priorities and enables on each redistributor. |
| UART garbles after handoff | Stop Host writers, drain TX through transmitter empty, then verify DesignWare BUSY is clear before changing LCR or divisors. Check LCR readback, clock, baud and register stride. |
