# SPDX-License-Identifier: GPL-2.0
#
# Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux,intel}.com)
#

# Don't instrument UML-specific code; without this, we may crash when
# accessing the instrumentation buffer for the first time from the
# kernel.
KCOV_INSTRUMENT                := n

CPPFLAGS_vmlinux.lds := -DSTART=$(LDS_START)		\
                        -DELF_ARCH=$(LDS_ELF_ARCH)	\
                        -DELF_FORMAT=$(LDS_ELF_FORMAT)	\
			$(LDS_EXTRA)
always-$(KBUILD_BUILTIN) := vmlinux.lds

obj-y = config.o exec.o exitcode.o irq.o ksyms.o mem.o \
	physmem.o process.o ptrace.o reboot.o sigio.o \
	signal.o sysrq.o time.o tlb.o trap.o \
	um_arch.o umid.o kmsg_dump.o window_map.o skas/
obj-y += load_file.o page_cache_trim.o host_params.o

ifdef CONFIG_UML_X86_64_USERSPACE_ONLY
# The kernel is arm64, but /proc/cpuinfo describes the CPU its userspace runs
# on, so this slice names features the way x86 Linux does.
obj-y += capflags.o
else
obj-$(CONFIG_UML_ARM64) += hwcaps_arm64.o
endif
obj-$(CONFIG_UML_X86) += capflags.o

obj-$(CONFIG_BLK_DEV_INITRD) += initrd.o
obj-$(CONFIG_DMI) += dmi.o
obj-$(CONFIG_GPROF)	+= gprof_syms.o
obj-$(CONFIG_OF) += dtb.o
obj-$(CONFIG_EARLY_PRINTK) += early_printk.o
obj-$(CONFIG_STACKTRACE) += stacktrace.o
obj-$(CONFIG_SMP) += smp.o
ifeq ($(UML_HOST_OS),Darwin)
obj-y += host_call.o
endif

USER_OBJS := config.o

include $(srctree)/arch/um/scripts/Makefile.rules

targets := config.c config.tmp capflags.c hwcap_str.h compat_hwcap_str.h

# Keep this transformation in POSIX awk.  GNU and BSD sed disagree on the
# syntax of an appended line, which otherwise prevents UML from being built on
# Darwin hosts.

$(obj)/config.tmp: $(objtree)/.config FORCE
	$(call if_changed,quote1)

quiet_cmd_quote1 = QUOTE   $@
      cmd_quote1 = sed -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n",/' \
		   $< > $@

$(obj)/config.c: $(src)/config.c.in $(obj)/config.tmp FORCE
	$(call if_changed,quote2)

quiet_cmd_mkcapflags = MKCAP   $@
      cmd_mkcapflags = $(CONFIG_SHELL) $(src)/../../x86/kernel/cpu/mkcapflags.sh $@ $^

cpufeature = $(src)/../../x86/include/asm/cpufeatures.h
vmxfeature = $(src)/../../x86/include/asm/vmxfeatures.h

$(obj)/capflags.c: $(cpufeature) $(vmxfeature) $(src)/../../x86/kernel/cpu/mkcapflags.sh FORCE
	$(call if_changed,mkcapflags)

# arm64 Linux names its hwcaps in arch/arm64/kernel/cpuinfo.c.  Take that
# table itself rather than a copy, so /proc/cpuinfo spells each feature the
# way arm64 Linux does; a table this cannot find fails here, not in the
# compiler.
quiet_cmd_hwcap_str = GEN     $@
      cmd_hwcap_str = awk 'index($$0, "static const char *const hwcap_str[] = {") == 1 { p = 1 } \
		  p { print } p && $$0 == "};" { exit }' $< > $@ && \
		  grep -q '\[KERNEL_HWCAP_FP]' $@ || \
		  { rm -f $@; echo "$<: no hwcap_str table" >&2; exit 1; }

$(obj)/hwcap_str.h: $(srctree)/arch/arm64/kernel/cpuinfo.c FORCE
	$(call if_changed,hwcap_str)

# The same for the AT_HWCAP and AT_HWCAP2 names of an AArch32 task, which
# /proc/cpuinfo prints to a PER_LINUX32 reader.
quiet_cmd_compat_hwcap_str = GEN     $@
      cmd_compat_hwcap_str = awk 'index($$0, "define COMPAT_KERNEL_HWCAP(x)") == 2 { p = 1 } \
		  p { print } p && $$0 == "};" && ++tables == 2 { exit }' $< > $@ && \
		  grep -q '\[COMPAT_KERNEL_HWCAP(NEON)]' $@ && \
		  grep -q 'compat_hwcap2_str\[]' $@ || \
		  { rm -f $@; echo "$<: no compat hwcap tables" >&2; exit 1; }

$(obj)/compat_hwcap_str.h: $(srctree)/arch/arm64/kernel/cpuinfo.c FORCE
	$(call if_changed,compat_hwcap_str)

$(obj)/hwcaps_arm64.o: $(obj)/hwcap_str.h $(obj)/compat_hwcap_str.h

quiet_cmd_quote2 = QUOTE   $@
      cmd_quote2 = awk -v config='$(obj)/config.tmp' \
		  '/"CONFIG"/ { while ((getline line < config) > 0) \
		  print line; close(config); print "\"\""; next } \
		  { print }' $< > $@
