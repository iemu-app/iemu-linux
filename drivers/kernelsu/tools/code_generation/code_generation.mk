# Register code generators used by the KernelSU build.
include $(KSU_SRC)/tools/code_generation/syscall_no/syscall_no.mk
ifdef CONFIG_KSU_PREINIT
include $(KSU_SRC)/tools/code_generation/preinit_runner/preinit_runner.mk
else
ccflags-y += -DKSU_NO_PREINIT
endif
# Last, so that its dependency covers every object.
include $(KSU_SRC)/tools/code_generation/selinux_headers/selinux_headers.mk
