/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _A5_KEYMASTER_H
#define _A5_KEYMASTER_H
#include <linux/types.h>

#define A5_KM_VERSION_FRAME_SIZE 0xa000U
#define A5_KM_GET_VERSION 0x200
#define A5_KM_SET_VERSION 0x207
struct a5_km_version_reply {
	__le32 status, api_major, api_minor, ta_major, ta_minor;
};

int a5_scm_keymaster_version(u32 app_id, bool set, struct a5_km_version_reply *reply);
#endif
