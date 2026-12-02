/* SPDX-License-Identifier: GPL-2.0-only */
/* A5-only disk protocol. Also used verbatim by the destructive-I/O host model. */
#ifndef _A5_BOOTLOG_PROTOCOL_H
#define _A5_BOOTLOG_PROTOCOL_H
#ifdef A5_BOOTLOG_HOST_TEST
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <endian.h>
#include <stddef.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t __le32;
typedef uint64_t __le64;
#define cpu_to_le32 htole32
#define cpu_to_le64 htole64
#define le32_to_cpu le32toh
#define le64_to_cpu le64toh
#define __packed __attribute__((__packed__))
static inline u32 a5p_crc_step(u32 crc, const void *data, u32 len)
{
	const u8 *p = data;
	static u32 table[256];
	static bool ready;
	u32 i, j;

	if (!ready) {
		for (i = 0; i < 256; i++) {
			u32 v = i;

			for (j = 0; j < 8; j++)
				v = (v >> 1) ^ (0xedb88320U & -(v & 1));
			table[i] = v;
		}
		ready = true;
	}
	while (len--)
		crc = table[(crc ^ *p++) & 255] ^ (crc >> 8);
	return crc;
}
#else
#include <linux/types.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/crc32.h>
#include <linux/stddef.h>
#define a5p_crc_step crc32_le
#endif

#define A5P_PAGE 4096U
#define A5P_TAIL (2U * 1024U * 1024U)
#define A5P_BANK_SPAN (1024U * 1024U)
#define A5P_BANK_BYTES (A5P_BANK_SPAN - 4U * A5P_PAGE)
#define A5P_SLOT (A5P_BANK_BYTES / 2U)
#define A5P_DATA (A5P_SLOT - A5P_PAGE)
#define A5P_ACK_BASE (A5P_TAIL - 4U * A5P_PAGE)
#define A5P_V1_SLOT (512U * 1024U)
#define A5P_V1_DATA (A5P_V1_SLOT - A5P_PAGE)
#define A5P_RECORD_MAGIC "A5LOGPART-v2"
#define A5P_ACK_MAGIC "A5LOGACK-v2"
static const u8 a5p_record_magic[16] = A5P_RECORD_MAGIC;
static const u8 a5p_ack_magic[16] = A5P_ACK_MAGIC;
static const u8 a5p_v1_magic[16] = "A5LOGPART-v1";

enum a5p_reason {
	A5P_PERIODIC = 1, A5P_BOOT_FAILURE, A5P_RESTART, A5P_SHUTDOWN,
};

struct a5p_record {
	u8 magic[16];
	__le32 version, header_bytes;
	__le64 generation;
	u8 boot_id[16];
	__le64 sequence, uptime_ns;
	__le32 reason, length, payload_crc, header_crc;
} __packed;

struct a5p_v1 {
	u8 magic[16];
	__le32 version, length, crc, sequence;
	__le64 uptime_ns;
} __packed;

struct a5p_ack {
	u8 magic[16];
	__le32 version, bank;
	__le64 generation;
	u8 boot_id[16];
	__le64 sequence;
	__le32 snapshot_crc, evidence_crc, page_crc;
} __packed;

struct a5p_bank {
	bool valid, legacy, corrupt, acked;
	unsigned int slot, valid_mask;
	u64 generation, sequence;
	u8 boot_id[16];
	u32 snapshot_crc, evidence_crc, length, reason;
};

static inline u32 a5p_crc(const void *p, u32 size)
{
	return a5p_crc_step(~0U, p, size) ^ ~0U;
}

static inline bool a5p_zero(const void *data, u32 size)
{
	const u8 *p = data;

	while (size--)
		if (*p++)
			return false;
	return true;
}

static inline u32 a5p_page_crc(const void *page, u32 hole)
{
	const u8 *p = page;
	const u32 zero = 0;
	u32 crc = a5p_crc_step(~0U, p, hole);

	crc = a5p_crc_step(crc, (const u8 *)&zero, sizeof(zero));
	return a5p_crc_step(crc, p + hole + 4, A5P_PAGE - hole - 4) ^ ~0U;
}

static inline u32 a5p_slot_offset(unsigned int bank, unsigned int slot)
{
	return bank * A5P_BANK_SPAN + slot * A5P_SLOT;
}

static inline bool a5p_record_valid(const u8 *image, unsigned int bank,
				  unsigned int slot)
{
	u32 off = a5p_slot_offset(bank, slot);
	const struct a5p_record *h = (const void *)(image + off);
	u32 len = le32_to_cpu(h->length);

	return !memcmp(h->magic, a5p_record_magic, 16) &&
		le32_to_cpu(h->version) == 2 &&
		le32_to_cpu(h->header_bytes) == sizeof(*h) &&
		le64_to_cpu(h->generation) && le64_to_cpu(h->sequence) &&
		!a5p_zero(h->boot_id, 16) && len && len <= A5P_DATA &&
		le32_to_cpu(h->reason) >= A5P_PERIODIC &&
		le32_to_cpu(h->reason) <= A5P_SHUTDOWN &&
		le32_to_cpu(h->header_crc) ==
		 a5p_page_crc(h, offsetof(struct a5p_record, header_crc)) &&
		le32_to_cpu(h->payload_crc) ==
		 a5p_crc(image + off + A5P_PAGE, len);
}

static inline bool a5p_v1_valid(const u8 *image, unsigned int slot)
{
	u32 off = slot * A5P_V1_SLOT;
	const struct a5p_v1 *h = (const void *)(image + off);
	u32 len = le32_to_cpu(h->length);

	return !memcmp(h->magic, a5p_v1_magic, 16) &&
		le32_to_cpu(h->version) == 1 && le32_to_cpu(h->sequence) &&
		len && len <= A5P_V1_DATA &&
		le32_to_cpu(h->crc) == a5p_crc(image + off + A5P_PAGE, len);
}

static inline const struct a5p_ack *a5p_ack_pair(const u8 *image,
					       unsigned int bank)
{
	const u8 *p = image + A5P_ACK_BASE + bank * 2 * A5P_PAGE;
	const struct a5p_ack *a = (const void *)p;
	/* BOTH complete, identical pages are required; a torn update fails closed. */
	if (memcmp(p, p + A5P_PAGE, A5P_PAGE) ||
	    memcmp(a->magic, a5p_ack_magic, 16) ||
	    le32_to_cpu(a->version) != 2 || le32_to_cpu(a->bank) != bank ||
	    a5p_zero(a->boot_id, 16) || !le64_to_cpu(a->sequence) ||
	    le32_to_cpu(a->page_crc) !=
	      a5p_page_crc(p, offsetof(struct a5p_ack, page_crc)))
		return NULL;
	return a;
}

static inline bool a5p_ack_matches(const struct a5p_ack *a,
				 const struct a5p_bank *b)
{
	return a && b->valid && le64_to_cpu(a->generation) == b->generation &&
		!memcmp(a->boot_id, b->boot_id, 16) &&
		le64_to_cpu(a->sequence) == b->sequence &&
		le32_to_cpu(a->snapshot_crc) == b->snapshot_crc &&
		le32_to_cpu(a->evidence_crc) == b->evidence_crc;
}

static inline int a5p_authorize_ack(unsigned int bank, int current_bank,
				   const struct a5p_bank *stored,
				   const struct a5p_bank *token)
{
	if (bank > 1)
		return -EINVAL;
	if ((int)bank == current_bank)
		return -EBUSY;
	if (!stored->valid || stored->corrupt ||
	    stored->generation != token->generation ||
	    stored->sequence != token->sequence ||
	    memcmp(stored->boot_id, token->boot_id, 16) ||
	    stored->snapshot_crc != token->snapshot_crc ||
	    stored->evidence_crc != token->evidence_crc)
		return -ESTALE;
	return 0;
}

static inline void a5p_scan_bank(const u8 *image, unsigned int bank,
				struct a5p_bank *b)
{
	unsigned int i;
	const struct a5p_record *best = NULL;

	memset(b, 0, sizeof(*b));
	for (i = 0; i < 2; i++) {
		const struct a5p_record *h =
			(const void *)(image + a5p_slot_offset(bank, i));
		if (!a5p_record_valid(image, bank, i))
			continue;
		b->valid_mask |= 1U << i;
		if (best && h->generation == best->generation &&
		    memcmp(h->boot_id, best->boot_id, 16)) {
			b->corrupt = true;
			return;
		}
		if (best && h->generation == best->generation &&
		    h->sequence == best->sequence &&
		    memcmp(h, best, sizeof(*h))) {
			b->corrupt = true;
			return;
		}
		if (!best || le64_to_cpu(h->generation) > le64_to_cpu(best->generation) ||
		    (h->generation == best->generation &&
		     le64_to_cpu(h->sequence) > le64_to_cpu(best->sequence))) {
			best = h;
			b->slot = i;
		}
	}
	if (best) {
		b->valid = true;
		b->generation = le64_to_cpu(best->generation);
		b->sequence = le64_to_cpu(best->sequence);
		memcpy(b->boot_id, best->boot_id, 16);
		b->snapshot_crc = le32_to_cpu(best->header_crc);
		b->length = le32_to_cpu(best->length);
		b->reason = le32_to_cpu(best->reason);
		b->evidence_crc = a5p_crc(image + bank * A5P_BANK_SPAN, A5P_BANK_BYTES);
	} else if (!bank) {
		const struct a5p_v1 *v1 = NULL;
		__le32 identity[4];

		b->valid_mask = 0;
		for (i = 0; i < 2; i++) {
			const struct a5p_v1 *h = (const void *)(image + i * A5P_V1_SLOT);

			if (!a5p_v1_valid(image, i))
				continue;
			b->valid_mask |= 1U << i;
			if (!v1 || le32_to_cpu(h->sequence) > le32_to_cpu(v1->sequence)) {
				v1 = h;
				b->slot = i;
			}
		}
		if (v1) {
			u32 crc = a5p_crc_step(~0U, (const u8 *)v1, sizeof(*v1));

			b->valid = b->legacy = true;
			b->sequence = le32_to_cpu(v1->sequence);
			b->length = le32_to_cpu(v1->length);
			b->snapshot_crc = a5p_crc_step(crc,
				image + b->slot * A5P_V1_SLOT + A5P_PAGE, b->length) ^ ~0U;
			b->evidence_crc = a5p_crc(image, A5P_BANK_SPAN);
			identity[0] = cpu_to_le32(b->evidence_crc);
			identity[1] = cpu_to_le32(a5p_crc(image, A5P_V1_SLOT));
			identity[2] = cpu_to_le32(a5p_crc(image + A5P_V1_SLOT, A5P_V1_SLOT));
			identity[3] = cpu_to_le32(0x3147454c); /* LEG1, not a historical boot UUID */
			memcpy(b->boot_id, identity, 16);
		}
	}
	if (!b->valid) {
		/* Unknown/nonzero headers are quarantined, never silently formatted. */
		for (i = 0; i < 2; i++)
			if (!a5p_zero(image + a5p_slot_offset(bank, i), A5P_PAGE))
				b->corrupt = true;
		if (!bank && !a5p_zero(image + A5P_V1_SLOT, A5P_PAGE))
			b->corrupt = true;
		return;
	}
	b->acked = a5p_ack_matches(a5p_ack_pair(image, bank), b);
}

static inline int a5p_pick_bank(const struct a5p_bank b[2])
{
	unsigned int i;
	int chosen = -1;

	for (i = 0; i < 2; i++) {
		if (b[i].corrupt)
			continue;
		if (!b[i].valid)
			return i;
		if (b[i].acked && (chosen < 0 || b[i].generation < b[chosen].generation))
			chosen = i;
	}
	return chosen >= 0 ? chosen : (b[0].corrupt || b[1].corrupt ? -EUCLEAN : -ENOSPC);
}

static inline u64 a5p_max_generation(const u8 *image, const struct a5p_bank b[2])
{
	u64 max = 0;
	unsigned int i, slot;

	for (i = 0; i < 2; i++) {
		const struct a5p_ack *a = a5p_ack_pair(image, i);

		if (b[i].valid && b[i].generation > max)
			max = b[i].generation;
		if (a && le64_to_cpu(a->generation) > max)
			max = le64_to_cpu(a->generation);
		/* Even conflicting banks may contain individually valid generations. */
		for (slot = 0; slot < 2; slot++) {
			const struct a5p_record *h =
				(const void *)(image + a5p_slot_offset(i, slot));

			if (a5p_record_valid(image, i, slot) &&
			    le64_to_cpu(h->generation) > max)
				max = le64_to_cpu(h->generation);
		}
	}
	return max;
}

static inline void a5p_make_record(void *page, const void *data, u32 len,
				   u64 gen, const u8 boot_id[16], u64 seq,
				   u64 uptime, enum a5p_reason reason)
{
	struct a5p_record *h = page;

	memset(page, 0, A5P_PAGE);
	memcpy(h->magic, A5P_RECORD_MAGIC, sizeof(A5P_RECORD_MAGIC));
	h->version = cpu_to_le32(2);
	h->header_bytes = cpu_to_le32(sizeof(*h));
	h->generation = cpu_to_le64(gen);
	memcpy(h->boot_id, boot_id, 16);
	h->sequence = cpu_to_le64(seq);
	h->uptime_ns = cpu_to_le64(uptime);
	h->reason = cpu_to_le32(reason);
	h->length = cpu_to_le32(len);
	h->payload_crc = cpu_to_le32(a5p_crc(data, len));
	h->header_crc = cpu_to_le32(a5p_page_crc(page,
					 offsetof(struct a5p_record, header_crc)));
}

typedef int (*a5p_write_fn)(void *, u32, const void *, u32);

/* The callback MUST make each successful write stable before returning.
 * Publish payload first; the other slot remains intact until a valid header.
 */
static inline int a5p_publish(a5p_write_fn write, void *ctx, unsigned int bank,
			     unsigned int slot, const void *head, const void *data)
{
	const struct a5p_record *h = head;
	u32 len = le32_to_cpu(h->length), off;
	int ret;

	if (bank > 1 || slot > 1 || !len || len > A5P_DATA)
		return -EINVAL;
	off = a5p_slot_offset(bank, slot);
	ret = write(ctx, off + A5P_PAGE, data, (len + A5P_PAGE - 1) & ~(A5P_PAGE - 1));
	if (ret)
		return ret;
	return write(ctx, off, head, A5P_PAGE);
}

static inline void a5p_make_ack(void *page, unsigned int bank, const struct a5p_bank *b)
{
	struct a5p_ack *a = page;

	memset(page, 0, A5P_PAGE);
	memcpy(a->magic, A5P_ACK_MAGIC, sizeof(A5P_ACK_MAGIC));
	a->version = cpu_to_le32(2);
	a->bank = cpu_to_le32(bank);
	a->generation = cpu_to_le64(b->generation);
	memcpy(a->boot_id, b->boot_id, 16);
	a->sequence = cpu_to_le64(b->sequence);
	a->snapshot_crc = cpu_to_le32(b->snapshot_crc);
	a->evidence_crc = cpu_to_le32(b->evidence_crc);
	a->page_crc = cpu_to_le32(a5p_page_crc(page, offsetof(struct a5p_ack, page_crc)));
}

static inline int a5p_publish_ack(a5p_write_fn write, void *ctx,
				 unsigned int bank, const void *page)
{
	u32 off;
	int ret;

	if (bank > 1)
		return -EINVAL;
	off = A5P_ACK_BASE + bank * 2 * A5P_PAGE;
	ret = write(ctx, off, page, A5P_PAGE);
	return ret ? ret : write(ctx, off + A5P_PAGE, page, A5P_PAGE);
}
#endif
