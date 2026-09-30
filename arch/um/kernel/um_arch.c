// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/ctype.h>
#include <linux/module.h>
#include <linux/personality.h>
#include <linux/panic_notifier.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/string_choices.h>
#include <linux/utsname.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/kmsg_dump.h>
#include <linux/suspend.h>
#include <linux/random.h>
#include <linux/smp-internal.h>

#include <asm/processor.h>
#include <asm/cpufeature.h>
#include <asm/sections.h>
#include <asm/setup.h>
#include <asm/text-patching.h>
#ifdef UML_HOST_DARWIN
#include <asm/host_call.h>
#endif
#include <as-layout.h>
#include <arch.h>
#include <init.h>
#include <kern.h>
#include <kern_util.h>
#include <mem.h>
#include <mem_user.h>
#include <os.h>
#include <skas.h>

#include "um_arch.h"

#define DEFAULT_COMMAND_LINE_ROOT "root=98:0"
#define DEFAULT_COMMAND_LINE_CONSOLE "console=tty0"

/* Changed in add_arg and setup_arch, which run before SMP is started */
static char __initdata command_line[COMMAND_LINE_SIZE] = { 0 };

static void __init add_arg(char *arg)
{
	if (strlen(command_line) + strlen(arg) + 1 > COMMAND_LINE_SIZE) {
		os_warn("add_arg: Too many command line arguments!\n");
		exit(1);
	}
	if (strlen(command_line) > 0)
		strcat(command_line, " ");
	strcat(command_line, arg);
}

/*
 * These fields are initialized at boot time and not changed.
 */
struct cpuinfo_um boot_cpu_data = {
	.loops_per_jiffy	= 0,
	.cache_alignment	= L1_CACHE_BYTES,
	.x86_capability		= { 0 }
};

EXPORT_SYMBOL(boot_cpu_data);


/* Changed in setup_arch, which is called in early boot */
static char host_info[(__NEW_UTS_LEN + 1) * 5];

/*
 * What this virtual CPU calls itself.  The emulator decides that, because it
 * is the component that decides what the CPU is; the kernel reports the
 * decision rather than making one of its own.  A UML kernel on a host with no
 * emulator behind it keeps upstream's name.  arm64 Linux prints a model name
 * only to a 32-bit task, which UML never runs, so the arm64 printer has no use
 * for it.
 */
static const char * __maybe_unused uml_cpu_model_name(void)
{
#ifdef UML_HOST_DARWIN
	return os_guest_cpu_model_name();
#else
	return "UML";
#endif
}

#if defined(CONFIG_UML_ARM64) && !defined(CONFIG_UML_X86_64_USERSPACE_ONLY)
/*
 * arm64 userspace reads this file in arm64 Linux's format
 * (arch/arm64/kernel/cpuinfo.c), and software chooses its instructions from
 * it: LLVM's sys::getHostCPUFeatures() and GCC's -mcpu=native parse the
 * "Features" line, and so does every JIT that asks LLVM, such as Mesa's
 * llvmpipe.  Each block therefore names exactly the AT_HWCAP and AT_HWCAP2
 * bits every task receives, in arm64 Linux's order and spelling, and
 * identifies the CPU by the MIDR_EL1 value a task reads with MRS.  The file is
 * the one c_show() prints for a 64-bit task, byte for byte.
 *
 * The emulator answers MRS MIDR_EL1 with emulated_midr_el1 in
 * darwin/cpu/arm64/id_registers.hpp: no JEP106 implementer, variant, part or
 * revision, and architecture 0xf, "described by the identification
 * registers".  This kernel runs natively on the host, where it cannot read
 * the emulated register, so the value is mirrored here, as the x86 slice
 * mirrors the emulator's CPUID.  The host's engine smoke tests compare these
 * lines with the register a guest task reads.
 */
#define UML_ARM64_MIDR 0x000f0000U

/*
 * arm64 Linux takes loops_per_jiffy from the architected timer:
 * arm_arch_timer.c sets lpj_fine to DIV_ROUND_CLOSEST(arch_timer_rate, HZ), so
 * calibrate_delay() skips its loop and BogoMIPS is twice the counter frequency
 * in MHz.  UML keeps its calibrated loop for udelay(), and that loop's speed
 * varies between boots, so the file prints what arm64 Linux would from the
 * counter a task sees.  The engines answer MRS CNTFRQ_EL0 with the host's
 * register, and this kernel runs natively on that host, so it reads the same
 * register itself.
 */
static unsigned long uml_arm64_timer_lpj(void)
{
	unsigned long rate;

	asm volatile("mrs %0, cntfrq_el0" : "=r" (rate));
	return DIV_ROUND_CLOSEST(rate, HZ);
}

static void show_arm64_cpuinfo(struct seq_file *m, int cpu)
{
	/* UML provides no AT_HWCAP3, so no feature beyond these two words is
	 * ever named. */
	const unsigned long hwcaps[] = { ELF_HWCAP, ELF_HWCAP2 };
	const unsigned long lpj = uml_arm64_timer_lpj();
	unsigned int feature;
#ifdef CONFIG_UML_ARM64_AARCH32
	/* As arm64 Linux's c_show(), the format follows the reader's
	 * personality, not its width: bionic sets PER_LINUX32 in every
	 * 32-bit process, glibc and musl do not. */
	bool compat = personality(current->personality) == PER_LINUX32;
#endif

	seq_printf(m, "processor\t: %d\n", cpu);
#ifdef CONFIG_UML_ARM64_AARCH32
	if (compat)
		seq_printf(m, "model name\t: ARMv8 Processor rev %d (%s)\n",
			   UML_ARM64_MIDR & 0xf, COMPAT_ELF_PLATFORM);
#endif
	seq_printf(m, "BogoMIPS\t: %lu.%02lu\n",
		   lpj / (500000UL / HZ),
		   lpj / (5000UL / HZ) % 100);
	seq_puts(m, "Features\t:");
#ifdef CONFIG_UML_ARM64_AARCH32
	if (compat) {
		for (feature = 0; feature < 32; feature++) {
			const char *name;

			if (!(uml_arm64_compat_hwcap & BIT(feature)))
				continue;
			name = uml_arm64_compat_hwcap_name(feature);
			if (WARN_ON_ONCE(!name))
				continue;
			seq_printf(m, " %s", name);
		}
		for (feature = 0; feature < 32; feature++) {
			const char *name;

			if (!(uml_arm64_compat_hwcap2 & BIT(feature)))
				continue;
			name = uml_arm64_compat_hwcap2_name(feature);
			if (WARN_ON_ONCE(!name))
				continue;
			seq_printf(m, " %s", name);
		}
	} else
#endif
	for (feature = 0; feature < ARRAY_SIZE(hwcaps) * BITS_PER_LONG;
	     feature++) {
		const char *name;

		if (!(hwcaps[feature / BITS_PER_LONG] &
		      BIT(feature % BITS_PER_LONG)))
			continue;
		name = uml_arm64_hwcap_name(feature);
		/* arm64 Linux never sets a bit it has no name for. */
		if (WARN_ON_ONCE(!name))
			continue;
		seq_printf(m, " %s", name);
	}
	seq_puts(m, "\n");
	seq_printf(m, "CPU implementer\t: 0x%02x\n",
		   (UML_ARM64_MIDR >> 24) & 0xff);
	seq_puts(m, "CPU architecture: 8\n");
	seq_printf(m, "CPU variant\t: 0x%x\n", (UML_ARM64_MIDR >> 20) & 0xf);
	seq_printf(m, "CPU part\t: 0x%03x\n", (UML_ARM64_MIDR >> 4) & 0xfff);
	seq_printf(m, "CPU revision\t: %d\n\n", UML_ARM64_MIDR & 0xf);
}
#endif

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
/*
 * This kernel is arm64, so it cannot execute CPUID to discover the CPU its own
 * userspace sees.  Userspace can, and a great deal of software decides which
 * instructions to issue by reading /proc/cpuinfo rather than by asking the
 * CPU -- Debian's chromium launcher greps this file for sse3 and refuses to
 * start without it.  Reporting the arm64 host's feature names to an x86
 * program makes every one of those decisions wrong, so the words below carry
 * exactly what the emulator's CPUID gadget returns.  The model name is not
 * among them: it comes from the emulator directly, so it is the one CPUID
 * answer this file cannot get out of step with.
 *
 * The capability words mirror darwin/cpu/x86_64/cpuid.cpp in the host emulator,
 * as the arm64 slices mirror the emulator's MIDR_EL1, and the host's
 * x86-64-gadget-bootstrap test fails if that table and the gadget ever
 * disagree.  The indices are the x86 capability words that
 * arch/x86/include/asm/cpufeature.h enumerates; the generated capflags.c this
 * slice links names its bits by the same numbering.
 */
#define UML_X86_CAPABILITY_1_EDX		0
#define UML_X86_CAPABILITY_8000_0001_EDX	1
#define UML_X86_CAPABILITY_1_ECX		4
#define UML_X86_CAPABILITY_8000_0001_ECX	6
#define UML_X86_CAPABILITY_7_0_EBX		9
#define UML_X86_CAPABILITY_0D_1_EAX		10
#define UML_X86_CAPABILITY_7_1_EAX		12
#define UML_X86_CAPABILITY_7_ECX		16
#define UML_X86_CAPABILITY_7_EDX		18

/* CPUID leaf 1 EAX 0x000306c3: family 6, model 0x3c, stepping 3. */
static const char emulated_x86_vendor[] = "GenuineIntel";
static const int emulated_x86_family = 6;
static const int emulated_x86_model = 0x3c;
static const int emulated_x86_stepping = 3;
static const int emulated_x86_cpuid_level = 13;

static void __init init_emulated_x86_cpu(void)
{
	__u32 *capability = boot_cpu_data.x86_capability;

	capability[UML_X86_CAPABILITY_1_EDX] = 0x07888111;
	capability[UML_X86_CAPABILITY_1_ECX] = 0x7ed83203;
	capability[UML_X86_CAPABILITY_7_0_EBX] = 0x218c0329;
	/* CPUID leaf 7 subleaf 1 EAX: AVX-VNNI, bit 4. */
	capability[UML_X86_CAPABILITY_7_1_EAX] = 0x00000010;
	capability[UML_X86_CAPABILITY_0D_1_EAX] = 0x00000001;
	/* Includes unnamed bit 0 (PREFETCHWT1). */
	capability[UML_X86_CAPABILITY_7_ECX] = 0x00400001;
	capability[UML_X86_CAPABILITY_7_EDX] = 0x00000010;
	capability[UML_X86_CAPABILITY_8000_0001_ECX] = 0x00000121;
	capability[UML_X86_CAPABILITY_8000_0001_EDX] = 0x20100800;
	/* CPUID leaf 1 EBX 0x00000800 reports the CLFLUSH line as eight
	 * eight-byte units, so the cache line this CPU describes is 64 bytes. */
	boot_cpu_data.cache_alignment = 64;
}
#endif

static int show_cpuinfo(struct seq_file *m, void *v)
{
	int i = 0;

#if IS_ENABLED(CONFIG_SMP)
	i = (uintptr_t) v - 1;
	if (!cpu_online(i))
		return 0;
#endif

#if defined(CONFIG_UML_ARM64) && !defined(CONFIG_UML_X86_64_USERSPACE_ONLY)
	show_arm64_cpuinfo(m, i);
#else
	seq_printf(m, "processor\t: %d\n", i);
#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	seq_printf(m, "vendor_id\t: %s\n", emulated_x86_vendor);
	seq_printf(m, "cpu family\t: %d\n", emulated_x86_family);
	seq_printf(m, "model\t\t: %d\n", emulated_x86_model);
	seq_printf(m, "model name\t: %s\n", uml_cpu_model_name());
	seq_printf(m, "stepping\t: %d\n", emulated_x86_stepping);
	seq_printf(m, "cpuid level\t: %d\n", emulated_x86_cpuid_level);
#else
	seq_printf(m, "vendor_id\t: User Mode Linux\n");
	seq_printf(m, "model name\t: %s\n", uml_cpu_model_name());
#endif
	seq_printf(m, "mode\t\t: skas\n");
	seq_printf(m, "host\t\t: %s\n", host_info);
	seq_printf(m, "fpu\t\t: %s\n", str_yes_no(cpu_has(&boot_cpu_data, X86_FEATURE_FPU)));
	seq_printf(m, "flags\t\t:");
	for (i = 0; i < 32*NCAPINTS; i++)
		if (cpu_has(&boot_cpu_data, i) && (x86_cap_flags[i] != NULL))
			seq_printf(m, " %s", x86_cap_flags[i]);
	seq_printf(m, "\n");
	seq_printf(m, "cache_alignment\t: %d\n", boot_cpu_data.cache_alignment);
	seq_printf(m, "bogomips\t: %lu.%02lu\n",
		   loops_per_jiffy/(500000/HZ),
		   (loops_per_jiffy/(5000/HZ)) % 100);
#endif

	return 0;
}

static void *c_start(struct seq_file *m, loff_t *pos)
{
	if (*pos < nr_cpu_ids)
		return (void *)(uintptr_t)(*pos + 1);
	return NULL;
}

static void *c_next(struct seq_file *m, void *v, loff_t *pos)
{
	++*pos;
	return c_start(m, pos);
}

static void c_stop(struct seq_file *m, void *v)
{
}

const struct seq_operations cpuinfo_op = {
	.start	= c_start,
	.next	= c_next,
	.stop	= c_stop,
	.show	= show_cpuinfo,
};

/* Set in linux_main */
unsigned long uml_physmem;
EXPORT_SYMBOL(uml_physmem);
#ifdef UML_HOST_DARWIN
unsigned long uml_darwin_native_end = UML_DARWIN_NATIVE_ADDRESS_END;
#endif

unsigned long uml_reserved; /* Also modified in mem_init */
unsigned long start_vm;
unsigned long end_vm;

/* Set in early boot */
static int have_root __initdata;
static int have_console __initdata;

/* Set in uml_mem_setup and modified in linux_main */
unsigned long long physmem_size = 64 * 1024 * 1024;
EXPORT_SYMBOL(physmem_size);

static const char *usage_string =
"User Mode Linux v%s\n"
"	available at http://user-mode-linux.sourceforge.net/\n\n";

static int __init uml_version_setup(char *line, int *add)
{
	/* Explicitly use printf() to show version in stdout */
	printf("%s\n", init_utsname()->release);
	exit(0);

	return 0;
}

__uml_setup("--version", uml_version_setup,
"--version\n"
"    Prints the version number of the kernel.\n\n"
);

static int __init uml_root_setup(char *line, int *add)
{
	have_root = 1;
	return 0;
}

__uml_setup("root=", uml_root_setup,
"root=<file containing the root fs>\n"
"    This is actually used by the generic kernel in exactly the same\n"
"    way as in any other kernel. If you configure a number of block\n"
"    devices and want to boot off something other than ubd0, you \n"
"    would use something like:\n"
"        root=/dev/ubd5\n\n"
);

static int __init uml_console_setup(char *line, int *add)
{
	have_console = 1;
	return 0;
}

__uml_setup("console=", uml_console_setup,
"console=<preferred console>\n"
"    Specify the preferred console output driver\n\n"
);

static int __init Usage(char *line, int *add)
{
	const char **p;

	printf(usage_string, init_utsname()->release);
	p = &__uml_help_start;
	/* Explicitly use printf() to show help in stdout */
	while (p < &__uml_help_end) {
		printf("%s", *p);
		p++;
	}
	exit(0);
	return 0;
}

__uml_setup("--help", Usage,
"--help\n"
"    Prints this message.\n\n"
);

static void __init uml_checksetup(char *line, int *add)
{
	struct uml_param *p;

	p = &__uml_setup_start;
	while (p < &__uml_setup_end) {
		size_t n;

		n = strlen(p->str);
		if (!strncmp(line, p->str, n) && p->setup_func(line + n, add))
			return;
		p++;
	}
}

static void __init uml_postsetup(void)
{
	initcall_t *p;

	p = &__uml_postsetup_start;
	while (p < &__uml_postsetup_end) {
		(*p)();
		p++;
	}
	return;
}

static int panic_exit(struct notifier_block *self, unsigned long unused1,
		      void *unused2)
{
	const char *message = unused2;

	os_warn("Darwin UML panic: %s\n",
		message == NULL ? "(no panic message)" : message);
	kmsg_dump(KMSG_DUMP_PANIC);
	bust_spinlocks(1);
	bust_spinlocks(0);
	uml_exitcode = 1;
	os_dump_core();

	return NOTIFY_DONE;
}

static struct notifier_block panic_exit_notifier = {
	.notifier_call	= panic_exit,
	.priority	= INT_MAX - 1, /* run as 2nd notifier, won't return */
};

void uml_finishsetup(void)
{
	atomic_notifier_chain_register(&panic_notifier_list,
				       &panic_exit_notifier);

	uml_postsetup();

	new_thread_handler();
}

/* Set during early boot */
unsigned long stub_start;
unsigned long task_size;
EXPORT_SYMBOL(task_size);

unsigned long host_task_size;

unsigned long brk_start;
unsigned long end_iomem;
EXPORT_SYMBOL(end_iomem);

#define MIN_VMALLOC (32 * 1024 * 1024)

#ifdef CONFIG_UML_ARM64
/* arm64 /proc/cpuinfo names the AT_HWCAP and AT_HWCAP2 bits themselves
 * (show_arm64_cpuinfo()), so a host feature line sets nothing. */
static void __init parse_host_cpu_flags(char *line)
{
}
#else
static void __init parse_host_cpu_flags(char *line)
{
	int i;
	for (i = 0; i < 32*NCAPINTS; i++) {
		if ((x86_cap_flags[i] != NULL) && strstr(line, x86_cap_flags[i]))
			set_cpu_cap(&boot_cpu_data, i);
	}
}
#endif

static void __init parse_cache_line(char *line)
{
	long res;
	char *to_parse = strstr(line, ":");
	if (to_parse) {
		to_parse++;
		while (*to_parse != 0 && isspace(*to_parse)) {
			to_parse++;
		}
		if (kstrtoul(to_parse, 10, &res) == 0 && is_power_of_2(res))
			boot_cpu_data.cache_alignment = res;
		else
			boot_cpu_data.cache_alignment = L1_CACHE_BYTES;
	}
}

#ifdef UML_HOST_DARWIN
static unsigned long __init darwin_native_auxiliary_size(
	unsigned long long memory)
{
	unsigned long size = PAGE_ALIGN(memory);

	if (size < UML_DARWIN_NATIVE_AUXILIARY_MINIMUM)
		size = UML_DARWIN_NATIVE_AUXILIARY_MINIMUM;
	/*
	 * Capped so RAM plus auxiliary stays inside the signed iOS envelope.
	 * What vmalloc consumes is bounded by the guest page allocator, not by
	 * the size of this reservation.
	 */
	if (size > UML_DARWIN_NATIVE_AUXILIARY_MAXIMUM)
		size = UML_DARWIN_NATIVE_AUXILIARY_MAXIMUM;
	/*
	 * The shared-memory aperture is a fixed guest-physical reservation, not
	 * part of the RAM-scaled vmalloc allowance, so it is added after that
	 * cap instead of competing with it.
	 */
	if (size > ULONG_MAX - UML_VHOST_USER_SHMEM_RESERVATION_SIZE -
		STUB_SIZE)
		return ULONG_MAX;
	return PAGE_ALIGN(size + UML_VHOST_USER_SHMEM_RESERVATION_SIZE +
		STUB_SIZE);
}
#endif

static unsigned long __init get_top_address(char **envp)
{
#ifdef UML_HOST_DARWIN
	unsigned long memory = (physmem_size + PAGE_SIZE - 1) & PAGE_MASK;
	unsigned long auxiliary = darwin_native_auxiliary_size(memory);
	unsigned long native_start =
		(unsigned long)__binary_start & PAGE_MASK;

	/*
	 * The host relocates one ET_DYN image into either iOS's low signed window
	 * or macOS's high native window. Derive the kernel top from that runtime
	 * base and the same RAM-scaled auxiliary rule instead of baking either
	 * platform's host ceiling into the shared image.
	 */
	(void)envp;
	if (native_start >= UML_DARWIN_GUEST_ADDRESS_LIMIT ||
	    memory > UML_DARWIN_GUEST_ADDRESS_LIMIT - native_start ||
	    auxiliary > UML_DARWIN_GUEST_ADDRESS_LIMIT - native_start - memory) {
		os_warn("Darwin native window exceeds guest address limit\n");
		exit(1);
	}
	uml_darwin_native_end = native_start + memory + auxiliary;
	return uml_darwin_native_end;
#else
	unsigned long top_addr = (unsigned long) &top_addr;
	int i;

	/* The earliest variable should be after the program name in ELF */
	for (i = 0; envp[i]; i++) {
		if ((unsigned long) envp[i] > top_addr)
			top_addr = (unsigned long) envp[i];
	}

	top_addr &= ~(UM_KERN_PAGE_SIZE - 1);
	top_addr += UM_KERN_PAGE_SIZE;

	return top_addr;
#endif
}

/*
 * A halt returns through linux_main() and start_uml() to the host's main(),
 * after start_kernel() has drawn the canary these two frames saved before it,
 * so neither may check it.
 */
int __init __no_stack_protector linux_main(int argc, char **argv, char **envp)
{
	unsigned long avail, diff;
	unsigned long virtmem_size, max_physmem;
#ifdef UML_HOST_DARWIN
	unsigned long auxiliary_size;
#endif
	unsigned long stack;
	unsigned int i;
	int add;

	for (i = 1; i < argc; i++) {
		if ((i == 1) && (argv[i][0] == ' '))
			continue;
		add = 1;
		uml_checksetup(argv[i], &add);
		if (add)
			add_arg(argv[i]);
	}
	if (have_root == 0)
		add_arg(DEFAULT_COMMAND_LINE_ROOT);

	if (have_console == 0)
		add_arg(DEFAULT_COMMAND_LINE_CONSOLE);

#ifdef UML_HOST_DARWIN
	physmem_size += uml_image_window_room();
#endif
	host_task_size = get_top_address(envp);
	/* reserve a few pages for the stubs */
	stub_start = host_task_size - STUB_SIZE;
	host_task_size = stub_start;

	/* Limit TASK_SIZE to what is addressable by the page table */
	task_size = host_task_size;
#ifdef UML_HOST_DARWIN
	/* The Darwin software MMU can place guest mappings on both sides of the
	 * compact native kernel window shared by every Apple product. */
	task_size = UML_DARWIN_TASK_SIZE;
#endif
	if (task_size > (unsigned long long) PTRS_PER_PGD * PGDIR_SIZE)
		task_size = PTRS_PER_PGD * PGDIR_SIZE;

	/* Keep the task boundary on a whole PGD.  The compact Darwin native
	 * window is a hole inside the first guest PGD span, not the end of the
	 * sparse software-MMU address space.
	 */
	task_size = task_size & PGDIR_MASK;

	/* OS sanity checks that need to happen before the kernel runs */
	os_early_checks();

#ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
	init_emulated_x86_cpu();
#else
	get_host_cpu_features(parse_host_cpu_flags, parse_cache_line);
#endif

	brk_start = (unsigned long) sbrk(0);
#ifdef UML_HOST_DARWIN
	/* libSystem's brk is unrelated to the embedded high-address ELF. */
	brk_start = UML_ROUND_UP((unsigned long)&_end);
#endif

	/*
	 * Increase physical memory size for exec-shield users
	 * so they actually get what they asked for. This should
	 * add zero for non-exec shield users
	 */

	diff = UML_ROUND_UP(brk_start) - UML_ROUND_UP(&_end);
	if (diff > 1024 * 1024) {
		os_info("Adding %ld bytes to physical memory to account for "
			"exec-shield gap\n", diff);
		physmem_size += UML_ROUND_UP(brk_start) - UML_ROUND_UP(&_end);
	}

	uml_physmem = (unsigned long) __binary_start & PAGE_MASK;

	/* Reserve up to 4M after the current brk */
	uml_reserved = ROUND_4M(brk_start) + (1 << 22);

	setup_machinename(init_utsname()->machine);

#ifdef UML_HOST_DARWIN
	/*
	 * Reserve a bounded, guarded GPA aperture for negotiated vhost-user
	 * shared-memory regions. It consumes address space, not guest RAM.
	 */
	uml_vhost_user_shmem_reserve();
#endif

	physmem_size = (physmem_size + PAGE_SIZE - 1) & PAGE_MASK;
	iomem_size = (iomem_size + PAGE_SIZE - 1) & PAGE_MASK;

	max_physmem = TASK_SIZE - uml_physmem - iomem_size - MIN_VMALLOC;
#ifdef UML_HOST_DARWIN
	max_physmem = host_task_size - uml_physmem - iomem_size - MIN_VMALLOC;
#endif
	if (physmem_size > max_physmem) {
		physmem_size = max_physmem;
		os_info("Physical memory size shrunk to %llu bytes\n",
			physmem_size);
	}

	high_physmem = uml_physmem + physmem_size;
	end_iomem = high_physmem + iomem_size;

	start_vm = VMALLOC_START;

	virtmem_size = physmem_size;
	stack = (unsigned long) argv;
	stack &= ~(1024 * 1024 - 1);
	avail = stack - start_vm;
#ifdef UML_HOST_DARWIN
	avail = host_task_size - start_vm;
	auxiliary_size = darwin_native_auxiliary_size(physmem_size);
	if (avail > auxiliary_size)
		avail = auxiliary_size;
	/*
	 * vmalloc owns the whole auxiliary window rather than only as much of
	 * it as there is RAM. Clamping to physmem_size would leave the tail of
	 * the window past end_vm, where the kernel fault handler no longer
	 * recognises a vmalloc address.
	 */
	virtmem_size = avail;
#else
	if (physmem_size > avail)
		virtmem_size = avail;
#endif
	end_vm = start_vm + virtmem_size;

	if (virtmem_size < physmem_size)
		os_info("Kernel virtual memory size shrunk to %lu bytes\n",
			virtmem_size);

	arch_task_struct_size = sizeof(struct task_struct) + host_fp_size;

	os_flush_stdout();

	return start_uml();
}

int __init __weak read_initrd(void)
{
	return 0;
}

void __init setup_arch(char **cmdline_p)
{
	u8 rng_seed[32];

	stack_protections((unsigned long) init_task.stack);
	setup_physmem(uml_physmem, uml_reserved, physmem_size);
	uml_dtb_init();
	read_initrd();

	paging_init();
	strscpy(boot_command_line, command_line, COMMAND_LINE_SIZE);
	*cmdline_p = command_line;
	setup_hostinfo(host_info, sizeof host_info);
	prefill_possible_map();

	if (os_getrandom(rng_seed, sizeof(rng_seed), 0) == sizeof(rng_seed)) {
		add_bootloader_randomness(rng_seed, sizeof(rng_seed));
		memzero_explicit(rng_seed, sizeof(rng_seed));
	}
}

void __init arch_cpu_finalize_init(void)
{
	arch_check_bugs();
	os_check_bugs();
#ifdef UML_HOST_DARWIN
	/*
	 * Calibration is the last early-boot user of the process-wide signal
	 * timer. Switch to guest-boundary polling from UML's architecture hook,
	 * rather than adding host policy to init/main.c.
	 */
	darwin_enable_cooperative_timers();
#endif
}

void apply_seal_endbr(s32 *start, s32 *end)
{
}

void apply_retpolines(s32 *start, s32 *end)
{
}

void apply_returns(s32 *start, s32 *end)
{
}

void apply_fineibt(s32 *start_retpoline, s32 *end_retpoline,
		   s32 *start_cfi, s32 *end_cfi)
{
}

void apply_alternatives(struct alt_instr *start, struct alt_instr *end)
{
}

void *text_poke(void *addr, const void *opcode, size_t len)
{
	/*
	 * In UML, the only reference to this function is in
	 * apply_relocate_add(), which shouldn't ever actually call this
	 * because UML doesn't have live patching.
	 */
	WARN_ON(1);

	return memcpy(addr, opcode, len);
}

void *text_poke_copy(void *addr, const void *opcode, size_t len)
{
	return text_poke(addr, opcode, len);
}

void smp_text_poke_sync_each_cpu(void)
{
}

void uml_pm_wake(void)
{
	pm_system_wakeup();
}

#ifdef CONFIG_PM_SLEEP
/*
 * Whether the suspend has to end: a wakeup is pending, the host woke a
 * suspend it asked for before that suspend began, or, on Darwin, a wake
 * source has input.
 */
static bool um_suspend_woken(void)
{
	if (um_suspend_wake_requested() || pm_wakeup_pending())
		return true;
#ifdef UML_HOST_DARWIN
	return os_irq_wake_pending();
#else
	return false;
#endif
}

static int um_suspend_valid(suspend_state_t state)
{
	return state == PM_SUSPEND_MEM;
}

static int um_suspend_prepare(void)
{
	um_irqs_suspend();
	return 0;
}

static int um_suspend_enter(suspend_state_t state)
{
	if (WARN_ON(state != PM_SUSPEND_MEM))
		return -EINVAL;

#ifdef UML_HOST_DARWIN
	/* No host worker writes the guest's memory once it says it sleeps. */
	um_host_calls_drain();
#endif
	um_suspend_notify_entered();
	/*
	 * This is identical to the idle sleep, but we've just
	 * (during suspend) turned off all interrupt sources
	 * except for the ones we want, so now we can only wake
	 * up on something we actually want to wake up on. All
	 * timing has also been suspended.
	 */
#ifdef UML_HOST_DARWIN
	/*
	 * A Darwin idle sleep also ends for host signals and for edges the
	 * IRQ notification thread collected before the suspend.  As
	 * suspend-to-idle does, sleep until a wake source has input, which
	 * also covers one that arrived before this point.
	 */
	while (!um_suspend_woken())
		um_idle_sleep();
#else
	if (!um_suspend_woken())
		um_idle_sleep();
#endif
	return 0;
}

static void um_suspend_finish(void)
{
	um_irqs_resume();
}

const struct platform_suspend_ops um_suspend_ops = {
	.valid = um_suspend_valid,
	.prepare = um_suspend_prepare,
	.enter = um_suspend_enter,
	.finish = um_suspend_finish,
};

static int init_pm_wake_signal(void)
{
	/*
	 * In external time-travel mode we can't use signals to wake up
	 * since that would mess with the scheduling. We'll have to do
	 * some additional work to support wakeup on virtio devices or
	 * similar, perhaps implementing a fake RTC controller that can
	 * trigger wakeup (and request the appropriate scheduling from
	 * the external scheduler when going to suspend.)
	 */
	if (time_travel_mode != TT_MODE_EXTERNAL)
		register_pm_wake_signal();

	suspend_set_ops(&um_suspend_ops);

	return 0;
}

late_initcall(init_pm_wake_signal);
#endif
