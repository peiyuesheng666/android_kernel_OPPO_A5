/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SDHCI_MSM_LEGACY_ICE_H
#define _SDHCI_MSM_LEGACY_ICE_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/types.h>

/* MSM8953 legacy non-CQE transfer context at vendor register slot 0. */
#define MSM8953_ICE_DUN_LO  0x304
#define MSM8953_ICE_DUN_HI  0x308
#define MSM8953_ICE_CONTROL 0x30c
#define MSM8953_ICE_BYPASS  BIT(0)
#define MSM8953_ICE_MAX_KEYSLOT 31

struct msm8953_ice_context {
	u32 dun_lo;
	u32 dun_hi;
	u32 control;
};

/* The legacy controller encodes a 512-byte data unit as zero. */
static inline int msm8953_ice_context_build(struct msm8953_ice_context *ctx,
					   bool encrypted, unsigned int slot,
					   u64 dun)
{
	if (!encrypted) {
		ctx->dun_lo = 0;
		ctx->dun_hi = 0;
		ctx->control = MSM8953_ICE_BYPASS;
		return 0;
	}
	if (slot > MSM8953_ICE_MAX_KEYSLOT)
		return -EINVAL;
	ctx->dun_lo = (u32)dun;
	ctx->dun_hi = (u32)(dun >> 32);
	ctx->control = slot << 1;
	return 0;
}

#endif
