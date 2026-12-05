# The SELinux headers the driver includes need flask.h and av_permissions.h,
# which security/selinux generates while the tree builds drivers/ in parallel.
# The driver generates its own copies with the same generator, and finds them
# before that directory's.
hostprogs += tools/code_generation/selinux_headers/genheaders
HOST_EXTRACFLAGS += -I$(srctree)/security/selinux/include

KSU_SELINUX_HDRS_DIR := $(obj)/tools/code_generation/selinux_headers
KSU_SELINUX_HDRS := $(addprefix $(KSU_SELINUX_HDRS_DIR)/,flask.h av_permissions.h)
ccflags-y := -I$(abspath $(KSU_SELINUX_HDRS_DIR)) $(ccflags-y)

# One rule writes both headers, as in security/selinux/Makefile.
quiet_cmd_ksu_selinux_hdrs = GEN     $(KSU_SELINUX_HDRS)
      cmd_ksu_selinux_hdrs = $< $(KSU_SELINUX_HDRS)

targets += tools/code_generation/selinux_headers/flask.h
$(KSU_SELINUX_HDRS_DIR)/flask.h: $(KSU_SELINUX_HDRS_DIR)/genheaders FORCE
	$(call if_changed,ksu_selinux_hdrs)

$(addprefix $(obj)/,$(kernelsu-objs)): $(KSU_SELINUX_HDRS_DIR)/flask.h
