# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_include_directories(
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/arm64/include
  ${ZEPHYR_BASE}/arch/arm64/core
)
zephyr_library_sources(
  arm64.c
  virq.c
  trap.c
  mmio.c
  psci.c
)
