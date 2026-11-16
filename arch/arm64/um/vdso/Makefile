# SPDX-License-Identifier: GPL-2.0
#
# The vDSO of an arm64 UML guest: an ELF shared object whose entries are plain
# system calls, built here and embedded in the kernel image.
#

# Include the generic Makefile to check the built vdso.
include $(srctree)/lib/vdso/Makefile.include

# Files linked into the vDSO, and files linked into the kernel.
vobjs-y := note.o syscalls.o
obj-y += vdso.o vma.o

vobjs := $(addprefix $(obj)/, $(vobjs-y))

targets += $(vobjs-y) vdso.lds vdso.so vdso.so.dbg

$(obj)/vdso.o: $(obj)/vdso.so

# Both hash tables: glibc and bionic look a symbol up in the GNU one, and
# musl's vDSO lookup reads the SysV one.  No relocation is needed, so the
# image does not depend on where it is mapped.
ldflags-y := -shared -soname=linux-vdso.so.1 --hash-style=both \
	     -Bsymbolic --build-id=sha1 --eh-frame-hdr -z noexecstack -n

ifdef CONFIG_LD_ORPHAN_WARN
  ldflags-y += --orphan-handling=$(CONFIG_LD_ORPHAN_WARN_LEVEL)
endif

ldflags-y += -T

CPPFLAGS_vdso.lds += -P -C -U$(ARCH)

# The .lds file has to come first on the link line.
$(obj)/vdso.so.dbg: $(obj)/vdso.lds $(vobjs) FORCE
	$(call if_changed,vdsold_and_vdso_check)

# Strip the image that the kernel embeds.
$(obj)/%.so: OBJCOPYFLAGS := -S
$(obj)/%.so: $(obj)/%.so.dbg FORCE
	$(call if_changed,objcopy)

quiet_cmd_vdsold_and_vdso_check = LD      $@
      cmd_vdsold_and_vdso_check = $(cmd_ld); $(cmd_vdso_check)
