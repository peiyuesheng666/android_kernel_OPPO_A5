/* SPDX-License-Identifier: GPL-2.0-only */
/* Built in the SCM translation unit to share its lock and coherent TZ pool. */
#include "a5_keymaster.h"

/* The PBAM00 firmware uses the QSEE send-with-allowlist protocol. Inline
 * SEND_CMD exchanges carry no external FDs; their four sglist entries are zero.
 */
int a5_scm_keymaster_exchange(u32 app_id, const void *request, size_t req_len,
                             void *reply, size_t reply_len)
{
	static void *frame;
	static bool pending;
	const size_t size = A5_KM_VERSION_FRAME_SIZE, sg_size = 32;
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

	if (!request || !reply || !req_len || req_len >= size ||
	    !reply_len || reply_len > size - req_len)
		return -EINVAL;

	guard(mutex)(&qcom_scm_qseecom_call_lock);
	if (pending)
		return -EBUSY;
	if (!frame) {
		frame = qcom_tzmem_alloc(__scm->mempool, size + sg_size, GFP_KERNEL);
		if (!frame)
			return -ENOMEM;
	}
	memset(frame, 0, size + sg_size);
	memcpy(frame, request, req_len);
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
		pr_warn_ratelimited("PBAM00 Keymaster exchange: SCM %d result %#llx type %#llx\n",
				    ret, res.result, res.resp_type);
		return ret ?: -EIO;
	}
	dma_rmb();
	memcpy(reply, frame + req_len, reply_len);
	memzero_explicit(frame, size + sg_size);
	return 0;
}
