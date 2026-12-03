/* SPDX-License-Identifier: GPL-2.0-only */
/* Built in the SCM translation unit to share its lock and coherent TZ pool. */
#include "a5_keymaster.h"

/* The PBAM00 firmware uses the QSEE send-with-allowlist protocol. Version
 * negotiation carries no external FDs. Its four sglist entries are zero.
 */
int a5_scm_keymaster_version(u32 app_id, bool set, struct a5_km_version_reply *reply)
{
	static const __le32 set_req[] = {
		cpu_to_le32(A5_KM_SET_VERSION), cpu_to_le32(3), cpu_to_le32(1),
		cpu_to_le32(3), cpu_to_le32(1), 0,
	};
	static void *frame;
	static bool pending;
	const size_t size = A5_KM_VERSION_FRAME_SIZE, sg_size = 32;
	size_t req_len = set ? sizeof(set_req) : sizeof(__le32);
	struct qcom_scm_desc desc = {
		.owner = QSEECOM_TZ_OWNER_TZ_APPS,
		.svc = QSEECOM_TZ_SVC_APP_ID_PLACEHOLDER,
		.cmd = 6, /* TZ_APP_QSAPP_SEND_DATA_WITH_WHITELIST_ID */
		.arginfo = QCOM_SCM_ARGS(7, QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL,
					QCOM_SCM_RW, QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL),
	};
	struct qcom_scm_qseecom_resp res = {};
	phys_addr_t phys;
	int ret;

	guard(mutex)(&qcom_scm_qseecom_call_lock);
	if (pending)
		return -EBUSY;
	if (!frame) {
		frame = qcom_tzmem_alloc(__scm->mempool, size + sg_size, GFP_KERNEL);
		if (!frame)
			return -ENOMEM;
	}
	memset(frame, 0, size + sg_size);
	if (set)
		memcpy(frame, set_req, req_len);
	else
		*(__le32 *)frame = cpu_to_le32(A5_KM_GET_VERSION);
	phys = qcom_tzmem_to_phys(frame);
	desc.args[0] = app_id;
	desc.args[1] = phys;
	desc.args[2] = req_len;
	desc.args[3] = phys + req_len;
	desc.args[4] = size - req_len;
	desc.args[5] = phys + size;
	desc.args[6] = sg_size;
	dma_wmb();
	ret = qcom_scm_clk_enable();
	if (ret)
		return ret;
	ret = __qcom_scm_qseecom_call(&desc, &res);
	qcom_scm_clk_disable();
	if (ret || res.result != QSEECOM_RESULT_SUCCESS) {
		/* Keep the whole transaction pinned if firmware retained it. */
		pending = ret || res.result == QSEECOM_RESULT_INCOMPLETE ||
			  res.result == QSEECOM_RESULT_BLOCKED_ON_LISTENER || res.result == 3;
		pr_warn_ratelimited("PBAM00 Keymaster version: SCM %d result %#llx type %#llx\n",
				    ret, res.result, res.resp_type);
		return ret ?: -EIO;
	}
	dma_rmb();
	memset(reply, 0, sizeof(*reply));
	memcpy(reply, frame + req_len, set ? sizeof(reply->status) : sizeof(*reply));
	return 0;
}
