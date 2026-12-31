/*
 * Shared IOCPU bring-up from the SWEET donor. A5XELTE currently selects
 * all eight Cortex-A53 cores in two Exynos7580 clusters via PSCI.
 * GICv2 SGI routing is board-specific; suspend remains disabled.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#if defined(DREAMLTE)
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#endif

extern "C" void sweet_secondary_entry(void);
#if defined(DREAMQLTE)
extern "C" void sweet_probe_block(unsigned int slot, uint32_t color);
#endif
extern "C" boolean_t sweet_cpu_signal_is_enabled(unsigned int cpu);
extern "C" void sweet_gic_diag(uint64_t *o);
extern "C" volatile uint64_t sweet_irq_count, sweet_sgi_count, sweet_timer_count;
#if defined(A5XELTE)
extern "C" void a5xelte_send_self_ipi(void);
extern "C" void a5xelte_send_ipi(unsigned int logical);
extern "C" void a5xelte_gic_diagnostics(unsigned int logical, const char *stage);
#define CPU_PORT_NAME "A5XELTE"
#else
#define CPU_PORT_NAME "SWEET"
#endif
#if defined(DREAMQLTE)
static inline bool
sweet_is_boot_mpidr(void)
{
	uint64_t m = __builtin_arm_rsr64("MPIDR_EL1");
	return ((m & 0xffULL) == 0 && ((m >> 8) & 0xffULL) == 0);
}
#define SWEET_LOG_CPU0(...) do { if (getCPUNumber() == 0 && sweet_is_boot_mpidr()) { IOLog(__VA_ARGS__); } } while (0)
#else
#define SWEET_LOG_CPU0(...) IOLog(__VA_ARGS__)
#endif

class SweetCPU;
static SweetCPU *sweet_cpus[MAX_CPUS];
static uint32_t sweet_cpus_registered;

/* SMCCC 1.0: x0 is the signed PSCI result; do not assume x1-x17 survive. */
static int32_t
sweet_psci_cpu_on(uint64_t target, uint64_t entry, uint64_t context)
{
	register uint64_t x0 __asm__("x0") = 0xC4000003ULL;
	register uint64_t x1 __asm__("x1") = target;
	register uint64_t x2 __asm__("x2") = entry;
	register uint64_t x3 __asm__("x3") = context;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "cc", "memory");
	return (int32_t)x0;
}

class SweetCPU : public IOCPU {
	OSDeclareDefaultStructors(SweetCPU);
	const OSSymbol *cpuName = NULL;
	uint32_t initialized = 0; /* release/acquire publication after initCPU sends SGI */

public:
	static void startAll(void *arg, wait_result_t result);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	void haltCPU(void) APPLE_KEXT_OVERRIDE;
	void signalCPU(IOCPU *target) APPLE_KEXT_OVERRIDE;
	const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetCPU, IOCPU);

bool
SweetCPU::start(IOService *provider)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	OSNumber *logical = OSDynamicCast(OSNumber, provider->getProperty("logical-cpu-id"));
	OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));

	if (logical == NULL || reg == NULL || reg->getLength() != sizeof(uint32_t) ||
	    logical->unsigned32BitValue() >= topology->num_cpus) {
		return false;
	}
	const ml_topology_cpu_t *cpu = &topology->cpus[logical->unsigned32BitValue()];
	if (*(const uint32_t *)reg->getBytesNoCopy() != cpu->phys_id) {
		return false;
	}
#if defined(A5XELTE) || defined(DREAMQLTE)
	/* Linux's Exynos7580 DT: logical 0..3 = MPIDR 0..3;
	 * logical 4..7 = MPIDR 0x100..0x103. */
#if defined(DREAMLTE)
	/* Exynos 8895: logical 0..3 = A53 MPIDR 0x100..0x103 (boot cluster);
	 * logical 4..7 = Mongoose M2 MPIDR 0..3. */
	uint32_t expected_mpidr = cpu->cpu_id < 4 ? 0x100U + cpu->cpu_id :
	    cpu->cpu_id - 4;
#else
	uint32_t expected_mpidr = cpu->cpu_id < 4 ? cpu->cpu_id :
	    0x100U + cpu->cpu_id - 4;
#endif
	if (cpu->phys_id != expected_mpidr ||
	    topology->num_cpus > SWEET_SMP_MAX_CPUS) {
		panic(CPU_PORT_NAME " CPU: unsupported topology cpu=%u mpidr=0x%x count=%u",
		    cpu->cpu_id, cpu->phys_id, topology->num_cpus);
	}
#else
	/* SWEET MPIDR Aff1 = core: 0x000-0x500 A55, 0x600/0x700 A76. */
	if (cpu->phys_id > 0x700 || (cpu->phys_id & 0xff) != 0 ||
	    topology->num_cpus > SWEET_SMP_MAX_CPUS) {
		panic(CPU_PORT_NAME " CPU: invalid topology cpu=%u mpidr=0x%x count=%u",
		    cpu->cpu_id, cpu->phys_id, topology->num_cpus);
	}
#endif
	if (!IOCPU::start(provider)) {
		return false;
	}
#if defined(A5XELTE)
	cpuName = OSSymbol::withCStringNoCopy("Cortex-A53");
#else
	cpuName = OSSymbol::withCStringNoCopy("Kryo 470");
#endif
	if (cpuName == NULL) {
		return false;
	}
	setCPUNumber(cpu->cpu_id);

	ml_processor_info_t info = {};
	info.cpu_id = reinterpret_cast<cpu_id_t>(this);
	info.phys_id = cpu->phys_id;
	info.log_id = cpu->cpu_id;
#if defined(DREAMQLTE)
	/*
	 * CONFIG_SCHED_CLUTCH (non-edge) assumes a single pset/cluster and
	 * hardcodes &pset0 in its hierarchy asserts/accounting.  Keep all
	 * logical CPUs in pset0 even though the ADT exposes two MPIDR clusters.
	 */
	info.cluster_id = 0;
#else
	info.cluster_id = cpu->cluster_id;
#endif
	info.cluster_type = cpu->cluster_type;
	info.l2_cache_id = cpu->l2_cache_id;
	info.l2_cache_size = cpu->l2_cache_size;
	info.l3_cache_id = cpu->l3_cache_id;
	info.l3_cache_size = cpu->l3_cache_size;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	kern_return_t result = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler);
	if (result != KERN_SUCCESS) {
		panic(CPU_PORT_NAME " CPU: ml_processor_register failed: %d", result);
	}
	if (pmi_handler != NULL) {
		panic(CPU_PORT_NAME " CPU: PMI routing is not implemented");
	}

	registerService();
	__atomic_store_n(&sweet_cpus[cpu->cpu_id], this, __ATOMIC_RELEASE);
	__atomic_add_fetch(&sweet_cpus_registered, 1, __ATOMIC_ACQ_REL);
	if (cpu == topology->boot_cpu) {
		thread_t thread;
		result = kernel_thread_start(&SweetCPU::startAll, NULL, &thread);
		if (result != KERN_SUCCESS) {
			panic(CPU_PORT_NAME " CPU: cannot create startup thread: %d", result);
		}
		thread_deallocate(thread);
	}
	return true;
}

/* Do not wait in a nub's start(): matching can be asynchronous or serialized. */
void
SweetCPU::startAll(void *arg __unused, wait_result_t result __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t requested = 1;
	PE_parse_boot_argn("cpus", &requested, sizeof(requested));
	IOLog(CPU_PORT_NAME " CPU: requested=%u selected=%u (limit=%u) registered=%u\n",
	    requested, topology->num_cpus, SWEET_SMP_MAX_CPUS,
	    __atomic_load_n(&sweet_cpus_registered, __ATOMIC_ACQUIRE));

	uint64_t deadline;
	nanoseconds_to_deadline(10 * NSEC_PER_SEC, &deadline);
	while (__atomic_load_n(&sweet_cpus_registered, __ATOMIC_ACQUIRE) != topology->num_cpus) {
		IOLog(CPU_PORT_NAME " CPU: waiting for registrations (%u/%u)\n",
		    __atomic_load_n(&sweet_cpus_registered, __ATOMIC_ACQUIRE), topology->num_cpus);
		if (mach_absolute_time() > deadline) {
			for (unsigned int i = 0; i < topology->num_cpus; i++) {
				if (__atomic_load_n(&sweet_cpus[i], __ATOMIC_ACQUIRE) == NULL) {
					IOLog(CPU_PORT_NAME " CPU: cpu=%u NOT registered (IOKit matching timeout)\n", i);
				}
			}
			panic(CPU_PORT_NAME " CPU: CPU registration timeout");
		}
		for (volatile int spin = 0; spin < 1000000; spin++) {
		}
	}
	/* The ADT describes logical CPU 0 as the boot CPU. */
	if (topology->boot_cpu->cpu_id != 0 || topology->boot_cpu->phys_id != A5_BOOT_MPIDR) {
		panic(CPU_PORT_NAME " CPU: expected boot MPIDR %#x and logical CPU 0", A5_BOOT_MPIDR);
	}
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		SweetCPU *cpu = __atomic_load_n(&sweet_cpus[i], __ATOMIC_ACQUIRE);
		IOLog(CPU_PORT_NAME " CPU: cpu=%u calling processor_start(%p)\n", i, cpu->machProcessor);
#if defined(DREAMQLTE)
		if (i == 1) {
			sweet_probe_block(0, 0xffff8000u);
		}
#endif
		kern_return_t kr = processor_start(cpu->machProcessor);
#if defined(DREAMQLTE)
		if (i == 1) {
			extern volatile int sweet_console_probe_active;
			sweet_console_probe_active = 1;
			sweet_probe_block(1, 0xffff8000u);
		}
#endif
		IOLog(CPU_PORT_NAME " CPU: cpu=%u processor_start returned %d\n", i, kr);
#if defined(DREAMQLTE)
		if (i == 1) {
			sweet_probe_block(2, 0xffff8000u);
		}
#endif
		if (kr != KERN_SUCCESS) {
			panic(CPU_PORT_NAME " CPU: cpu=%u processor_start failed: %d", i, kr);
		}
		IOLog(CPU_PORT_NAME " CPU: cpu=%u diag init=%u sigOK=%u daif=%#llx sre=%#llx pmr=%#llx grp1=%#llx\n",
		    i, (unsigned)__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE),
		    (unsigned)sweet_cpu_signal_is_enabled(i),
		    __builtin_arm_rsr64("DAIF"),
		    __builtin_arm_rsr64("ICC_SRE_EL1"),
		    __builtin_arm_rsr64("ICC_PMR_EL1"),
		    __builtin_arm_rsr64("ICC_IGRPEN1_EL1"));
#if defined(DREAMQLTE)
		if (i == 1) {
			sweet_probe_block(3, 0xffff8000u);
		}
#endif
		ml_set_interrupts_enabled(TRUE);
		__builtin_arm_isb(ISB_SY);
		IOLog(CPU_PORT_NAME " CPU: cpu=%u after IRQ unmask init=%u sigOK=%u daif=%#llx\n",
		    i, (unsigned)__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE),
		    (unsigned)sweet_cpu_signal_is_enabled(i),
		    __builtin_arm_rsr64("DAIF"));
#if defined(DREAMQLTE)
		if (i == 1) {
			sweet_probe_block(4, 0xffff8000u);
		}
#endif
		/* processor_start() is asynchronous for secondaries in this XNU. */
		nanoseconds_to_deadline(2 * NSEC_PER_SEC, &deadline);
		while (__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) == 0 ||
		    !sweet_cpu_signal_is_enabled(i)) {
			if (mach_absolute_time() > deadline) {
				IOLog(CPU_PORT_NAME " CPU: cpu=%u mpidr=0x%x NOT alive after 10s init=%u sigOK=%u daif=%#llx sre=%#llx pmr=%#llx grp1=%#llx\n",
				    i, topology->cpus[i].phys_id,
				    (unsigned)__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE),
				    (unsigned)sweet_cpu_signal_is_enabled(i),
				    __builtin_arm_rsr64("DAIF"),
				    __builtin_arm_rsr64("ICC_SRE_EL1"),
				    __builtin_arm_rsr64("ICC_PMR_EL1"),
				    __builtin_arm_rsr64("ICC_IGRPEN1_EL1"));
				IOLog(CPU_PORT_NAME " CPU: DIAG-STOP cpu=%u init=%u sigOK=%u daif=%#llx sre=%#llx pmr=%#llx grp1=%#llx hppir1=%#llx irq=%llu sgi=%llu tmr=%llu\n",
				    i,
				    (unsigned)__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE),
				    (unsigned)sweet_cpu_signal_is_enabled(i),
				    __builtin_arm_rsr64("DAIF"),
				    __builtin_arm_rsr64("ICC_SRE_EL1"),
				    __builtin_arm_rsr64("ICC_PMR_EL1"),
				    __builtin_arm_rsr64("ICC_IGRPEN1_EL1"),
				    __builtin_arm_rsr64("ICC_HPPIR1_EL1"),
				    sweet_irq_count, sweet_sgi_count, sweet_timer_count);
				uint64_t gd[14];
				sweet_gic_diag(gd);
				IOLog(CPU_PORT_NAME " CPU: GIC1 ctlr=%#llx gicd=%#llx gicr=%#llx pe=%#llx waker=%#llx typer=%#llx\n",
				    gd[0], gd[1], gd[2], gd[3], gd[4], gd[5]);
				IOLog(CPU_PORT_NAME " CPU: GIC2 igroupr0=%#llx isenabler0=%#llx ispendr0=%#llx hppir1=%#llx rpr=%#llx iccctlr=%#llx pmr=%#llx grp1=%#llx\n",
				    gd[6], gd[7], gd[8], gd[9], gd[10], gd[11], gd[12], gd[13]);
				/* Re-assert distributor + SGI1 enable and retry self-SGI. */
				{
					vm_offset_t gd_map = (vm_offset_t)gd[1];
					vm_offset_t gr_map = (vm_offset_t)gd[2];
					uint32_t ctlr = *(volatile uint32_t *)gd_map;
					*(volatile uint32_t *)gd_map = ctlr | 0x13U;
					__builtin_arm_dsb(DSB_SY);
					*(volatile uint32_t *)((vm_offset_t)gd[3] + GICR_IGROUPR0) = 0xFFFFFFFFU;
					*(volatile uint32_t *)((vm_offset_t)gd[3] + GICR_ISENABLER0) = (1U << 19) | (1U << 1);
					__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);
					__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
					__builtin_arm_dsb(DSB_SY);
					__builtin_arm_isb(ISB_SY);
					IOLog(CPU_PORT_NAME " CPU: GIC3 ctlr=%#x waker=%#x isen=%#x\n",
					    *(volatile uint32_t *)gd_map,
					    *(volatile uint32_t *)((vm_offset_t)gd[3] + GICR_WAKER),
					    *(volatile uint32_t *)((vm_offset_t)gd[3] + GICR_ISENABLER0));
					cpu->signalCPU(cpu);
					for (volatile int spin = 0; spin < 5000000; spin++) {
					}
					IOLog(CPU_PORT_NAME " CPU: GIC4 after retry sigOK=%u hppir1=%#llx isp=%#x irq=%llu sgi=%llu\n",
					    (unsigned)sweet_cpu_signal_is_enabled(i),
					    __builtin_arm_rsr64("ICC_HPPIR1_EL1"),
					    *(volatile uint32_t *)((vm_offset_t)gd[3] + 0x10200),
					    sweet_irq_count, sweet_sgi_count);
					/* Direct software-pending test if SGI1R did not land. */
					if (!sweet_cpu_signal_is_enabled(i)) {
						*(volatile uint32_t *)((vm_offset_t)gd[3] + 0x10200) = (1U << 1);
						__builtin_arm_dsb(DSB_SY);
						__builtin_arm_isb(ISB_SY);
						for (volatile int spin = 0; spin < 5000000; spin++) {
						}
						IOLog(CPU_PORT_NAME " CPU: GIC5 after pend sigOK=%u hppir1=%#llx isp=%#x irq=%llu sgi=%llu\n",
						    (unsigned)sweet_cpu_signal_is_enabled(i),
						    __builtin_arm_rsr64("ICC_HPPIR1_EL1"),
						    *(volatile uint32_t *)((vm_offset_t)gd[3] + 0x10200),
						    sweet_irq_count, sweet_sgi_count);
					}
				}
				if (sweet_cpu_signal_is_enabled(i)) {
					IOLog(CPU_PORT_NAME " CPU: cpu=%u recovered SGI1 after retry\n", i);
					continue;
				}
				for (;;) {
					__asm__ volatile("wfi");
				}
			}
			for (volatile int spin = 0; spin < 1000000; spin++) {
			}
		}
#if defined(DREAMQLTE)
		if (i == 1) {
			sweet_probe_block(5, 0xffff8000u);
		}
#endif
		IOLog(CPU_PORT_NAME " CPU: cpu=%u mpidr=0x%x came alive; SGI1 OK\n",
		    i, topology->cpus[i].phys_id);
#if defined(DREAMQLTE)
		if (i == 1) {
			sweet_probe_block(6, 0xffff8000u);
		}
#endif
	}
#if defined(DREAMQLTE)
	sweet_probe_block(7, 0xffff8000u);
#endif
	/* Publish exactly once, after every selected CPU has completed initCPU(). */
	IOLog(CPU_PORT_NAME " CPU: calling ml_cpu_init_completed\n");
	ml_cpu_init_completed();
	IOLog(CPU_PORT_NAME " CPU: ml_cpu_init_completed done; cpusRunning\n");
	__atomic_load_n(&sweet_cpus[topology->boot_cpu->cpu_id], __ATOMIC_ACQUIRE)->cpusRunning();
	IOLog(CPU_PORT_NAME " CPU: cpusRunning done; publishResource\n");
	IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);
	IOLog(CPU_PORT_NAME " CPU: publishResource done; ml_set_max_cpus\n");
	ml_set_max_cpus(topology->max_cpu_id + 1);
	IOLog(CPU_PORT_NAME " CPU: %u/%u CPUs initialized, SGI1 verified\n",
	    topology->num_cpus, topology->num_cpus);
	IOLog(CPU_PORT_NAME " CPU: terminating startAll thread\n");
	thread_terminate(current_thread());
}

void
SweetCPU::free(void)
{
	OSSafeReleaseNULL(cpuName);
	IOCPU::free();
}

void
SweetCPU::initCPU(bool boot)
{
	if (!boot) {
		panic(CPU_PORT_NAME " CPU: cpu=%u resume is not implemented", getCPUNumber());
	}
#if defined(DREAMQLTE)
	if (getCPUNumber() != 0) {
		sweet_probe_block(10, 0xffff8000u);
	}
#endif
	SWEET_LOG_CPU0(CPU_PORT_NAME " CPU: initCPU enter cpu=%u boot=%u\n", getCPUNumber(), boot);
	assert(cpu_number() == (int)getCPUNumber());

	ml_broadcast_cpu_event(CPU_BOOTED, getCPUNumber());
#if defined(DREAMQLTE)
	if (getCPUNumber() != 0) {
		sweet_probe_block(11, 0xffff8000u);
		sweet_probe_block(14, (getCPUNumber() == 0) ? 0xffff0000u :
		    ((getCPUNumber() == 1) ? 0xffffff00u : 0xff00ffffu));
	}
#endif
	SWEET_LOG_CPU0(CPU_PORT_NAME " CPU: initCPU broadcast done cpu=%u\n", getCPUNumber());

	/* Secondary startup runs at splsched: queue the self-IPI and return.
	 * startAll waits for its delivery after the startup thread unmasks IRQs.
	 * Waiting here with DAIF.I set would deadlock every secondary. */
	signalCPU(this);
#if defined(DREAMQLTE)
	if (getCPUNumber() != 0) {
		sweet_probe_block(12, 0xffff8000u);
		sweet_probe_block(15, (cpu_number() == 0) ? 0xffff0000u :
		    ((cpu_number() == 1) ? 0xffffff00u : 0xff00ffffu));
	}
#endif
	SWEET_LOG_CPU0(CPU_PORT_NAME " CPU: initCPU self-SGI queued cpu=%u\n", getCPUNumber());
	setCPUState(kIOCPUStateRunning);
#if defined(A5XELTE)
	if (getCPUNumber() != 0) {
		/* The secondary enters here at splsched with DAIF.I set.  On this
		 * GICv2 platform, explicitly service the queued self-SGI before
		 * returning to XNU's startup continuation.  Restore the caller's
		 * interrupt mask, as cpu_machine_init() expects it unchanged. */
		a5xelte_gic_diagnostics(getCPUNumber(), "before self-SGI");
		boolean_t old_irq = ml_set_interrupts_enabled(TRUE);
		__builtin_arm_isb(ISB_SY);
		a5xelte_gic_diagnostics(getCPUNumber(), "after self-SGI");
		ml_set_interrupts_enabled(old_irq);
	}
#endif
	SWEET_LOG_CPU0(CPU_PORT_NAME " CPU: cpu=%u entered initCPU mpidr=0x%llx EL%llu IRQs=%u\n",
		    getCPUNumber(), __builtin_arm_rsr64("MPIDR_EL1") & 0xffffULL,
		    __builtin_arm_rsr64("CurrentEL") >> 2, ml_get_interrupts_enabled());
	__atomic_store_n(&initialized, 1, __ATOMIC_RELEASE);
#if defined(DREAMQLTE)
	if (getCPUNumber() != 0) {
		sweet_probe_block(13, 0xffff8000u);
	}
#endif
	SWEET_LOG_CPU0(CPU_PORT_NAME " CPU: initCPU done cpu=%u\n", getCPUNumber());
}

void
SweetCPU::signalCPU(IOCPU *target)
{
#if defined(A5XELTE)
	if (target == this) {
		a5xelte_send_self_ipi();
	} else {
		a5xelte_send_ipi(target->getCPUNumber());
	}
#else
	const ml_topology_info_t *topology = ml_get_topology_info();
	unsigned int logical = target->getCPUNumber();
	if (logical >= topology->num_cpus) {
		panic(CPU_PORT_NAME " CPU: invalid SGI target %u", logical);
	}
	/* Use the TARGET affinity, including Aff1, never the sender's MPIDR. */
	uint64_t mpidr = topology->cpus[logical].phys_id;
	unsigned int aff0 = mpidr & 0xff;
	if (aff0 >= 16) {
		panic(CPU_PORT_NAME " CPU: SGI target requires unsupported range selector");
	}
	uint64_t sgi = (((mpidr >> 32) & 0xff) << 48) |
	    (((mpidr >> 16) & 0xff) << 32) |
	    (((mpidr >> 8) & 0xff) << 16) |
	    ((uint64_t)SWEET_IPI_SGI << 24) | (1ULL << aff0);
	__builtin_arm_dsb(DSB_ISHST);
	__builtin_arm_wsr64("ICC_SGI1R_EL1", sgi);
	__builtin_arm_isb(ISB_SY);
#endif
}

kern_return_t
SweetCPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	const ml_topology_cpu_t *cpu = &ml_get_topology_info()->cpus[getCPUNumber()];
	/* cpu_start() passes NULL,NULL: x20/x21 are set by LowResetVectorBase. */
	if (start_paddr != 0 || arg_paddr != 0 || cpu->phys_id == A5_BOOT_MPIDR ||
	    __atomic_load_n(&initialized, __ATOMIC_ACQUIRE) != 0) {
		panic(CPU_PORT_NAME " CPU: cpu=%u unsupported restart", getCPUNumber());
	}
	vm_offset_t entry = ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	IOLog(CPU_PORT_NAME " CPU: cpu=%u CPU_ON target=0x%x entry_pa=0x%llx context=%u\n",
	    getCPUNumber(), cpu->phys_id, (uint64_t)entry, getCPUNumber());
#if defined(DREAMLTE)
	{
		/*
		 * The entry is in the high RAM bank (0x88xxxxxxx); the loader probe
		 * that started a core used a low entry. Exynos firmware keeps the
		 * CPU_ON entry in a 32-bit PMU INFORM register, so give it a
		 * trampoline in the unused low bank: ldr x1, 8; br x1; .quad entry.
		 */
		static vm_offset_t tramp;
		const uint64_t tramp_pa = 0x8f000000ULL;
		if (tramp == 0) {
			tramp = ml_io_map(tramp_pa, 0x1000);
		}
		volatile uint32_t *t = (volatile uint32_t *)tramp;
		t[0] = 0x58000041;              /* ldr x1, #8 */
		t[1] = 0xd61f0020;              /* br x1 */
		t[2] = (uint32_t)entry;
		t[3] = (uint32_t)((uint64_t)entry >> 32);
		__builtin_arm_dsb(DSB_SY);
		IOLog(CPU_PORT_NAME " CPU: cpu=%u entry 0x%llx via low trampoline 0x%llx\n",
		    getCPUNumber(), (uint64_t)entry, tramp_pa);
		entry = (vm_offset_t)tramp_pa;
		static vm_offset_t pmu;
		if (pmu == 0) {
			pmu = ml_io_map(0x16480000, 0x10000);
		}
		uint32_t off = 0x2000 + (uint32_t)(((((cpu->phys_id >> 8) & 0xf) << 2) |
		    (cpu->phys_id & 0xf)) * 0x80);
		volatile uint32_t *cfg = (volatile uint32_t *)(pmu + off);
		/*
		 * The sequence that started a core in the loader probe: PSCI
		 * CPU_ON, then a PMU power-up (LOCAL_PWR_CFG 0 -> 0xF), then CPU_ON
		 * again (below). Boot 20 skipped the 0 -> 0xF edge (cfg was left
		 * at 0xF) and the core never came alive, so power it down first.
		 */
		cfg[0] &= ~0xfu;
		for (int i = 0; i < 10000 && (cfg[1] & 0xf) != 0; i++) {
			IODelay(1);
		}
		__builtin_arm_dsb(DSB_SY);
		int32_t rc0 = sweet_psci_cpu_on(cpu->phys_id, entry, getCPUNumber());
		cfg[0] |= 0xf;                  /* CPUn_CONFIGURATION: LOCAL_PWR_CFG */
		for (int i = 0; i < 10000 && (cfg[1] & 0xf) != 0xf; i++) {
			IODelay(1);
		}
		IOLog(CPU_PORT_NAME " CPU: cpu=%u first CPU_ON rc=%d, PMU power-up cfg=0x%x status=0x%x\n",
		    getCPUNumber(), rc0, cfg[0], cfg[1]);
	}
#endif
	__builtin_arm_dsb(DSB_SY);
	int32_t rc = sweet_psci_cpu_on(cpu->phys_id, entry, getCPUNumber());
	IOLog(CPU_PORT_NAME " CPU: cpu=%u PSCI CPU_ON rc=%d\n", getCPUNumber(), rc);
	/* cpu_start() discards PE_cpu_start's return; do not silently carry on. */
	if (rc != 0) {
		panic(CPU_PORT_NAME " CPU: cpu=%u NOT alive: PSCI CPU_ON rc=%d", getCPUNumber(), rc);
	}
	return KERN_SUCCESS;
}

void
SweetCPU::quiesceCPU(void)
{
	panic(CPU_PORT_NAME " CPU: CPU quiesce is not implemented");
}

void
SweetCPU::haltCPU(void)
{
	panic(CPU_PORT_NAME " CPU: CPU halt/suspend is not implemented");
}

const OSSymbol *
SweetCPU::getCPUName(void)
{
	return cpuName;
}
#endif /* SWEET */
