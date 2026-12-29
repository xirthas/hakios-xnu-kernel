/*
 * Gen7.4.0 cold-start test, included by adreno.c to share its page tables,
 * cache maintenance and PAS helpers. No userspace submission, IRQ or idle
 * management. Run once per cold boot, with the test ramdisk.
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
static bool g7_started, g7_oob;
static volatile uint32_t *g7_queue;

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
	for (unsigned i = 0; i < 2; i++) {
		unsigned slot = g7_slots++;
		uint32_t match = SMMU_SMR_VALID | sid | (i << 10);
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
	printf("adreno7: context %u ASID %u streams %#x/%#x\n", s->context, asid, sid, sid | 0x400);
	return true;
}

/* On return, fault the streams before the loader can reuse our wired pages.
 * Keep the tables pinned even on a timeout. No late allocation in panic. */
static void
g7_stop(void)
{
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
	g7_queue = (volatile uint32_t *)block_uncached(&gmu_hfi);
	if (!g7_queue || !g7_context(&gmu_space, 1, 5)) {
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
	g7_queue[1] = 210;
	g7_queue[2] = 6;
	g7_queue[3] = 12;
	g7_queue[4] = g7_queue[5] = 3;
	for (unsigned i = 0; i < 3; i++) {
		volatile uint32_t *q = g7_queue + 6 + 12 * i;
		q[0] = 1;
		q[1] = G7_HFI_IOVA + 848 + 4096 * i;
		q[2] = (i == 2 ? 40 : 10) << 8 | i;
		q[3] = 1024;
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
	volatile uint32_t *tx = g7_queue + 6, *rx = tx + 12;
	volatile uint32_t *cmd = g7_queue + 212, *ack = cmd + 1024;
	unsigned at = tx[11], count = (words + 3) & ~3u;
	if ((at & 3) || at >= 1024 || tx[10] != at || words == 0 || words > 255 || at + count >= 1024) {
		return false;
	}
	uint32_t serial = ++hfi_number;
	cmd[at] = id | words << 8 | serial << 20;
	for (unsigned i = 1; i < count; i++) {
		cmd[at + i] = i < words ? msg[i] : 0xfafafafa;
	}
	hakios_barrier();
	tx[11] = at + count;
	hakios_barrier();
	wr(G7_M(0x1f994), 1);
	for (unsigned i = 0; i < 5000; i++) {
		spin_us(20);
		unsigned r = rx[10], w = rx[11];
		if (r == w) {
			continue;
		}
		hakios_barrier();
		if (((r | w) & 3) || r > w || w >= 1024 || w - r < 4) {
			return false;
		}
		uint32_t h = ack[r], orig = ack[r + 1], result = ack[r + 2];
		unsigned n = (h >> 8) & 255;
		printf("adreno7: HFI %u reply %#x request %#x result %#x\n", id, h, orig, result);
		if (n < 3 || ((n + 3) & ~3u) > w - r || (h & 255) == HFI_ERROR ||
		    ((h >> 16) & 15) != HFI_ANSWER || orig != (id | words << 8 | serial << 20) || result) {
			return false;
		}
		rx[10] = r + ((n + 3) & ~3u);
		hakios_barrier();
		return true;
	}
	printf("adreno7: no HFI %u ack, tx %u/%u fw %#x\n", id, tx[10], tx[11], rd(G7_FW));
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

static void
gen7_probe(const struct hakios_gen7 *p, uint32_t test)
{
	if (p->chip_id != 0x07030002 || test > 3 || g7_gmu) {
		return;
	}
	printf("adreno7: chip %#x test %u\n", p->chip_id, test);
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
		if (ok && test >= 3) {
			ok = g7_power(p);
		}
		bool fault = g7_slots && space_faulted(&gmu_space);
		printf("adreno7: test %u %s global fault %#x\n", test,
		    ok && !fault && !rd(g7_smmu + SMMU_SGFSR) ? "PASS" : "FAIL", rd(g7_smmu + SMMU_SGFSR));
		g7_stop();
	}
}
