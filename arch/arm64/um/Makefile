# SPDX-License-Identifier: GPL-2.0

obj-y := bugs.o delay.o fault.o mem.o ptrace.o registers.o setjmp.o \
	signal.o subarch.o syscall_table.o syscalls.o sysrq.o tls.o
obj-$(CONFIG_UML_ARM64_SME) += sme.o sme_signal.o

$(obj)/user-offsets.s: c_flags = -Wp,-MD,$(depfile) $(USER_CFLAGS)
targets += user-offsets.s

include/generated/user_constants.h: $(obj)/user-offsets.s FORCE
	$(call filechk,offsets,__USER_CONSTANT_H__)

include $(srctree)/arch/um/scripts/Makefile.rules
