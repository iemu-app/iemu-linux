# SPDX-License-Identifier: GPL-2.0

obj-y := bugs.o delay.o fault.o mem.o mmap.o ptrace.o registers.o setjmp.o \
	signal.o subarch.o syscall_table.o syscalls.o sysrq.o tls.o \
	x86_64_syscalls.o
ifeq ($(CONFIG_UML_X86_64_USERSPACE_ONLY),)
obj-y += pauth.o quick_syscall.o
endif
obj-$(CONFIG_UML_ARM64_SME) += sme.o sme_signal.o
obj-$(CONFIG_UML_ARM64_TAGGED_ADDR_ABI) += tagged_addr.o
obj-$(CONFIG_UML_ARM64_VDSO) += vdso/
obj-$(CONFIG_UML_ARM64_AARCH32) += aarch32.o aarch32_pages.o \
	armv8_deprecated.o ptrace32.o signal32.o sys32.o sys_compat.o
obj-$(CONFIG_COMPAT) += x86_32_syscalls.o
obj-$(CONFIG_UML_X86_64_USERSPACE_ONLY) += ldt.o x86_syscall_tables.o

x86-syscalltbl := $(srctree)/scripts/syscalltbl.sh
x86-syscall-32 := $(srctree)/arch/x86/entry/syscalls/syscall_32.tbl
x86-syscall-64 := $(srctree)/arch/x86/entry/syscalls/syscall_64.tbl

quiet_cmd_x86_systbl = X86SYSTBL $@
      cmd_x86_systbl = $(CONFIG_SHELL) $(x86-syscalltbl) \
		--abis $(abis) $< $@

$(obj)/x86_syscalls_32.h: abis := i386
$(obj)/x86_syscalls_32.h: $(x86-syscall-32) $(x86-syscalltbl) FORCE
	$(call if_changed,x86_systbl)

$(obj)/x86_syscalls_64.h: abis := common,64
$(obj)/x86_syscalls_64.h: $(x86-syscall-64) $(x86-syscalltbl) FORCE
	$(call if_changed,x86_systbl)

$(obj)/x86_syscall_tables.o: $(obj)/x86_syscalls_32.h \
	$(obj)/x86_syscalls_64.h

targets += x86_syscalls_32.h x86_syscalls_64.h

# The emulation tracepoint is arm64 Linux's own.
CFLAGS_armv8_deprecated.o := -I$(srctree)/arch/arm64/kernel

$(obj)/user-offsets.s: c_flags = -Wp,-MD,$(depfile) $(USER_CFLAGS)
targets += user-offsets.s

include/generated/user_constants.h: $(obj)/user-offsets.s FORCE
	$(call filechk,offsets,__USER_CONSTANT_H__)

include $(srctree)/arch/um/scripts/Makefile.rules
