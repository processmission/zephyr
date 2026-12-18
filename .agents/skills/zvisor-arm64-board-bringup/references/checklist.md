<!--
SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
SPDX-License-Identifier: Apache-2.0
-->

# Board checklist

## Board variants

Follow `boards/qemu/cortex_a53/` when porting a new ARM64 board so EL1 targets
stay intact and bring-up progresses in three stages: single-core EL2 (`el2`),
SMP on EL2 (`smp_el2`), and then ZVisor on `smp_el2`.

Register both variants in `boards/<vendor>/<board>/board.yml`:

```yaml
board:
  name: <board>
  full_name: <Board Full Name>
  vendor: <vendor>
  socs:
  - name: <soc>
    variants:
    - name: smp
    - name: el2
    - name: smp_el2
```

Select `ARM64_KERNEL_EL2_SUPPORTED` per variant in
`boards/<vendor>/<board>/Kconfig`:

```kconfig
config BOARD_<BOARD>
	select ARM64_KERNEL_EL2_SUPPORTED if BOARD_<BOARD>_<SOC>_EL2
	select ARM64_KERNEL_EL2_SUPPORTED if BOARD_<BOARD>_<SOC>_SMP_EL2
```

Add the six variant files alongside the base EL1 board files:

| Stage | Files | Key settings |
| --- | --- | --- |
| 1. UP EL2 | `<board>_<soc>_el2.dts`, `<board>_<soc>_el2.yaml`, `<board>_<soc>_el2_defconfig` | Include base `.dts`; set `&{/psci} { method = "smc"; };` and GICv3 maintenance PPI; set `CONFIG_ARM64_KERNEL_EL2=y` and `CONFIG_ARMV8_A_NS=y`; keep `CONFIG_SMP` off. |
| 2. SMP EL2 | `<board>_<soc>_smp_el2.dts`, `<board>_<soc>_smp_el2.yaml`, `<board>_<soc>_smp_el2_defconfig` | `#include "<board>_<soc>_el2.dts"`; list `smp` in `supported:`; add `CONFIG_SMP=y`, `CONFIG_MP_MAX_NUM_CPUS=<N>`, `CONFIG_PM_CPU_OPS=y`, `CONFIG_TIMEOUT_64BIT=y`. |
| 3. ZVisor | App `prj.conf` + `boards/<board>_<soc>_smp_el2.overlay` + `sysbuild.cmake` | Enable `CONFIG_ZVISOR=y`, `CONFIG_FPU=y`, `CONFIG_FPU_SHARING=y`, `CONFIG_SCHED_CPU_MASK=y`, `CONFIG_SCHED_CPU_MASK_PIN_ONLY=y`, `CONFIG_TIMESLICING=n`. |

## Separate physical and virtual resources

Compare `dts/arm64/rockchip/rk3588.dtsi`, `boards/radxa/common/rk3588_rock_5b_common.dtsi`
and `dts/arm64/qemu/qemu-virt-a53.dtsi`. Values below are examples, in bytes.

| Host | ROCK 5B+ | QEMU Cortex-A53 |
| --- | --- | --- |
| Target | `rock_5b_plus/rk3588/smp` | `qemu_cortex_a53/qemu_cortex_a53/smp_el2` |
| MPIDR affinities | A55 `0x000..0x300`, A76 `0x400..0x700`, step `0x100` | `0, 1` before overlays |
| GICD base / size | `0xfe600000 / 0x10000` | `0x08000000 / 0x10000` |
| GICR base / size | `0xfe680000 / 0x100000` | `0x080a0000 / 0xf60000` |
| 128 MiB managed memory | `&dram` at `0x10000000`, 1/1 cells | `&sram0` at `0x40000000`, 2/2 cells |
| Counter | 24 MHz | 62.5 MHz |

The ROCK 5B+ in-tree board currently defines only the `smp` variant and relies
on an external module to supply the EL2 Kconfig contract and maintenance PPI;
for new board ports, add dedicated `el2` and `smp_el2` variants as shown above.
QEMU's `board.cmake` enables virtualization, and its EL2 DTS changes PSCI from
HVC to SMC. Its single-security-state GIC default is specific to that firmware
setup.

For the ROCK layout, the following overlay fragment leaves 112 MiB for the
Host and reserves 2 MiB for VM0. Verify PPI 9 (INTID 25) on the actual GIC.
Both timer lists use PPI offsets 13, 14, 11 and 10, giving virtual INTID 27
and hypervisor physical INTID 26.

```dts
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>

&dram { reg = <0x10000000 0x07000000>; };
&gic { interrupts = <GIC_PPI 9 IRQ_TYPE_LEVEL IRQ_DEFAULT_PRIORITY>; };

/ {
    reserved-memory {
        #address-cells = <1>;
        #size-cells = <1>;
        ranges;

        host_vm0_ram: memory@17000000 {
            reg = <0x17000000 0x00200000>;
            no-map;
        };
    };
};
```

Keep the `vm@0` Guest RAM at GPA `0x40000000` for the stock `zvisor_vm` layout.
Inside that node, adapt the UART sample's mappings to the ROCK labels.

```dts
zephyr,zvisor-vcpus = <&vm0_cpu0 &a55_cpu1>;
zephyr,zvisor-boot-cpu = <0>;
zephyr,zvisor-memory = <&vm0_ram &host_vm0_ram>;
zephyr,zvisor-virtual = <&vm0_gic &vm0_timer &vm0_psci>;
```

Set `timebase-frequency = <24000000>` on the VM and Guest board CPU nodes
and their `cpus` parents. For a console-free Guest, disable `&uart0` and remove
its chosen references in the Guest overlay. For UART2 passthrough, add
`zephyr,zvisor-passthrough = <&vm0_uart &uart2>` and disable Host UART2,
including console, shell and log users. RK3588 describes only `0x100` bytes
at `0xfeb50000`. Verify ownership before mapping the full `0x1000` on both
sides. Replace the PL011 description in both Guest views with the actual
NS16550/DesignWare compatible list, stride (`reg-shift = <2>`), clock,
1,500,000 baud and level SPI 333. Preserve pinmux and clock setup at handoff.

## Kconfig

Use the platform's actual CPU count in the SMP variant defconfig. This
two-CPU example leaves one CPU for Host services.

```ini
CONFIG_ARMV8_A_NS=y
CONFIG_ARM64_KERNEL_EL2=y
CONFIG_ARM_ARCH_TIMER=y
CONFIG_CACHE_MANAGEMENT=y
CONFIG_SMP=y
CONFIG_MP_MAX_NUM_CPUS=2
CONFIG_PM_CPU_OPS=y
CONFIG_TIMEOUT_64BIT=y
```

Add the following in the Host application's `prj.conf`.

```ini
CONFIG_FPU=y
CONFIG_FPU_SHARING=y
CONFIG_SCHED_CPU_MASK=y
CONFIG_SCHED_CPU_MASK_PIN_ONLY=y
CONFIG_TIMESLICING=n
CONFIG_ZVISOR=y
```

Verify the resolved Host `.config` against `arch/arm64/core/{,zvisor/}Kconfig`
and `subsys/zvisor/{,arch/arm64/}Kconfig`. Check `ARM_MMU`, `ARM64_PAGE_SIZE_4KB`,
`MMU_PAGE_SIZE=0x1000`, `DCACHE`, `PM_CPU_OPS_PSCI`, `GEN_SW_ISR_TABLE`,
`MULTITHREADING` and positive `NUM_PREEMPT_PRIORITIES`. Leave `USERSPACE`,
`ARM64_SVE`, `ARM_PAC` and `ARM_BTI` off. DTS enables `GIC_V3`. Expect
`ZVISOR_ARM64`, `ARM64_VCPU`, `ARM64_STAGE2`, `ARM64_VTIMER`,
`GIC_V3_EOI_MODE` and `GIC_V3_VIRT` to resolve to `y`.

For every owned SPI, require `INTID = 32 + offset` in 32–1019 and strictly
below Host and Guest `CONFIG_NUM_IRQS` and Host `CONFIG_GIC_V3_VIRT_MAX_INTID`.
The latter defaults to 256 for up to 256 IRQs, 512 for 257–512, and 1024
above 512. Overrides must be multiples of 32 in 64–1024. See
`drivers/interrupt_controller/Kconfig.gicv3_virt`.

RK3588 UART2 needs INTID 365. Host 508 gives a virtual limit of 512.
`soc/zvisor/Kconfig.defconfig` defaults the Guest to 220. Provide a scoped
Guest Kconfig default or prompt for the hidden `NUM_IRQS` symbol and verify
the resulting value (for example 508). Increasing the Host limit alone
leaves the Guest unable to handle that SPI.

## Sysbuild

For one VM, edit the Host application's `sysbuild.cmake`. Substitute the
actual overlay filename. Share an image via `VM_IDS 0 1` only for matching
Guest layouts.

```cmake
include(${ZEPHYR_BASE}/cmake/modules/zvisor_sysbuild.cmake)
zvisor_sysbuild_watch_dts(INPUTS "${APP_DIR}/boards/rock_5b_plus_rk3588_smp.overlay")
zvisor_sysbuild_add_guest(
  APPLICATION zvisor_guest
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm
  VM_IDS 0
)
```

After Zephyr creates `app` in the Host `CMakeLists.txt`, bind the image.

```cmake
include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)
zvisor_bind_sysbuild_guests(TARGET app)
```

## Verification

Run the in-tree controls from the Zephyr root. The first two suites target
the UP EL2 variant. The others target SMP EL2. Check each selected scenario
in `twister.json` and its `handler.log`. A filtered scenario gives no evidence.

```sh
export ZEPHYR_BASE="$PWD"
west twister -i -j 4 -O build/zvisor-controls \
  -p qemu_cortex_a53/qemu_cortex_a53/el2 \
  -p qemu_cortex_a53/qemu_cortex_a53/smp_el2 \
  -T tests/arch/arm64/arm64_el2 \
  -T tests/drivers/interrupt_controller/gic_v3_virt \
  -T tests/arch/arm64/zvisor/vcpu \
  -T tests/subsys/zvisor/vm_runtime \
  -T tests/subsys/zvisor/passthrough \
  -T samples/subsys/zvisor/multi_vm
```

For silicon, use a board-specific build for each stage. These `tests.yaml`
files allow QEMU only. Audit fixed addresses, test IRQs and fixture assumptions
before enabling another platform. The GIC test programs physical INTID 64
and sets the virtual limit to 1024. Use an unclaimed test interrupt.
`vm_runtime` needs three CPUs and its assembly mailbox layout.
`passthrough` exercises a PL031 RTC. Port the interrupt source and Guest
driver together if the hardware differs.

For a ROCK build control, point `CASES` at a compatible external `zvisor_cases`
module. Its Kconfig supplies the EL2 contract and Guest IRQ override. Its
`conf/guest_rock5b.conf` enables the Guest MMU so RAM has Normal memory
attributes for unaligned accesses. Check for `Hello World! zvisor_vm` on UART2.

```sh
west build --sysbuild -b rock_5b_plus/rk3588/smp -d build/rock \
  "$CASES/cases/smoke/hello_world" -- -DEXTRA_ZEPHYR_MODULES="$CASES"
```

For the new board, adapt the external board profiles and verify the benchmark
module is present. In `cases/zvisor_bench/tests.yaml`,
`zvisor.zvisor_bench.smp_guest` uses `2vcpu_smp` and the benchmark module's
`suites/smp_guest/payload`. Build the scenario with its declared arguments.
For zero Host CPUs also run `cases/all_cpus` with native and trapped WFI.

Use `rboard list` and `rboard status "$DUT"` to select a free matching board.
Set `IMAGE` to the Host artifact packaged for that lab's flash rule. For a
legacy ROCK U-Boot path, check the load/entry address and DTB procedure in
`boards/radxa/rock_5b_plus/doc/index.rst`. Verify the rule preserves EL2.

```sh
rboard run "$DUT" "$IMAGE" --boot-expect "SMP_GUEST BENCHMARK COMPLETE" --timeout 180
```

Capture the serial log and check the full ordered benchmark output including
`B,1,` and `SMP,smp.alu_2vcpu,`. Use `ALL_CPUS_PASS` for the external reset
cases. The in-tree `multi_vm` default expects `Host CPU mask: 0x0` and
`ZVisor SMP sample ready: 2 VMs, 4 vCPUs`. Confirm the lab reservation was released.
