/*
 * Board config for the Qualcomm Snapdragon 835 variant of the Samsung Galaxy
 * S8 (SM-G9500, "dreamqlte", MSM8998).  Kryo 280 = Cortex-A73 + Cortex-A53,
 * ARMv8.0, 4 KiB hardware pages, GICv3.  Reuses the SoC-neutral SWEET
 * (Qualcomm) platform path, with board-local 4 KiB / framebuffer constants.
 */

#ifndef _PEXPERT_ARM64_DREAMQLTE_H
#define _PEXPERT_ARM64_DREAMQLTE_H

#define NO_MONITOR                1
#define NO_ECORE                  1

#define DREAMQLTE                 1
#define SWEET                     1

#define SWEET_SMP_MAX_CPUS         8

#define ARM_ARCH_TIMER
#define __ARM_ARCH__              8
#define __ARM_VMSA__              8
#define __ARM_VFP__               4
#define __ARM_COHERENT_CACHE__    1
#define __ARM_DEBUG__             7
#define __ARM_ENABLE_SWAP__       1
#define __ARM_V8_CRYPTO_EXTENSIONS__ 1
#define __ARM_PAN_AVAILABLE__     0

#define HAS_GIC_V3                1

/* Framebuffer handed over by the HackiOS UEFI loader. */
#define DREAMQLTE_FB_PHYS         0x9d400000
#define DREAMQLTE_FB_WIDTH        1440
#define DREAMQLTE_FB_HEIGHT       2960
#define DREAMQLTE_FB_STRIDE       5760      /* bytes per row */
#define DREAMQLTE_FB_2M_BLOCKS    9         /* 1440*2960*4 bytes */

/* UEFI loader enters the kernel on the boot CPU with MPIDR 0. */
#define DREAMQLTE_BOOT_MPIDR      0
/* SweetCPU.cpp still spells the boot MPIDR check with the A5 macro. */
#define A5_BOOT_MPIDR             0

#ifndef ASSEMBLER
#define PLATFORM_PANIC_LOG_DISABLED
#endif /* ! ASSEMBLER */

/* Qualcomm numbers architected timer PPIs 1/2/3/0: virt timer = 16+3. */
#define SWEET_VTIMER_INTID        19
#define SWEET_IPI_SGI             1

#define GIC_SPURIOUS_IRQ          1023

#define GICR_PE_SIZE              0x20000

#define GICD_CTLR                 0x0
#define GICD_CTLR_ENABLEGRP1      0x1
#define GICD_CTLR_ENABLEGRP1A     0x2
#define GICD_CTLR_ARE_NS          0x10
#define GICD_CTLR_RWP             0x80000000

#define GICR_TYPER                              0x08
#define GICR_WAKER                              0x14
#define GICR_IGROUPR0                           0x10080
#define GICR_ISENABLER0                         0x10100
#define GICR_IPRIORITYR0                        0x10400

#define GICR_TYPER_AFFINITY_VALUE_SHIFT         32
#define GICR_TYPER_LAST                         0x10

#define GICR_WAKER_PROCESSORSLEEP               0x2
#define GICR_WAKER_CHILDRENASLEEP               0x4

#define ICC_CTLR_EOIMODE                        0x2
#define ICC_SRE_SRE                             0x1

#endif /* ! _PEXPERT_ARM64_DREAMQLTE_H */