LINUX_EXTENSIONS += thingino-kopt

# Run the LED header/patch hook after patches: the cumulative thingino
# kernel patch ships its own board_base.c, which overwrites the changes
# made by the PRE_PATCH hook.
LINUX_POST_PATCH_HOOKS += THINGINO_KOPT_PREPARE_KERNEL

THINGINO_LED_CONFIG = $(BR2_CONFIG)
THINGINO_LED_HEADER = $(LINUX_DIR)/arch/mips/xburst/soc-$(SOC_FAMILY)/chip-$(SOC_FAMILY)/isvp/common/thingino_leds.h
THINGINO_LED_BOARD_BASE = $(LINUX_DIR)/arch/mips/xburst/soc-$(SOC_FAMILY)/chip-$(SOC_FAMILY)/isvp/common/board_base.c

define THINGINO_KOPT_PREPARE_KERNEL
	sh $(BR2_EXTERNAL_THINGINO_PATH)/scripts/generate_kernel_led_header.sh \
		$(THINGINO_LED_CONFIG) \
		$(THINGINO_LED_HEADER)
	sh $(BR2_EXTERNAL_THINGINO_PATH)/scripts/patch_kernel_leds_board_base.sh \
		$(THINGINO_LED_BOARD_BASE)
endef

# Per-device dts from the camera profile dir (CAMERA_DTS_FILE/DEST come
# from thingino.mk). Copied before every kernel build, so a profile
# change or dts edit can never leak a stale tree into the build.
ifneq ($(CAMERA_DTS_FILE),)
define THINGINO_KOPT_SYNC_CAMERA_DTS
	cp -f $(CAMERA_DTS_FILE) \
		$(LINUX_DIR)/arch/mips/boot/dts/ingenic/$(CAMERA_DTS_DEST).dts
endef
LINUX_PRE_BUILD_HOOKS += THINGINO_KOPT_SYNC_CAMERA_DTS
endif

# The DWC2 driver needs its controller and PHY enabled in the 4.4 device
# tree too, which most vendor trees ship disabled. Runs after the sync above
# so a profile's own .dts is covered.
ifeq ($(BR2_PACKAGE_THINGINO_KOPT_DWC2),y)
define THINGINO_KOPT_USB_DT
	sh $(BR2_EXTERNAL_THINGINO_PATH)/package/thingino-kopt/inject-usb-dt.sh \
		$(LINUX_DIR) $(if $(BR2_PACKAGE_THINGINO_KOPT_DWC2_DUAL_ROLE),otg,host)
endef
LINUX_PRE_BUILD_HOOKS += THINGINO_KOPT_USB_DT
endif

# Kernel image packed with LZO. The 3.10 vendor tree can only produce LZMA
# and gzip images, so the image buildroot has just installed is replaced by
# one made from the same vmlinux.bin, with the name, load address and entry
# point taken from the original header.
ifeq ($(BR2_PACKAGE_THINGINO_KOPT_KERNEL_LZO),y)
LINUX_DEPENDENCIES += host-lzop
define THINGINO_KOPT_REPACK_UIMAGE_LZO
	set -e; \
	img=$(BINARIES_DIR)/uImage; \
	bin=$(LINUX_DIR)/arch/mips/boot/vmlinux.bin; \
	mkimage=$(HOST_DIR)/bin/mkimage; \
	lzop=$(HOST_DIR)/bin/lzop; \
	[ -x $$lzop ] || lzop=$$(command -v lzop) || \
		{ echo "thingino-kopt: lzop not found, cannot pack the kernel with LZO"; exit 1; }; \
	info=$$($$mkimage -l $$img); \
	name=$$(printf '%s\n' "$$info" | sed -n 's/^Image Name: *//p'); \
	load=$$(printf '%s\n' "$$info" | sed -n 's/^Load Address: *//p'); \
	entry=$$(printf '%s\n' "$$info" | sed -n 's/^Entry Point: *//p'); \
	[ -n "$$load" ] && [ -n "$$entry" ] || \
		{ echo "thingino-kopt: cannot read the header of $$img"; exit 1; }; \
	$$lzop -9 -c $$bin > $$img.lzo; \
	$$mkimage -A mips -O linux -T kernel -C lzo -a 0x$$load -e 0x$$entry \
		-n "$$name" -d $$img.lzo $$img; \
	rm -f $$img.lzo
endef
LINUX_POST_INSTALL_IMAGES_HOOKS += THINGINO_KOPT_REPACK_UIMAGE_LZO
endif
