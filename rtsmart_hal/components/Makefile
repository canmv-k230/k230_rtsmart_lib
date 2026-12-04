include ../../mkenv.mk

subdirs-y := canmv_misc netmgmt modem k230_syscalls

subdirs-$(CONFIG_ENABLE_OTA) += k230_ota
subdirs-$(CONFIG_RTSMART_HAL_ENABLE_VG_LITE) += vg_lite

.PHONY: all clean distclean

all: $(subdirs-y)
ifneq ($(CONFIG_ENABLE_OTA),y)
	@$(RM) -f $(RTSMART_HAL_LIB_INSTALL_PATH)/libk230_ota.a $(RTSMART_HAL_INC_INSTALL_PATH)/k230_ota.h
endif
	@$(ECHO) [BUILD] libs rtsmart hal components done.

ifneq ($(strip $(subdirs-y)),)
.PHONY: $(subdirs-y)

$(subdirs-y):
	@echo "[BUILD] rtsmart libs hal $@"
	@$(MAKE) -C $@ all

modem: netmgmt
endif

clean:
	@if [ -n "$(subdirs-y)" ]; then \
		for dir in $(subdirs-y); do \
			echo "[CLEAN] rtsmart libs hal $$dir"; \
			$(MAKE) -C $$dir clean || exit $$?; \
		done; \
	fi

distclean: clean
	@if [ -n "$(subdirs-y)" ]; then \
		for dir in $(subdirs-y); do \
			echo "[DISTCLEAN] rtsmart libs hal $$dir"; \
			$(MAKE) -C $$dir distclean || exit $$?; \
		done; \
	fi
