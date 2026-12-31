/*
 * Gen7.4.0 cold boot and HakiosGPU backend, included by adreno.c to share its page tables,
 * cache maintenance and PAS helpers. Keep the lowest OPP
 * and poll completions for gpu=1. The adreno7 probes still stop immediately.
 *
 * Hardware references: KGSL gen7_reg.h, adreno_gen7_{gmu,hfi}.c,
 * gpucc-waipio.c (Lucid OLE) and the bring-up in UniXNU's Adreno driver.
 * GPU/GMU register numbers are dwords. GCC, GPUCC and SMMU use bytes.
 */
#include "rpmh.h"

static vm_offset_t g7_cc, g7_gmu, g7_gpu, g7_smmu;
#define G7_M(n) (g7_gmu + (n) * 4 - 0x68000)
#define G7_R(n) (g7_gpu + (n) * 4)
#define G7_RESET G7_M(0x1f800)
#define G7_FW G7_M(0x1f81c)
#define G7_HFI G7_M(0x1f980)

static bool
g7_wait(vm_offset_t reg, uint32_t mask, uint32_t want, const char *name)
{
	for (unsigned i = 0; i < 10000; i++) {
		if ((rd(reg) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	printf("adreno7: timeout %s, read %#x mask %#x want %#x\n", name, rd(reg), mask, want);
	return false;
}

static void
g7_update(vm_offset_t reg, uint32_t mask, uint32_t bits)
{
	wr(reg, (rd(reg) & ~mask) | bits);
	hakios_barrier();
}

/* Do not retune a live PLL. The GMU will enable the outputs after HFI. */
static void
g7_pll(vm_offset_t base, uint32_t l, uint32_t alpha)
{
	if (rd(base) & 1) {
		return;
	}
	wr(base + 0x10, 0x44440000 | l);
	wr(base + 0x14, alpha);
	wr(base + 0x1c, 5);
	wr(base + 0x20, 0x20485699);
	wr(base + 0x24, 0x182261);
	wr(base + 0x28, 0x82aa299c);
	wr(base + 0x30, 3);
	wr(base + 0x34, 0x9000);
	wr(base + 0x38, 0x34);
	wr(base + 4, 0);
	g7_update(base, 4, 4);
}

static bool
g7_branch(vm_offset_t reg, bool delayed)
{
	g7_update(reg, 1, 1);
	spin_us(10);
	for (unsigned i = 0; i < 200; i++) {
		uint32_t v = rd(reg);
		/* Voted branches can read back 0 with CLK_OFF clear. */
		if (delayed || !(v & 0x80000000) || (v & 0xf0000000) == 0x20000000) {
			return true;
		}
		spin_us(1);
	}
	printf("adreno7: clock stopped %#x\n", rd(reg));
	return false;
}

static bool
g7_clocks(void)
{
	const struct hakios_board *b = hakios_board();
	const struct hakios_gen7 *p = &b->gen7;
	vm_offset_t gc = ml_io_map(b->clocks.gcc, 0x82000);
	vm_offset_t rsc = ml_io_map(b->rpmh.rsc, 0x10000);
	g7_cc = ml_io_map(p->gpucc, 0xa000);
	if (!gc || !rsc || !g7_cc || !b->rpmh.tcs_counts[0]) {
		return false;
	}
	uint32_t cx = rd(g7_cc + 0x9108), gx = rd(g7_cc + 0x905c);
	printf("adreno7: initial CX %#x GX %#x\n", cx, gx);
	if ((cx & 2) || (gx & 0x80000000)) {
		return false; /* already owned */
	}

	/* Use the shared active TCS. Avoid lowering a retained boot vote on
	 * shared rails. This is a short test, not a DVFS policy. */
	uint32_t addr[2], level[2];
	for (unsigned i = 0; i < 2; i++) {
		uint16_t corners[16];
		unsigned count;
		addr[i] = rpmh_resource(i ? "cx.lvl" : "mx.lvl", corners, &count);
		if (!addr[i] || count < 2 || !corners[count - 1]) {
			return false;
		}
		level[i] = count - 1;
	}
	const char *error = hakios_rpmh_send_shared(rsc, b->rpmh.tcs_offset, addr, level, 2, false);
	if (error) {
		printf("adreno7: parent rails: %s\n", error);
		return false;
	}
	printf("adreno7: MX/CX votes %u/%u, enabling CX\n", level[0], level[1]);
	g7_update(g7_cc + 0x9108, 0xf007, 0x8000);
	spin_us(1);
	if (!g7_wait(g7_cc + 0x953c, 1u << 31, 1u << 31, "CX power")) {
		return false;
	}
	g7_update(g7_cc + 0x9108, 0x800, 0x800);
	spin_us(2);
	g7_update(gc + 0x62000, 0, 3u << 15);
	spin_us(10);
	if (!g7_branch(gc + 0x81004, rd(gc + 0x81004) & 2) ||
	    !g7_branch(gc + 0x81010, false) || !g7_branch(gc + 0x81018, true)) {
		return false;
	}
	g7_pll(g7_cc, 0x1d, 0xb000);
	g7_pll(g7_cc + 0x1000, 0x34, 0x1555);
	wr(g7_cc + 0x9534, 0);

	/* Force on only for RCG update: GMU 200 MHz, hub 150 MHz, XO. */
	static const uint32_t roots[] = { 0x9318, 0x93ec, 0x9010 };
	static const uint32_t cfg[] = { 0x100602, 0x100603, 0x100001 };
	static const uint32_t branches[] = { 0x9004, 0x9144, 0x93e8, 0x913c, 0x9148, 0x911c, 0x7000 };
	for (unsigned i = 0; i < 3; i++) {
		vm_offset_t r = g7_cc + roots[i];
		if (rd(r) & 1) {
			return false;
		}
		g7_update(r, 2, 2);
		if (!g7_wait(r, 1u << 31, 0, "RCG on")) {
			return false;
		}
		g7_update(r + 4, 0x10371f, cfg[i]);
		g7_update(r, 1, 1);
		if (!g7_wait(r, 1, 0, "RCG update")) {
			return false;
		}
	}
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		if (!g7_branch(g7_cc + branches[i], branches[i] == 0x911c)) {
			printf("adreno7: GPUCC offset %#x\n", branches[i]);
			return false;
		}
	}
	for (unsigned i = 0; i < 3; i++) {
		g7_update(g7_cc + roots[i], 2, 0);
	}
	return true;
}

/* Only attach to an empty GPU SMMU. Keep the 4 KiB walks independent of
 * XNU's PAGE_SIZE. There is no reason to replace a boot firmware stream. */
static bool
g7_empty(void)
{
	smmu.base = g7_smmu;
	smmu.phys = hakios_board()->gen7.smmu;
	smmu.size = 0x40000;
	if (!smmu_layout() || smmu_page != 4096 || smmu_contexts < 2 || smmu_matches < 6 ||
	    (rd(g7_smmu + SMMU_IDR0) & 0x100) || rd(g7_smmu + SMMU_SGFSR)) {
		return false;
	}
	for (unsigned i = 0; i < smmu_matches; i++) {
		if (rd(g7_smmu + SMMU_SMR(i)) & SMMU_SMR_VALID) {
			return false;
		}
	}
	return !(rd(g7_smmu + smmu_context(&gmu_space)) & 1) &&
	       !(rd(g7_smmu + smmu_context(&core_space)) & 1);
}

static unsigned g7_slots;
static bool g7_started, g7_oob, g7_cp;
static volatile struct hfi_table *g7_hfi;

static bool
g7_context(struct gpu_space *s, unsigned asid, unsigned sid)
{
	vm_offset_t cb = g7_smmu + smmu_context(s);
	uint64_t root = s->tables[0].phys | (uint64_t)asid << 48;
	space_commit(s);
	wr(cb + 4, hakios_board()->gen7.actlr);
	wr(g7_smmu + 4096 + SMMU_CBA2R(s->context), SMMU_CBA2R_64_BIT);
	wr(g7_smmu + 4096 + SMMU_CBAR(s->context), SMMU_CBAR_STAGE_1);
	wr(cb + SMMU_CB_TCR2, SMMU_TCR2 | 0x60);
	wr(cb + SMMU_CB_TCR, SMMU_TCR_39_BITS | 2u << 30);
	wr(cb + SMMU_CB_TTBR0, (uint32_t)root);
	wr(cb + SMMU_CB_TTBR0 + 4, root >> 32);
	wr(cb + SMMU_CB_TTBR1, 0);
	wr(cb + SMMU_CB_TTBR1 + 4, 0);
	wr(cb + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(cb + SMMU_CB_MAIR1, 0);
	wr(cb + SMMU_CB_TLBIASID, asid);
	wr(cb + SMMU_CB_TLBSYNC, 0);
	hakios_barrier();
	if (!g7_wait(cb + SMMU_CB_TLBSTATUS, 1, 0, "TLB sync") || space_faulted(s) ||
	    rd(cb + SMMU_CB_TTBR0) != (uint32_t)root || rd(cb + SMMU_CB_TTBR0 + 4) != root >> 32 ||
	    rd(cb + 4) != hakios_board()->gen7.actlr ||
	    (rd(g7_smmu + 4096 + SMMU_CBAR(s->context)) & 0x30000) != 0x10000) {
		printf("adreno7: context %u rejected actlr %#x ttbr %#x:%x\n", s->context,
		    rd(cb + 4), rd(cb + 36), rd(cb + 32));
		return false;
	}
	/* Polled faults, separate ASIDs, no translation bypass for unmatched DMA. */
	wr(cb, (SMMU_SCTLR_ON & ~0x1000u) | SMMU_SCTLR_SERVE_AFTER_FAULT);
	g7_update(g7_smmu, 13, 0x402);
	if (!(rd(cb) & 1) || (rd(g7_smmu) & 0x401) != 0x400) {
		return false;
	}
	/* Bind both the main and LPAC fetch streams to the same core page tables.
	 * The secure SID pair is never attached. */
	unsigned slots = s == &core_space ? 4 : 2;
	for (unsigned i = 0; i < slots; i++) {
		unsigned slot = g7_slots++;
		uint32_t match = SMMU_SMR_VALID | (sid + i / 2) | ((i & 1) << 10);
		wr(g7_smmu + SMMU_S2CR(slot), SMMU_S2CR_FAULT);
		wr(g7_smmu + SMMU_SMR(slot), match);
		wr(g7_smmu + SMMU_S2CR(slot), s->context);
		hakios_barrier();
		if (rd(g7_smmu + SMMU_SMR(slot)) != match ||
		    (rd(g7_smmu + SMMU_S2CR(slot)) & 0x300ff) != s->context) {
			printf("adreno7: slot %u rejected\n", slot);
			return false;
		}
	}
	printf("adreno7: context %u ASID %u streams %#x/%#x%s\n", s->context, asid, sid, sid | 0x400,
	    slots == 4 ? " and LPAC 1/0x401" : "");
	return true;
}

/* On return, fault the streams before the loader can reuse our wired pages.
 * Keep the tables pinned even on a timeout. No late allocation in panic. */
static void
g7_stop(void)
{
	if (g7_cp) {
		if (!(rd(G7_M(0x1f8d0)) & 3)) {
			wr(G7_R(0x808), 3); /* halt SQE before releasing GX */
			hakios_barrier();
		}
		g7_cp = false;
	}
	if (g7_oob) {
		wr(G7_M(0x1f994), 1u << 31);
		hakios_barrier();
		g7_oob = false;
	}
	if (g7_started) {
		wr(G7_RESET, 1);
		hakios_barrier();
		g7_started = false;
	}
	while (g7_slots) {
		wr(g7_smmu + SMMU_S2CR(--g7_slots), SMMU_S2CR_FAULT);
		hakios_barrier();
	}
}

#define G7_HFI_IOVA 0x60002000u
#define G7_LOG_IOVA 0x60006000u

static bool
g7_load(void)
{
	uint64_t size = 0;
	const uint8_t *fw = image_file("fw", "gmu_gen70000.bin", &size);
	struct gpu_block cache, dummy;
	if (!fw || !size || size > 0x100000 || !g7_empty() ||
	    !block_new(&gmu_space, &cache, 0x4000, 0xffc000, PTE_GMU) ||
	    !block_new(&gmu_space, &dummy, 0x60000000, 0x2000, PTE_GMU) ||
	    !block_new(&gmu_space, &gmu_hfi, G7_HFI_IOVA, 0x4000, PTE_GMU) ||
	    !block_new(&gmu_space, &gmu_log, G7_LOG_IOVA, 0x4000, PTE_GMU)) {
		return false;
	}
	g7_hfi = (volatile struct hfi_table *)block_uncached(&gmu_hfi);
	if (!g7_hfi || !g7_context(&gmu_space, 1, 5)) {
		return false;
	}

	/* Only the two TCM apertures and our own cache are valid destinations.
	 * Zero-size records declare preallocations, not data to copy. */
	unsigned regions = 0;
	for (uint64_t at = 0; at < size;) {
		struct gmu_firmware_block h;
		if (size - at < sizeof(h)) {
			return false;
		}
		memcpy(&h, fw + at, sizeof(h));
		at += sizeof(h);
		if (!h.size) {
			if (h.type != GMU_FIRMWARE_NEEDS && h.type != GMU_FIRMWARE_NEEDS_KEPT) {
				return false;
			}
			continue;
		}
		if (h.size > size - at || ((h.address | h.size) & 3)) {
			return false;
		}
		uint64_t end = (uint64_t)h.address + h.size;
		vm_offset_t dst;
		if (end <= 0x4000) {
			dst = G7_M(0x1b400) + h.address;
			regions |= 1;
		} else if (h.address >= 0x10004000 && end <= 0x10008000) {
			dst = G7_M(0x1c400) + (h.address - 0x10004000);
			regions |= 2;
		} else if (h.address >= cache.address && end <= cache.address + cache.size) {
			memcpy((void *)(cache.memory + h.address - cache.address), fw + at, h.size);
			to_memory(cache.memory + h.address - cache.address, h.size);
			regions |= 4;
			at += h.size;
			continue;
		} else {
			return false;
		}
		for (unsigned off = 0; off < h.size; off += 4) {
			uint32_t word;
			memcpy(&word, fw + at + off, sizeof(word));
			wr(dst + off, word);
		}
		at += h.size;
	}
	hakios_barrier();
	printf("adreno7: GMU bytes %llu core %#x HFI version %#x\n", size, rd(G7_M(0x1d3f8)), rd(G7_M(0x1d3fc)));
	return regions == 7;
}

static bool
g7_boot(const struct hakios_gen7 *p)
{
	vm_offset_t rsc = ml_io_map(p->rscc, 0x10000);
	vm_offset_t pd = ml_io_map(p->pdc, 0x10000);
	vm_offset_t misc = ml_io_map(p->cx_misc, 0x1000);
	if (!rsc || !pd || !misc || rd(rsc + 0x404)) {
		return false;
	}
	/* Gen7 RSC sleep/wake program and its handshake with the PDC. */
	static const uint32_t seq[] = { 0xeaaae5a0, 0xe1a1ebab, 0xa2e0a581, 0xecac82e2, 0x0020edad };
	wr(rsc + 0x10, 1u << 24);
	wr(rsc + 0x2c, 1);
	for (unsigned i = 0; i < 3; i++) {
		wr(rsc + 0x38 + 8 * i, i == 2 ? 0x80000000 : 0);
		wr(rsc + 0x34 + 8 * i, 0);
	}
	wr(rsc + 0x400, 0);
	wr(rsc + 0x20, 0x4520);
	wr(rsc + 0x24, 0x4510);
	wr(rsc + 0x28, 0x4514);
	for (unsigned i = 0; i < 5; i++) {
		wr(rsc + 0x600 + i * 4, seq[i]);
	}
	wr(pd + 0x4520, 0);
	wr(pd + 0x4500, 0x80000001);
	wr(G7_M(0x1f8f1), 1);
	wr(G7_M(0x1f8f0), 1);
	wr(misc + 0xe4, 1);
	hakios_barrier();
	if (!g7_load()) {
		printf("adreno7: GMU memory setup failed\n");
		return false;
	}

	/* HFI v2 table: space for 17 headers, three queues live. The first
	 * 4 KiB ring starts after the table rounded up to 16 bytes. */
	g7_hfi->words = sizeof(*g7_hfi) / 4;
	g7_hfi->first_queue = 6;
	g7_hfi->queue_words = sizeof(struct hfi_queue) / 4;
	g7_hfi->queues = g7_hfi->active_queues = HFI_QUEUES;
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		volatile struct hfi_queue *q = &g7_hfi->queue[i];
		q->status = 1;
		q->start = G7_HFI_IOVA + HFI_QUEUE_AT(i);
		q->type = (i == 2 ? 40 : 10) << 8 | i;
		q->words = HFI_QUEUE_WORDS;
	}
	wr(G7_FW, 0);
	wr(G7_M(0x1f801), 2); /* cold boot */
	wr(G7_M(0x1f984), 1);
	wr(G7_M(0x1f82d), 0x4052);
	wr(G7_M(0x1f9cf), (p->chip_id & 0xffff0000) | ((p->chip_id & 0xff) << 8));
	wr(G7_M(0x1f9ce), 0);
	wr(G7_M(0x23b11), 0x80c808a0);
	wr(G7_M(0x1f40f), 1);
	wr(G7_M(0x1f400), 1);
	wr(G7_M(0x1f401), 1);
	wr(G7_R(0x3c45), 0); /* release CX GBIF halt before first fetch */
	wr(G7_M(0x1f985), G7_HFI_IOVA);
	wr(G7_M(0x1f9cd), G7_LOG_IOVA | 3);
	hakios_barrier();
	if (rd(G7_R(0x3c45)) || rd(G7_RESET) != 1 || rd(G7_FW)) {
		return false;
	}
	printf("adreno7: releasing CM3 reset\n");
	g7_started = true;
	wr(G7_RESET, 0);
	hakios_barrier();
	if (!g7_wait(G7_FW, 0xfff, 0x100, "GMU FW_INIT_RESULT")) {
		return false;
	}
	wr(G7_M(0x1f986), 1);
	hakios_barrier();
	if (!g7_wait(G7_HFI, 1, 1, "HFI_CTRL_STATUS")) {
		return false;
	}
	printf("adreno7: GMU PASS fw %#x hfi %#x\n", rd(G7_FW), rd(G7_HFI));
	return true;
}

/* One request outstanding. The short probe never wraps either queue.
 * Poll shared memory so no GIC routing is needed. A ready bit alone is
 * insufficient: require the matching sequence and the firmware's verdict. */
static bool
g7_send(uint32_t id, const void *packet, unsigned words)
{
	const uint32_t *msg = packet;
	volatile struct hfi_queue *tx = &g7_hfi->queue[0], *rx = &g7_hfi->queue[1];
	volatile uint32_t *cmd = (volatile uint32_t *)((vm_offset_t)g7_hfi + HFI_QUEUE_AT(0));
	volatile uint32_t *ack = cmd + HFI_QUEUE_WORDS;
	unsigned at = tx->write, count = (words + 3) & ~3u;
	if ((at & 3) || at >= HFI_QUEUE_WORDS || tx->read != at || words == 0 || words > 255 || at + count >= HFI_QUEUE_WORDS) {
		return false;
	}
	uint32_t serial = ++hfi_number;
	cmd[at] = id | words << 8 | serial << 20;
	for (unsigned i = 1; i < count; i++) {
		cmd[at + i] = i < words ? msg[i] : 0xfafafafa;
	}
	hakios_barrier();
	tx->write = at + count;
	hakios_barrier();
	wr(G7_M(0x1f994), 1);
	for (unsigned i = 0; i < 5000; i++) {
		spin_us(20);
		unsigned r = rx->read, w = rx->write;
		if (r == w) {
			continue;
		}
		hakios_barrier();
		if (((r | w) & 3) || r > w || w >= HFI_QUEUE_WORDS || w - r < 4) {
			return false;
		}
		uint32_t h = ack[r], orig = ack[r + 1], result = ack[r + 2];
		unsigned n = (h >> 8) & 255;
		printf("adreno7: HFI %u reply %#x request %#x result %#x\n", id, h, orig, result);
		if (n < 3 || ((n + 3) & ~3u) > w - r || (h & 255) == HFI_ERROR ||
		    ((h >> 16) & 15) != HFI_ANSWER || orig != (id | words << 8 | serial << 20) || result) {
			return false;
		}
		rx->read = r + ((n + 3) & ~3u);
		hakios_barrier();
		return true;
	}
	printf("adreno7: no HFI %u ack, tx %u/%u fw %#x\n", id, tx->read, tx->write, rd(G7_FW));
	return false;
}

/* BCM throughput commands are in units from this boot's command database.
 * ACV is a bit vote. Commit the last command of each virtual clock domain. */
static bool
g7_bandwidth(struct hfi_bw_table *bw, uint32_t kbps)
{
	static const char *const names[] = { "SH0", "MC0", "ACV", "CN0" };
	static const unsigned widths[] = { 16, 4, 0, 4 };
	uint8_t vcd[4];
	for (unsigned i = 0; i < 4; i++) {
		unsigned slave, len;
		const struct cmd_db_entry *e = hakios_cmd_db_find(cmd_db, CMD_DB_SIZE, names[i], CMD_DB_BCM, &slave);
		if (!e || !e->address) {
			return false;
		}
		const uint8_t *aux = hakios_cmd_db_data(cmd_db, CMD_DB_SIZE, slave, e, &len);
		if (!aux || len != 8) {
			return false;
		}
		uint32_t unit;
		memcpy(&unit, aux, 4);
		unsigned width = aux[4] | aux[5] << 8;
		vcd[i] = aux[6];
		uint64_t peak = 8;
		if (widths[i]) {
			if (!unit || !width) {
				return false;
			}
			peak = (uint64_t)(i == 3 ? 100 : kbps) * width / widths[i] * 1000 / unit;
			peak = peak ? peak : 1;
		}
		if (peak > 0x3fff) {
			peak = 0x3fff;
		}
		if (i == 3) {
			bw->cnoc_address[0] = e->address;
			bw->cnoc_data[0][0] = 0x40000000;
			bw->cnoc_data[1][0] = 0x60000000 | peak;
		} else {
			bw->ddr_address[i] = e->address;
			bw->ddr_data[1][i] = 0x20000000 | peak;
		}
	}
	for (unsigned i = 0; i < 3; i++) {
		if (i == 2 || vcd[i] != vcd[i + 1]) {
			bw->ddr_wait |= 1u << i;
			bw->ddr_data[0][i] = 0x40000000;
			bw->ddr_data[1][i] |= 0x40000000;
		}
	}
	return true;
}

static bool
g7_power(const struct hakios_gen7 *p)
{
	/* Off plus the lowest advertised GPU operating point. In the Gen7
	 * perf table the second GPU word is a CX index, not the A6xx ACD. */
	struct hfi_perf_table perf = { .gpu_levels = 2, .gmu_levels = 3 };
	struct hfi_bw_table bw = { .levels = 2, .cnoc_commands = 1, .ddr_commands = 3, .cnoc_wait = 1 };
	uint16_t gfx[16], cx[16], mx[16];
	unsigned ng, nc, nm;
	uint32_t start[2] = { 0 }, vote[] = { 0, 1, 1, 1 };
	if (!rpmh_resource("gfx.lvl", gfx, &ng) || !rpmh_resource("cx.lvl", cx, &nc) ||
	    !rpmh_resource("mx.lvl", mx, &nm) || !g7_bandwidth(&bw, p->bus_kbps) ||
	    !rail_vote(p->gfx_level, gfx, ng, mx, nm, &perf.gpu[1].vote) ||
	    !rail_vote(64, cx, nc, mx, nm, &perf.gmu[1].vote) ||
	    !rail_vote(128, cx, nc, mx, nm, &perf.gmu[2].vote)) {
		printf("adreno7: no usable power table\n");
		return false;
	}
	unsigned index = 0;
	while (index < nc && cx[index] < p->cx_level) {
		index++;
	}
	if (index == nc) {
		return false;
	}
	perf.gpu[1].acd = index;
	perf.gpu[1].khz = p->min_khz;
	perf.gmu[1].khz = 200000;
	perf.gmu[2].khz = 500000;
	printf("adreno7: requesting %u kHz gfx %#x cx %u\n", p->min_khz, perf.gpu[1].vote, index);
	if (!g7_send(HFI_PERF_TABLE, &perf, sizeof(perf) / 4) ||
	    !g7_send(HFI_BW_TABLE, &bw, sizeof(bw) / 4) ||
	    !g7_send(HFI_CORE_FW_START, start, 2) ||
	    !g7_send(HFI_GX_BW_PERF_VOTE, vote, 4)) {
		return false;
	}
	/* The host may not access any GX registers before OOB GPU ACK. */
	wr(G7_M(0x1f991), 1u << 31);
	if (rd(G7_M(0x1f992)) & (1u << 31)) {
		return false;
	}
	g7_oob = true;
	wr(G7_M(0x1f994), 1u << 30);
	if (!g7_wait(G7_M(0x1f992), 1u << 31, 1u << 31, "GPU OOB")) {
		return false;
	}
	wr(G7_M(0x1f991), 1u << 31);
	if (!g7_send(HFI_START, start, 1) || !g7_wait(G7_M(0x1f8d0), 3, 0, "GX power/clock")) {
		return false;
	}
	printf("adreno7: GX PASS power %#x RBBM status %#x\n", rd(G7_M(0x1f8d0)), rd(G7_R(0x210)));
	return true;
}

/* Only the kernel writes the ring. Keep KGSL gen7_0_0_protected_regs
 * active for both the bootstrap and the Gen7.4.0 client's indirect buffers. */
static const uint32_t g7_protect[CP_PROTECT_SLOTS] = {
	PROTECT_RDONLY(0, 0x4ff), PROTECT_RDONLY(0x50b, 0x58), PROTECT_NORDWR(0x50e, 0),
	PROTECT_NORDWR(0x510, 0), PROTECT_NORDWR(0x534, 0), PROTECT_RDONLY(0x5fb, 0x9d),
	PROTECT_NORDWR(0x699, 0x1e9), PROTECT_NORDWR(0x8a0, 8), PROTECT_NORDWR(0x8ab, 0x24),
	PROTECT_RDONLY(0x8d0, 0x170), PROTECT_NORDWR(0x900, 0x4d), PROTECT_NORDWR(0x98d, 0xb2),
	PROTECT_NORDWR(0xa41, 0x1be), PROTECT_NORDWR(0xdf0, 1), PROTECT_NORDWR(0xe01, 0),
	PROTECT_NORDWR(0xe07, 8), PROTECT_NORDWR(0x3c00, 0xc3), PROTECT_RDONLY(0x3cc4, 0x1fff),
	PROTECT_NORDWR(0x8630, 0x1cf), PROTECT_NORDWR(0x8e00, 0), PROTECT_NORDWR(0x8e08, 0),
	PROTECT_NORDWR(0x8e50, 0x1f), PROTECT_NORDWR(0x8e80, 0x280), PROTECT_NORDWR(0x9624, 0x1db),
	PROTECT_NORDWR(0x9e40, 0), PROTECT_NORDWR(0x9e64, 0xd), PROTECT_NORDWR(0x9e78, 0x187),
	PROTECT_NORDWR(0xa630, 0x1cf), PROTECT_NORDWR(0xae02, 0), PROTECT_NORDWR(0xae50, 0xf),
	PROTECT_NORDWR(0xae66, 3), PROTECT_NORDWR(0xae6f, 3), PROTECT_NORDWR(0xb604, 3),
	PROTECT_NORDWR(0xec00, 0xfff), PROTECT_RDONLY(0xfc00, 0x1fff), PROTECT_NORDWR(0x18400, 0x53),
	PROTECT_RDONLY(0x18454, 4), PROTECT_NORDWR(0x18459, 0x1fff), PROTECT_NORDWR(0x1a459, 0x1fff),
	PROTECT_NORDWR(0x1c459, 0x1fff), PROTECT_NORDWR(0x1f400, 0x443), PROTECT_RDONLY(0x1f844, 0x7b),
	PROTECT_NORDWR(0x1f860, 0), PROTECT_NORDWR(0x1f878, 0x2a),
	[47] = PROTECT_NORDWR(0x1f8c0, 0)
};

#include "mdt.h"

/* A730 ZAP is split with its hash segment last. Pass the original signed
 * MDT to PAS. No fallback to a previous boot's authentication. */
static bool
g7_zap(const struct hakios_gen7 *p)
{
	uint64_t bytes = 0, size = 0, answer = 0;
	const uint8_t *header = image_file("fw", "a730_zap.mdt", &bytes);
	const uint8_t *code = image_file("fw", "a730_zap.b01", &size);
	uint32_t hashes;
	struct elf_segment seg;
	vm_offset_t meta = 0;
	if (!code || !size || mdt_segment_count(header, bytes, 3, PAGE_SIZE) != 3 ||
	    !mdt_split_header(header, 3, bytes, &hashes)) {
		return false;
	}
	mdt_segment(header, 1, &seg);
	if (!mdt_loaded(&seg) || !(seg.flags & (1u << 27)) || seg.file_size != size ||
	    !mdt_within(&seg, seg.paddr, 4096) || !p->zap_base || (p->zap_base & 4095) ||
	    p->zap_size < 4096 || pmap_valid_page(p->zap_base >> PAGE_SHIFT)) {
		printf("adreno7: invalid zap segment or reservation\n");
		return false;
	}
	if (kmem_alloc(kernel_map, &meta, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)meta, header, bytes);
	to_memory(meta, PAGE_SIZE);
	if (scm("to check the Gen7 ZAP header", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE,
	    SCM_VALUE_AND_BUFFER, PAS_GPU, kvtophys(meta), 0, &answer) || answer ||
	    scm("to reserve the Gen7 ZAP page", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP,
	    SCM_THREE_VALUES, PAS_GPU, p->zap_base, 4096, &answer) || answer) {
		return false;
	}
	volatile uint8_t *dst = (volatile uint8_t *)ml_io_map_wcomb(p->zap_base, 4096);
	if (!dst) {
		return false;
	}
	for (unsigned i = 0; i < seg.memory_size; i++) {
		dst[i] = i < size ? code[i] : 0;
	}
	hakios_barrier();
	if (scm("to authenticate Gen7 ZAP", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET,
	    SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer) || answer) {
		return false;
	}
	printf("adreno7: PAS13 ZAP authenticated\n");
	return true;
}

static void
g7_pair(unsigned reg, uint64_t value)
{
	wr(G7_R(reg), (uint32_t)value);
	wr(G7_R(reg + 1), value >> 32);
}

#define G7_IMAGE 0x18000000u
#define G7_GUARD 64u
static struct gpu_block g7_image;
static uint32_t g7_pitch, g7_rows;
static const uint32_t g7_colors[] = { 0xffe06020, 0xff20b870, 0xff2070e0 };

extern void MiniIOMobileFramebufferPanel(uint32_t *width, uint32_t *height);

static bool
g7_layout(uint32_t width, uint32_t height, bool draw_3d)
{
	if (!width || !height || width > 8192 || height > 8192 ||
	    width * height > 8 * 1024 * 1024) {
		return false;
	}
	/* The 3D target has its own pitch. CP_MEMCPY can place its rows
	 * directly in the native packed layout, even on odd-sized panels. */
	if (draw_3d) {
		g7_pitch = width * 4;
		g7_rows = height;
		return true;
	}
	/* Solid fills have no horizontal variation. Group whole scanlines so the
	 * 64-byte RB pitch can also describe tightly packed 32-bit boot surfaces.
	 * No padding to strip, and the final scanline must fit too. */
	uint32_t pitch = width * 4;
	while (pitch & 63) {
		if (height & 1) {
			return false;
		}
		pitch *= 2;
		height /= 2;
	}
	if (pitch / 4 > 16384 || height < 3) {
		return false;
	}
	g7_pitch = pitch;
	g7_rows = height;
	return true;
}

static bool g7_draw_prepare(uint32_t test);

static bool
g7_surface(uint32_t test)
{
	bool draw_3d = test >= 7;
	uint32_t width, height;
	MiniIOMobileFramebufferPanel(&width, &height);
	if (!g7_layout(width, height, draw_3d) ||
	    !block_new(&core_space, &g7_image, G7_IMAGE, g7_pitch * g7_rows + 2 * G7_GUARD, PTE_CORE)) {
		printf("adreno7: cannot allocate image %ux%u\n", width, height);
		return false;
	}
	/* block_new zeroes the image. Only the GPU writes the colours. */
	printf("adreno7: panel %ux%u %s pitch %u rows %u\n", width, height,
	    draw_3d ? "packed" : "RB", g7_pitch, g7_rows);
	return !draw_3d || g7_draw_prepare(test);
}

/* No IFPC or context switching here. The restore list still needs its
 * four-word lock/header and the terminating dynamic counter triplet. */
#define G7_RESTORE (CORE_SCRATCH_ADDRESS + 4096)
static bool
g7_prepare(uint32_t test)
{
	uint64_t bytes = 0;
	const uint8_t *fw = image_file("fw", "a730_sqe.fw", &bytes);
	if (!fw || bytes < 8 || bytes > 0x20000 || (bytes & 3) ||
	    !block_new(&core_space, &core_sqe, CORE_SQE_ADDRESS, bytes - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_scratch, CORE_SCRATCH_ADDRESS, 8192, PTE_CORE) ||
	    !block_new(&core_space, &core_target, CORE_TARGET_ADDRESS, 4096, PTE_CORE)) {
		return false;
	}
	/* The first word is the file header. SQE fetch starts at byte four. */
	memcpy((void *)core_sqe.memory, fw + 4, bytes - 4);
	to_memory(core_sqe.memory, core_sqe.size);
	uint32_t *restore = (uint32_t *)(core_scratch.memory + 4096);
	restore[3] = 1u << 16;
	restore[4] = 0;
	restore[5] = 0x500;
	restore[6] = 1;
	to_memory(core_scratch.memory, core_scratch.size);
	return (test < 5 || g7_surface(test)) && g7_context(&core_space, G7_CORE_ASID, 0);
}

static bool g7_animating;

/* No timestamp packet before the authenticated transition. Drain both
 * the ring and the engine. A drained ring alone cannot prove a store. */
static bool
g7_drain(const char *phase)
{
	/* Each submission fits in an empty ring. Flush both spans on wrap. */
	ring_send_to(G7_R(0x807));
	hakios_barrier();
	if (!g7_wait(G7_R(0x806), ~0u, ring_at, phase) ||
	    !g7_wait(G7_R(0x210), 1u << 23, 0, "RBBM busy") || rd(G7_R(0x821))) {
		wr(G7_R(0x908), 0);
		uint32_t pc = rd(G7_R(0x909)), cmd = rd(G7_R(0x909));
		wr(G7_R(0xa87), 0);
		uint32_t bv = rd(G7_R(0xa88));
		printf("adreno7: SQE pc %#x packet %#x BV %#x status %#x protect %#x GBIF %#x/%#x fence %#x\n",
		    pc, cmd, bv, rd(G7_R(0x825)), rd(G7_R(0x824)), rd(G7_R(0x3c46)), rd(G7_R(0x17)), rd(G7_M(0x23b13)));
		printf("adreno7: wptr %u SQE control %#x base %#x clock %#x PLL %#x/%#x\n",
		    rd(G7_R(0x807)), rd(G7_R(0x808)), rd(G7_R(0x830)), rd(g7_cc + 0x90a8), rd(g7_cc), rd(g7_cc + 0x1000));
		printf("adreno7: %s rptr %u/%u status %#x CP fault %#x irq %#x\n", phase,
		    rd(G7_R(0x806)), ring_at, rd(G7_R(0x210)), rd(G7_R(0x821)), rd(G7_R(0x201)));
		return false;
	}
	if (!g7_animating) {
		printf("adreno7: %s drained %u\n", phase, ring_at);
	}
	return !space_faulted(&core_space);
}

static bool
g7_finish(volatile uint32_t *target, const char *phase)
{
	/* A fence in the uncached target proves the clean reached memory
	 * before CPU readback, independently of ring progress. */
	static uint32_t sequence = 0x7b117;
	/* A previous draw's completion must never release the next buffer. */
	uint32_t expected = sequence++;
	ring_command(CP_EVENT_WRITE, 1);
	ring(33); /* CCU_CLEAN_COLOR */
	ring_command(CP_EVENT_WRITE, 4);
	ring(49 | (1u << 27)); /* CACHE_CLEAN with a 32-bit completion write */
	ring(CORE_TARGET_ADDRESS + 64);
	ring(0);
	ring(expected);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!g7_drain(phase)) {
		return false;
	}
	for (unsigned i = 0; i < 1000 && target[16] != expected; i++) {
		spin_us(10);
	}
	hakios_barrier();
	if (target[16] != expected) {
		printf("adreno7: %s missing fence, read %#x\n", phase, target[16]);
		return false;
	}
	return true;
}

/* Shared by the packed frame copy and the 3D target's per-row copies.
 * Only fixed kernel-owned IOVAs are submitted, never an address from a boot arg. */
static void
g7_memcpy(uint32_t src, uint32_t dst, uint32_t words)
{
	ring_command(0x75, 5); /* CP_MEMCPY */
	ring(words);
	ring(src);
	ring(0);
	ring(dst);
	ring(0);
}

static void
g7_wait_writes(void)
{
	ring_command(0x12, 0); /* CP_WAIT_MEM_WRITES */
	ring_command(CP_WAIT_FOR_IDLE, 0);
}

#define G7_SCANOUT 0x20000000u
#include "adreno_gen7_draw.h"

/* A7xx uses different SP, TPL1, CCU and event encodings from the A6xx
 * blitter. See Freedreno a6xx.xml and Turnip r2d_setup_common. */
static void
g7_fill(uint32_t top, uint32_t end, uint32_t color)
{
	ring_register(GRAS_2D_DST_TL, top << 16);
	ring_register(GRAS_2D_DST_BR, ((end - 1) << 16) | (g7_pitch / 4 - 1));
	ring_register(RB_2D_SRC_SOLID_C0, (color >> 16) & 255);
	ring_register(RB_2D_SRC_SOLID_C0 + 1, (color >> 8) & 255);
	ring_register(RB_2D_SRC_SOLID_C0 + 2, color & 255);
	ring_register(RB_2D_SRC_SOLID_C0 + 3, color >> 24);
	ring_command(CP_BLIT, 1);
	ring(3); /* BLIT_OP_SCALE with solid source */
}

static bool
g7_check_pixels(const volatile uint32_t *pixels)
{
	if (g7_tile.memory) {
		return g7_draw_frame(pixels);
	}
	uint32_t at = 0;
	for (unsigned band = 0; band < 3; band++) {
		uint32_t end = ((band + 1) * g7_rows / 3) * (g7_pitch / 4);
		for (; at < end; at++) {
			uint32_t value = pixels[at];
			if (value != g7_colors[band]) {
				printf("adreno7: pixel %u expected %#x got %#x\n", at, g7_colors[band], value);
				return false;
			}
		}
	}
	return true;
}

static bool
g7_draw(volatile uint32_t *target)
{
	ring_command(CP_SET_MARKER, 1);
	ring(0xc); /* BLIT2DSCALE */
	/* Four CCUs, each with a 256 KiB depth cache in sysmem mode. */
	ring_register(0x88e5, (1024u / 4) << 23); /* RB_CCU_CNTL2, colour offset */
	ring_register(RB_2D_PIXEL_CNTL, 0);
	ring_register(RB_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(GRAS_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(0xb2d2, 1u << 29); /* TPL1_2D_SRC_CNTL, TEX_2D */
	ring_register(0xa9bf, FORMAT_8888 << 3 | 0xfu << 12); /* SP_2D_DST_FORMAT */
	ring_register(RB_2D_DST_INFO, DST_BGRA_LINEAR);
	ring_register(RB_2D_DST, G7_IMAGE + G7_GUARD);
	ring_register(RB_2D_DST + 1, 0);
	ring_register(RB_2D_DST_PITCH, g7_pitch >> 6);
	for (unsigned i = 0; i < 3; i++) {
		g7_fill(i * g7_rows / 3, (i + 1) * g7_rows / 3, g7_colors[i]);
	}
	return g7_finish(target, "CP_BLIT");
}

static bool
g7_verify_frame(volatile uint32_t *target)
{
	hakios_cache_invalidate(g7_image.memory, g7_image.memory + g7_image.size);
	const volatile uint32_t *base = (const volatile uint32_t *)g7_image.memory;
	uint32_t words = g7_pitch * g7_rows / 4;
	if (!g7_tile.memory) {
		printf("adreno7: fence %#x samples %#x/%#x/%#x\n", target[16],
		    base[G7_GUARD / 4], base[G7_GUARD / 4 + words / 2], base[G7_GUARD / 4 + words - 1]);
	}
	if (!g7_check_pixels(base + G7_GUARD / 4)) {
		return false;
	}
	for (unsigned i = 0; i < G7_GUARD / 4; i++) {
		if (base[i] || base[G7_GUARD / 4 + words + i]) {
			printf("adreno7: image guard overwritten\n");
			return false;
		}
	}
	printf("adreno7: %s verified %u pixels and guards\n", g7_tile.memory ? g7_draw_name() : "CP_BLIT", words);
	return true;
}

#define G7_COPY_BYTES (64u * 1024)
extern const volatile uint32_t *MiniIOMobileFramebufferTake(uint32_t bytes, uint64_t *physical);

/* The SQE copies the verified image. Keep even the largest accepted frame
 * below the non-wrapping probe ring limit, including its initial commands. */
static bool
g7_copy(uint32_t bytes)
{
	uint32_t packets = (bytes + G7_COPY_BYTES - 1) / G7_COPY_BYTES;
	if (!bytes || (bytes & 3) || bytes > 32u * 1024 * 1024 ||
	    ring_at + packets * 6 + 2 >= RING_WORDS) {
		return false;
	}
	for (uint32_t offset = 0; offset < bytes; offset += G7_COPY_BYTES) {
		uint32_t left = bytes - offset;
		g7_memcpy(G7_IMAGE + G7_GUARD + offset, G7_SCANOUT + offset,
		    (left < G7_COPY_BYTES ? left : G7_COPY_BYTES) / 4);
	}
	g7_wait_writes();
	return true;
}

static bool
g7_present(volatile uint32_t *target)
{
	/* Only add the scanout mapping after the private frame and its guards
	 * passed. The display controller keeps scanning the boot address. */
	uint32_t bytes = g7_pitch * g7_rows;
	uint64_t phys;
	const volatile uint32_t *screen = MiniIOMobileFramebufferTake(bytes, &phys);
	if (!screen || phys > PTE_ADDRESS - bytes) {
		printf("adreno7: no packed boot framebuffer\n");
		return false;
	}
	hakios_barrier();
	for (uint32_t offset = 0; offset < bytes; offset += 4096) {
		if (!space_map(&core_space, G7_SCANOUT + offset, phys + offset, PTE_CORE)) {
			return false;
		}
	}
	space_commit(&core_space);
	vm_offset_t cb = g7_smmu + smmu_context(&core_space);
	wr(cb + SMMU_CB_TLBIASID, G7_CORE_ASID); /* same ASID as g7_context */
	wr(cb + SMMU_CB_TLBSYNC, 0);
	hakios_barrier();
	if (!g7_wait(cb + SMMU_CB_TLBSTATUS, 1, 0, "scanout TLB sync") ||
	    !g7_copy(bytes) || !g7_drain("CP_MEMCPY")) {
		return false;
	}
	hakios_barrier();
	if (!g7_check_pixels(screen)) {
		return false;
	}
	printf("adreno7: CP_MEMCPY verified %u scanout bytes\n", bytes);
	if (!g7_spare.memory) {
		return true;
	}
	g7_animating = true;
	bool ok = g7_animate(target, screen);
	g7_animating = false;
	return ok;
}

static bool
g7_command(const struct hakios_gen7 *p, uint32_t test)
{
	volatile uint32_t *target = (volatile uint32_t *)block_uncached(&core_target);
	if (!target || target[1]) {
		return false;
	}
	target[0] = 0x11223344;
	target[2] = 0x55667788;
	hakios_barrier();
	/* Gen7 GBIF, UCHE and CP control from KGSL. Keep clock gating off
	 * for the probe, mask interrupts and leave the render pipes idle. */
	wr(G7_R(0x3c45), 0);
	wr(G7_R(0x16), 0);
	wr(G7_R(0x38), 0);
	wr(G7_R(0xae), 0);
	wr(G7_R(0xf803), 0);
	g7_pair(0xf800, 0);
	wr(G7_R(0xf802), 0);
	for (unsigned i = 0; i < 4; i++) {
		wr(G7_R(0x3c03 + i), 0x71620);
	}
	wr(G7_R(0x11), 0x2120212);
	wr(G7_R(0xe3a), 0x10240e0);
	g7_pair(0xe07, 0x1fffffffff000ull);
	g7_pair(0xe09, 0x1fffffffff000ull);
	wr(G7_R(0xe17), 0x800000);
	wr(G7_R(0xe3c), 0x6690e);
	wr(G7_R(0xe19), 0x81);
	wr(G7_R(0x98d), 1);
	wr(G7_R(0x500), 1);
	wr(G7_R(0x1f), (1u << 30) | 0xcfffff);
	wr(g7_gpu + CP_PROTECT_CNTL, 11);
	for (unsigned i = 0; i < CP_PROTECT_SLOTS; i++) {
		if (g7_protect[i]) {
			wr(g7_gpu + CP_PROTECT(i), g7_protect[i]);
		}
	}
	wr(G7_R(0x844), 0x6f);
	wr(G7_R(0xad0), 0xf);
	wr(G7_R(0xb31), 0xf);
	wr(G7_R(0x841), 1);
	wr(G7_R(0xada), 1);
	wr(G7_R(0xb30), 1);
	g7_pair(0x800, CORE_RING_ADDRESS);
	wr(G7_R(0x802), 0x20c); /* 32 KiB ring, 32 byte blocks */
	g7_pair(0x804, CORE_SCRATCH_ADDRESS);
	g7_pair(0xa98, CORE_SCRATCH_ADDRESS + 8);
	wr(G7_R(0x807), 0);
	g7_pair(0x830, CORE_SQE_ADDRESS);
	hakios_barrier();
	if (rd(G7_R(0x806)) || rd(G7_R(0x800)) != CORE_RING_ADDRESS) {
		printf("adreno7: ring not ready\n");
		return false;
	}
	printf("adreno7: starting SQE\n");
	g7_cp = true;
	wr(G7_R(0x808), 1);
	ring_command(0x17, 1); /* CP_THREAD_CONTROL, disable concurrent binning */
	ring(1u << 27);
	ring_command(CP_ME_INIT, 7);
	ring(0x94b); /* hardware contexts, error detection, defaults, list, no DMS */
	ring(3);
	ring(0x20000000);
	ring(2);
	ring(G7_RESTORE);
	ring(0);
	ring(1u << 31);
	if (!g7_drain("CP_ME_INIT") || !g7_zap(p)) {
		return false;
	}
	ring_command(CP_SET_SECURE_MODE, 1);
	ring(0);
	if (!g7_drain("ZAP switch")) {
		return false;
	}

	/* Two different CP-generated values, with canaries on both sides.
	 * The CPU never writes the destination word. No external address input. */
	uint32_t expected = 0x7ace5510;
	for (unsigned i = 0; i < 2; i++, expected = ~expected) {
		uint32_t before = target[1];
		ring_command(CP_MEM_WRITE, 3);
		ring(CORE_TARGET_ADDRESS + 4);
		ring(0);
		ring(expected);
		ring_command(CP_WAIT_FOR_IDLE, 0);
		if (!g7_drain("CP_MEM_WRITE")) {
			return false;
		}
		for (unsigned n = 0; n < 1000 && target[1] != expected; n++) {
			spin_us(10);
		}
		hakios_barrier();
		uint32_t observed = target[1];
		printf("adreno7: CP_MEM_WRITE iova %#x before %#x expected %#x read %#x guards %#x/%#x\n",
		    CORE_TARGET_ADDRESS + 4, before, expected, observed, target[0], target[2]);
		if (before == expected || observed != expected || target[0] != 0x11223344 || target[2] != 0x55667788) {
			return false;
		}
	}
	if (test < 5) {
		return true;
	}
	bool rendered = g7_tile.memory ? g7_draw_tile(target) : g7_draw(target);
	return rendered && g7_verify_frame(target) && (test < 6 || g7_present(target));
}

/* GX is held by the OOB vote for the life of the service. Unlike
 * A6xx, bits 0 and 1 of GFX_PWR_CLK_STATUS gate access to GX. */
static bool
g7_powered(void)
{
	return g7_started && g7_oob && g7_cp && !(rd(G7_M(0x1f8d0)) & 3);
}

static bool
g7_faulted(void)
{
	return (g7_slots && space_faulted(&gmu_space)) ||
	       (g7_slots > 2 && space_faulted(&core_space)) || rd(g7_smmu + SMMU_SGFSR);
}

/* Check the same reset and stream invariants on both orderly exits.
 * Panic uses only g7_stop(), without polling, sleeping or logging. */
static bool
g7_release(void)
{
	bool ok = !g7_faulted();
	unsigned slots = g7_slots;
	g7_stop();
	for (unsigned i = 0; i < slots; i++) {
		if ((rd(g7_smmu + SMMU_S2CR(i)) & 0x30000) != SMMU_S2CR_FAULT) {
			ok = false;
		}
	}
	return ok && !rd(g7_smmu + SMMU_SGFSR) && rd(G7_RESET) == 1;
}

static void
g7_shutdown(bool drained)
{
	unsigned slots = g7_slots;
	uint32_t done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	bool idle = drained && done == gpu_fence && !gpu_gx_lost && g7_powered() &&
	    g7_wait(G7_R(0x806), ~0u, ring_at, "last RPTR") &&
	    g7_wait(G7_R(0x210), 1u << 23, 0, "last RBBM") && !rd(G7_R(0x821));
	bool released = g7_release();
	printf("adreno7: shutdown %s fence %u/%u idle %u global fault %#x reset %u detached %u\n",
	    idle && released && slots == 6 ? "PASS" : "FAIL", done, gpu_fence, idle,
	    rd(g7_smmu + SMMU_SGFSR), rd(G7_RESET), slots);
}

static void
gen7_probe(const struct hakios_gen7 *p, uint32_t test, bool keep)
{
	if (p->chip_id != 0x07030002 || test > 11 || g7_gmu) {
		return;
	}
	if (keep) {
		/* No power or DMA setup on a software-only Darwin image. */
		static const char *const files[] = { "gmu_gen70000.bin", "a730_sqe.fw", "a730_zap.mdt", "a730_zap.b01" };
		for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
			int disk;
			uint64_t bytes = 0;
			if (!hakios_image_file("fw", files[i], &bytes, &disk) || !bytes) {
				printf("adreno7: missing /fw/%s, GPU stays off\n", files[i]);
				return;
			}
		}
	}
	printf("adreno7: chip %#x test %u%s\n", p->chip_id, test, keep ? " for HakiosGPU" : "");
	if (!g7_clocks()) {
		printf("adreno7: stopped before GMU access\n");
		return;
	}
	printf("adreno7: clocks on, checking stopped masters\n");
	g7_gmu = ml_io_map(p->gmu, 0x37000);
	g7_gpu = ml_io_map(p->gpu, 0x40000);
	g7_smmu = ml_io_map(p->smmu, 0x40000);
	if (!g7_gmu || !g7_gpu || !g7_smmu || rd(G7_RESET) != 1 || (rd(G7_HFI) & 1)) {
		printf("adreno7: no cold GMU\n");
		return;
	}
	printf("adreno7: reset=1 SMMU id %#x/%#x/%#x scr %#x fault %#x\n",
	    rd(g7_smmu + 32), rd(g7_smmu + 36), rd(g7_smmu + 40), rd(g7_smmu), rd(g7_smmu + 72));
	for (unsigned i = 0; i < (rd(g7_smmu + 32) & 255); i++) {
		uint32_t m = rd(g7_smmu + SMMU_SMR(i)), c = rd(g7_smmu + SMMU_S2CR(i));
		if (m || (c & 1024)) {
			printf("adreno7: slot %u %#x -> %#x\n", i, m, c);
		}
	}
	printf("adreno7: clocks PASS\n");
	if (test >= 2) {
		bool ok = g7_boot(p);
		if (ok && test >= 4) {
			ok = g7_prepare(test);
		}
		if (ok && test >= 3) {
			ok = g7_power(p);
		}
		if (ok && test >= 4) {
			ok = g7_command(p, test);
		}
		/* Only the bootstrap can become a service. A presentation test
		 * maps scanout at the start of the client IOVA range. */
		if (ok && keep && test == 4 && g7_slots == 6 && g7_powered() && !g7_faulted()) {
			gpu_gen7 = p;
			gpu.base = g7_gpu;
			gpu.phys = p->gpu;
			core_khz = p->min_khz;
			printf("adreno7: keeping GX at %u kHz, polled fences, sysmem IBs\n", core_khz);
			gpu_start_service();
			return;
		}
		unsigned slots = g7_slots;
		bool released = g7_release();
		printf("adreno7: test %u %s global fault %#x reset %u detached %u\n", test,
		    ok && released && !keep ? "PASS" : "FAIL", rd(g7_smmu + SMMU_SGFSR), rd(G7_RESET), slots);
	}
}
