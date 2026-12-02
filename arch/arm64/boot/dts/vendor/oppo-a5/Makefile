dtb-$(CONFIG_MACH_OPPO_A5) += sdm450-pmi632.dtb
always := $(dtb-y)

# PBAM00 LK applies stock DTBO external fixups before entering Linux.
# Keep A5 labels and their phandles available to that overlay.
DTC_FLAGS_sdm450-pmi632 += -@
