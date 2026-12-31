/* Samsung Galaxy A5 (2016), SM-A510F: Exynos 7580, Cortex-A53. */
#ifndef _PEXPERT_ARM64_A5XELTE_H
#define _PEXPERT_ARM64_A5XELTE_H

#define NO_MONITOR                    1
#define NO_ECORE                      1

#define A5XELTE                       1
/* Reuse donor's SoC-neutral early services until their guards are renamed. */
#define SWEET                         1
#define SWEET_SMP_MAX_CPUS            8

#define ARM_ARCH_TIMER
#define __ARM_ARCH__                  8
#define __ARM_VMSA__                  8
#define __ARM_VFP__                   4
#define __ARM_COHERENT_CACHE__        1
#define __ARM_DEBUG__                 7
#define __ARM_ENABLE_SWAP__           1
#define __ARM_V8_CRYPTO_EXTENSIONS__  1
#define __ARM_PAN_AVAILABLE__         0

/* Exynos7580 has a GICv2 distributor and CPU interface, not GICv3. */
#define HAS_GIC_V3                    0
#define A5XELTE_VTIMER_INTID         27

/*
 * Samsung Galaxy S8 (SM-G950F, dreamlte, Exynos 8895) build of this port.
 * Same Samsung S-Boot handoff, GIC-400, 26 MHz timer and Cortex-A53 boot
 * cluster as the A5; the board facts that differ are below.
 */
#define DREAMLTE                      1
#if defined(DREAMLTE)
#define A5_FB_PHYS                    0xcc000000  /* s3cfb.bootloaderfb */
#define A5_FB_WIDTH                   1440
#define A5_FB_HEIGHT                  2960
#define A5_FB_STRIDE                  5760        /* bytes per row */
#define A5_FB_2M_BLOCKS               9           /* 1440*2960*4 bytes */
#define A5_ENTRY_MARKER_PHYS          0x920ff000  /* slot in the loader's pstore text */
#define A5_BOOT_MPIDR                 0x100       /* first Cortex-A53 */
#define A5_KEYS_DEFAULT               1           /* S8 keys: GPA0/GPA2 */
#define A5_TOUCH_DEFAULT              0           /* A5 ZT7538 path absent */
#define A5_KLOG_PHYS                  0x92180000  /* TWRP ramoops pmsg zone */
#define A5_KLOG_SIZE                  0x80000
/* Samsung's S8 kernel DT: arch timer "use-physical-timer". The EL1
 * virtual timer is not usable on the secondary cores (boot 22/24: 4
 * CPUs up, then sleeping threads and workqueue threads never ran).
 * Use the non-secure physical timer, PPI 14 = INTID 30. */
#define A5_USE_PHYS_TIMER             1
#undef A5XELTE_VTIMER_INTID
#define A5XELTE_VTIMER_INTID         30
#else
#define A5_FB_PHYS                    0x67000000
#define A5_FB_WIDTH                   1080
#define A5_FB_HEIGHT                  1920
#define A5_FB_STRIDE                  4320
#define A5_FB_2M_BLOCKS               5
#define A5_ENTRY_MARKER_PHYS          0x469ff100
#define A5_BOOT_MPIDR                 0
#define A5_KEYS_DEFAULT               1
#define A5_TOUCH_DEFAULT              1
#endif

#ifndef ASSEMBLER
#define PLATFORM_PANIC_LOG_DISABLED
#endif

#endif /* _PEXPERT_ARM64_A5XELTE_H */
