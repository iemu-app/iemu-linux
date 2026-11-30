# SPDX-License-Identifier: GPL-2.0

# The Darwin backend is deliberately separate from os-Linux: no ptrace,
# clone, eventfd, epoll, signalfd, timerfd, or Linux raw syscall may leak into
# the single-process runtime.
obj-y := compat.o file.o helper.o host_call.o irq.o main.o mem.o process.o signal.o \
	sigio.o start_up.o time.o tty.o umid.o util.o skas/
obj-$(CONFIG_SMP) += smp.o
obj-$(CONFIG_UML_DARWIN_HOST_DIRECTORIES) += darwinfs.o

USER_OBJS := compat.o file.o helper.o host_call.o irq.o main.o mem.o process.o \
	signal.o sigio.o start_up.o time.o tty.o umid.o util.o smp.o darwinfs.o

CFLAGS_main.o += -Wno-frame-larger-than

include $(srctree)/arch/um/scripts/Makefile.rules
