/* SPDX-License-Identifier: MIT */
/* Host consistency oracle. This does not establish firmware execution. */
#include <assert.h>
#include <stdio.h>
#include "loonggpu_ih.h"
#include "production.inc"

#define S(name) LOONGGPU_SPEC_##name
#define P(name) S(PACKET_##name)

static void check_rings(void)
{
#define R(engine, bind, unbind, size) \
	{ LOONGGPU_RING_##engine, S(RING_##engine##_CB_WPTR), \
	  S(RING_##engine##_CB_RPTR), S(ICMD32_MOP_##engine), \
	  S(ICMD32_##engine##_SOP_##bind), S(ICMD32_##engine##_SOP_##unbind), \
	  S(ICMD32_##engine##_SOP_##size) }
	const u32 expected[][7] = {
		R(GPIPE, BGQ, UBGQ, GQSZ), R(CPIPE, BCQ, UBCQ, CQSZ),
		R(BPIPE, BBQ, UBBQ, BQSZ), R(XDMA, BDQ, UBDQ, DQSZ),
	};
#undef R
	assert(ARRAY_SIZE(expected) == LOONGGPU_RING_COUNT);
	for (unsigned i = 0; i < ARRAY_SIZE(expected); i++) {
		const u32 *e = expected[i];
		struct loonggpu_ring ring = { .type = e[0] };
		assert(loonggpu_ring_wptr_reg(&ring) == e[1]);
		assert(loonggpu_ring_rptr_reg(&ring) == e[2]);
		assert(loonggpu_ring_bind_cmd(&ring) == (e[3] | (e[4] << 8)));
		assert(loonggpu_ring_unbind_cmd(&ring) == (e[3] | (e[5] << 8)));
		assert(loonggpu_ring_size_cmd(&ring) == (e[3] | (e[6] << 8)));
	}
}

static void check_ih(void)
{
	/* Walk every input bit in isolation and complemented, including ignored
	 * header bits. Payload words are deliberately distinct. */
	for (unsigned bit = 0; bit < 32; bit++) {
		for (unsigned invert = 0; invert < 2; invert++) {
			u32 dw[4] = { (1U << bit) ^ (invert ? ~0U : 0U),
				      0x12345678, 0x87654321, 0xdeadbeef };
			struct loonggpu_iv iv = {0};
			loonggpu_ih_decode(dw, &iv);
#define FIELD(name) ((dw[0] & S(IH_IV_##name##_MASK)) >> S(IH_IV_##name##_SHIFT))
			assert(iv.src_id == FIELD(SRC_ID));
			assert(iv.pasid == FIELD(PASID));
			assert(iv.vmid == FIELD(VMID));
#undef FIELD
			assert(iv.src_data[0] == dw[2] && iv.src_data[1] == dw[3]);
			assert(iv.src_data[2] == dw[1] && iv.src_data[3] == dw[0]);
		}
	}
}

static int emit(unsigned kind, u32 *out, size_t capacity,
		const struct loonggpu_mqd *mqd, u64 addr, u64 value)
{
	switch (kind) {
	case 0: return loonggpu_fwq_emit_map_process(out, capacity, 0x89abcdef,
			addr, value, ~addr, 0x5a5aa5a5);
	case 1: return loonggpu_fwq_emit_map_queue(out, capacity, mqd);
	case 2: return loonggpu_fwq_emit_unmap_queue(out, capacity,
			LOONGGPU_UNMAP_FILTER_BY_PASID, 0x76543210);
	case 3: return loonggpu_fwq_emit_wb32(out, capacity, addr, (u32)value);
	case 4: return loonggpu_fwq_emit_wb64(out, capacity, addr, value);
	case 5: return loonggpu_fwq_emit_doorbell(out, capacity, 0x89abcdef, 0x76543210);
	default: assert(0); return -EINVAL;
	}
}

static void check_packets(void)
{
	const unsigned lengths[] = { P(MAP_PROCESS_DWORDS), P(MAP_QUEUE_DWORDS),
		P(UNMAP_QUEUE_DWORDS), P(WB32_DWORDS), P(WB64_DWORDS), P(DOORBELL_DWORDS) };
	/* Full-width values exercise encoding only, not address admission. */
	for (unsigned bit = 0; bit < 64; bit++) {
		u64 addr = (1ULL << bit), value = ~addr;
		struct loonggpu_mqd mqd;
		u32 words[S(MQD_DWORDS)];
		for (unsigned i = 0; i < ARRAY_SIZE(words); i++)
			words[i] = 0x10203040 + i;
		memcpy(&mqd, words, sizeof(mqd));
		for (unsigned kind = 0; kind < ARRAY_SIZE(lengths); kind++) {
			u32 expected[32];
			unsigned n = lengths[kind];
			assert(n < ARRAY_SIZE(expected));
			/* Every wire word must be assigned by its declared field. A
			 * zero-initialized oracle could hide a moved reserved field. */
			for (unsigned i = 0; i < ARRAY_SIZE(expected); i++)
				expected[i] = 0xa5a5a5a5;
			switch (kind) {
			case 0:
				expected[P(MAP_PROCESS_CMD32)] = S(SCMD32_OP_MAP_PROCESS);
				expected[P(MAP_PROCESS_PASID)] = 0x89abcdef;
				expected[P(MAP_PROCESS_RESERVED)] = 0;
				expected[P(MAP_PROCESS_PGD_LO)] = (u32)addr;
				expected[P(MAP_PROCESS_PGD_HI)] = addr >> 32;
				expected[P(MAP_PROCESS_TBA_LO)] = (u32)value;
				expected[P(MAP_PROCESS_TBA_HI)] = value >> 32;
				expected[P(MAP_PROCESS_TMA_LO)] = (u32)~addr;
				expected[P(MAP_PROCESS_TMA_HI)] = ~addr >> 32;
				expected[P(MAP_PROCESS_DBG_FLAGS)] = 0x5a5aa5a5;
				break;
			case 1:
				expected[P(MAP_QUEUE_CMD32)] = S(SCMD32_OP_MAP_QUEUE);
				memcpy(&expected[P(MAP_QUEUE_MQD_14_DWORDS)], words, sizeof(words));
				break;
			case 2:
				expected[P(UNMAP_QUEUE_CMD32)] = S(SCMD32_OP_UNMAP_QUEUE);
				expected[P(UNMAP_QUEUE_FILTER_TYPE)] = 3;
				expected[P(UNMAP_QUEUE_DATA)] = 0x76543210;
				break;
			case 3:
				expected[P(WB32_CMD32)] = S(SCMD32_OP_WB32);
				expected[P(WB32_ADDR_LO)] = (u32)addr;
				expected[P(WB32_ADDR_HI)] = addr >> 32;
				expected[P(WB32_VALUE)] = (u32)value;
				break;
			case 4:
				expected[P(WB64_CMD32)] = S(SCMD32_OP_WB64);
				expected[P(WB64_ADDR_LO)] = (u32)addr;
				expected[P(WB64_ADDR_HI)] = addr >> 32;
				expected[P(WB64_VALUE_LO)] = (u32)value;
				expected[P(WB64_VALUE_HI)] = value >> 32;
				break;
			case 5:
				expected[P(DOORBELL_CMD32)] = S(SCMD32_OP_DOORBELL);
				expected[P(DOORBELL_PASID)] = 0x89abcdef;
				expected[P(DOORBELL_QUEUE_ID)] = 0x76543210;
				break;
			}
			for (unsigned capacity = 0; capacity <= n + 2; capacity++) {
				u32 guarded[36], before[36];
				for (unsigned i = 0; i < ARRAY_SIZE(guarded); i++)
					guarded[i] = 0xaabb0000 + i;
				memcpy(before, guarded, sizeof(before));
				int ret = emit(kind, &guarded[2], capacity, &mqd, addr, value);
				if (capacity < n) {
					assert(ret == -ENOSPC);
					assert(!memcmp(guarded, before, sizeof(before)));
				} else {
					assert(ret == (int)n);
					assert(!memcmp(&guarded[2], expected, n * sizeof(u32)));
					assert(!memcmp(guarded, before, 2 * sizeof(u32)));
					assert(!memcmp(&guarded[2 + n], &before[2 + n],
						       (ARRAY_SIZE(guarded) - 2 - n) * sizeof(u32)));
				}
				assert(!memcmp(&mqd, words, sizeof(mqd)));
			}
		}
	}
}

/* Bitmap and mutex operations are single-threaded host shims here. */
static void check_vmid_pool(bool native, bool rotate)
{
	struct loonggpu_vmid_mgr mgr = { .rotate = rotate, .cursor = 5 };
	unsigned int limit = native ? LOONGGPU_LG200_FIRST_COMPUTE_VMID : S(VM_PROCESSES);
	int allocated[S(MMU_VMIDS)];

	loonggpu_vmid_mgr_init(&mgr, native);
	assert(mgr.host_limit == limit);
	assert(test_bit(S(MMU_KERNEL_VMID), mgr.used));
	for (unsigned int i = 1; i < limit; i++) {
		int vmid = loonggpu_vmid_alloc(&mgr);

		assert(vmid > (int)S(MMU_KERNEL_VMID) && (unsigned int)vmid < limit);
		for (unsigned int j = 1; j < i; j++)
			assert(allocated[j] != vmid);
		allocated[i] = vmid;
	}
	assert(loonggpu_vmid_alloc(&mgr) == -ENOSPC);
	loonggpu_vmid_free(&mgr, S(MMU_KERNEL_VMID));
	loonggpu_vmid_free(&mgr, -1);
	for (unsigned int i = limit; i <= S(MMU_VMIDS); i++)
		loonggpu_vmid_free(&mgr, i);
	assert(loonggpu_vmid_alloc(&mgr) == -ENOSPC);
	for (unsigned int i = 1; i < limit; i++)
		loonggpu_vmid_free(&mgr, allocated[i]);
	for (unsigned int i = 0; i < S(MMU_VMIDS); i++)
		assert(test_bit(i, mgr.used) == (i == S(MMU_KERNEL_VMID)));
	assert(loonggpu_vmid_alloc(&mgr) > (int)S(MMU_KERNEL_VMID));
	loonggpu_vmid_mgr_fini(&mgr);
}

int main(void)
{
	assert(!loonggpu_fwq_selftest());
	for (unsigned int native = 0; native < 2; native++)
		for (unsigned int rotate = 0; rotate < 2; rotate++)
			check_vmid_pool(native, rotate);
	check_rings();
	check_ih();
	check_packets();
	puts("PASS: VMID pool in two modes, four ring selectors, 64 IH headers, six packets x 64 values x all short/exact/spare capacities");
	return 0;
}
