/*
 * The GPU's driver (drivers/board/adreno.c), compiled as it is, its pieces called one at a time
 * against a model of the registers they touch: the clock controllers' (a power switch that follows
 * its collapse bit, the frequency counter counting what is selected onto it), the SMMU's, the
 * GMU's message queues in memory of the test's, and the display interface's counters. The steps
 * as a whole, the GMU's firmware and the 3D core are not modelled; what is tested is the way back
 * (a panic's quiesce, the stop at the end of a run, the next kernel's stop of what an earlier one
 * left running) and the parts that read what the GPU block or a file hands them.
 *
 *   adreno_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* The driver checks whether PAS reservations are XNU-managed. Treat
 * every model page as managed so a test can never start PAS loading. */
typedef uint32_t ppnum_t;
#define PAGE_SHIFT 14
boolean_t pmap_valid_page(ppnum_t page __unused) { return true; }
void hakios_rpmh_lock(void) { }
void hakios_rpmh_unlock(void) { }

/* ---- the registers: every address a word, 0 until written; what writing some of them does ----------- */

#define REGS            8192
static struct {
	vm_offset_t address;
	uint32_t value;
	bool used;
} regs[REGS];

static uint32_t *
reg(vm_offset_t address)
{
	unsigned at = (unsigned)(address >> 2) % REGS;

	while (regs[at].used && regs[at].address != address) {
		at = (at + 1) % REGS;
	}
	if (!regs[at].used) {
		regs[at].used = true;
		regs[at].address = address;
		regs[at].value = 0;
	}
	return &regs[at].value;
}

/* every write, in order */
#define WRITES          8192
static struct {
	vm_offset_t address;
	uint32_t value;
} writes[WRITES];
static unsigned write_count;

/* the first write of `value` to `address` from write number `from` on; -1: none */
static int
written(vm_offset_t address, uint32_t value, unsigned from)
{
	for (unsigned i = from; i < write_count && i < WRITES; i++) {
		if (writes[i].address == address && writes[i].value == value) {
			return (int)i;
		}
	}
	return -1;
}

static unsigned
writes_to(vm_offset_t from, vm_offset_t to)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count && i < WRITES; i++) {
		n += writes[i].address >= from && writes[i].address < to;
	}
	return n;
}

/* where the model's blocks are: the test's phone's SoC file, as blocks_of_board() takes them */
#define GCC             0x00100000ul
#define GPUCC           0x03d90000ul
#define GMU             0x03d6a000ul
#define SMMU            0x03da0000ul
#define DISPCC          0x0af00000ul
#define INTF            0x0ae36000ul

static bool clock_runs[256];            /* which of the GPU clock controller's debug selections has a running clock */
static bool frames_run;                 /* the display interface's frame counter moves between any two reads */
static unsigned frame_reads;

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (address == INTF + 0xac) {           /* INTF_FRAME_COUNT */
		frame_reads++;
		if (frames_run && frame_reads < 100000) {
			(*reg(address))++;
		}
	}
	return *reg(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (write_count < WRITES) {
		writes[write_count].address = address;
		writes[write_count].value = value;
	}
	write_count++;
	/* a power switch (CX, GX): on while its collapse bit is clear, at once */
	if (address == GPUCC + 0x106c || address == GPUCC + 0x100c) {
		value = value & 1 ? value & ~(1u << 31) : value | 1u << 31;
	}
	/* the frequency counter: started, it is done at once with a count of the ticks it ran for, 10 a tick of a clock that runs */
	if (address == GCC + 0x62038 && (value & 1u << 20)) {
		uint32_t select = *reg(GPUCC + 0x1568) & 0xff;

		*reg(GCC + 0x6203c) = 1u << 25 | (clock_runs[select] ? (value & 0xfffff) * 10 : 0);
	}
	*reg(address) = value;
}

/* ---- what the driver has of the kernel and the rest of the system --------------------------------------- */

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }
void loader_return(void) {}
void MiniIOMobileFramebufferShow(const uint8_t *pixels __unused, uint32_t width __unused, uint32_t height __unused,
    uint32_t row_bytes __unused) {}
void MiniIOMobileFramebufferPanel(uint32_t *width, uint32_t *height) { *width = *height = 0; }
const volatile uint32_t *MiniIOMobileFramebufferTake(uint32_t bytes __unused, uint64_t *physical __unused) { return NULL; }
static unsigned service_starts;
void HakiosGPUStart(void) { service_starts++; }
void HakiosGPUStop(void) {}
/* what the GPU's user clients hold, from BoardGPU.cpp (for the log at a fault): none here */
int hakios_gpu_memory_report(char *out, size_t room) { if (room > 0) { out[0] = 0; } return 0; }
void hakios_tl(const char *format __unused, ...) {}

/* the small image's files: none, unless a scenario puts one there */
static const uint8_t *image_data, *overlay_data;
static uint64_t image_size;

const uint8_t *
hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size, int *disk_out)
{
	*disk_out = 1;
	*size = image_size;
	return !strcmp(name, "overlay.bgra") ? overlay_data : image_data;
}

/* allocations of the kernel's memory, of which the one numbered fail_allocation (from 1) is refused */
static unsigned allocations, fail_allocation;

int
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	if (++allocations == fail_allocation) {
		return KERN_FAILURE;
	}
	return kmem_alloc_contig(map, address, size, PAGE_MASK, 0, 0, flags, tag);
}

/* TrustZone: no call is answered, and none is made on the host (an SMC there is not ours to make) */
#include "board/scm.h"
static unsigned scm_calls;
static int
test_scm_call(uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused, uint64_t second __unused,
    uint64_t third __unused, uint64_t *answer)
{
	scm_calls++;
	*answer = ~0ull;
	return -1;
}
#define hakios_scm_call test_scm_call

/*
 * Memory as the SMMU sees it: what this processor's cache held of a 4K page when it was last written
 * out (to_memory()). A page never written out holds, for the SMMU, whatever it held before.
 */
#include "board/cache.h"
#define SNAPSHOTS       64
static struct {
	vm_offset_t address;
	uint8_t bytes[4096];
} snapshots[SNAPSHOTS];
static unsigned snapshot_count;

static void
test_cache_flush(uintptr_t start, uintptr_t end)
{
	for (uintptr_t page = (start + 4095) & ~(uintptr_t)4095; page + 4096 <= end; page += 4096) {
		unsigned i;

		for (i = 0; i < snapshot_count && snapshots[i].address != page; i++) {
		}
		if (i == SNAPSHOTS) {
			continue;
		}
		snapshot_count += i == snapshot_count;
		snapshots[i].address = page;
		memcpy(snapshots[i].bytes, (const void *)page, 4096);
	}
}
#define hakios_cache_flush test_cache_flush

static bool
in_memory(const void *table)
{
	for (unsigned i = 0; i < snapshot_count; i++) {
		if (snapshots[i].address == (vm_offset_t)table) {
			return memcmp(snapshots[i].bytes, table, 4096) == 0;
		}
	}
	return false;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define get adreno_get
#define set adreno_set
#include "board/board.c"
#include "board/adreno.c"
#undef get
#undef set

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the test's phone with a GPU: its blocks where its SoC file has them, nothing said aloud waited for */
static void
phone(void)
{
	board = "phone-video";
	fake_delay_divisor = 100;
	gpu_profile = adreno_profile_for_board();
	CHECK(gpu_profile != NULL && blocks_of_board(), "the test's phone has a GPU and says where its blocks are");
	CHECK(gcc.phys == GCC && gpucc.phys == GPUCC && gmu.phys == GMU && smmu.phys == SMMU,
	    "the model is where the phone's SoC file puts the blocks");
	pause_ms = 0;
	*reg(GCC + GCC_GPU_CFG_AHB_CBCR) = CBCR_ENABLE;         /* (step 3: the clock controller's registers answer) */
	*reg(SMMU + SMMU_IDR0) = 16;                            /* 16 stream match registers */
	*reg(SMMU + SMMU_IDR1) = 3u << 28 | 7;                  /* 16 pages of 4K before the contexts, 7 contexts */
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/*
 * A panic's quiesce with the core's second stream sent through context 0 (adreno_stream1=1, the
 * default): that stream is sent to fault too, before context 0 stops translating
 */
static void
quiesce_second_stream(void)
{
	phone();
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	core_space_is_on = second_stream_is_on = true;
	*reg(SMMU + SMMU_SMR(CORE_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | CORE_STREAM;
	*reg(SMMU + SMMU_SMR(SECOND_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	*reg(SMMU + SMMU_S2CR(SECOND_MATCH)) = core_space.context;
	*reg(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR) = SMMU_SCTLR_ON | core_space.control;
	hakios_adreno_quiesce();

	int smr = written(SMMU + SMMU_SMR(SECOND_MATCH), 0, 0), s2cr = written(SMMU + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT, 0);
	int sctlr = written(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR, 0, 0);

	CHECK(*reg(SMMU + SMMU_SMR(SECOND_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(SECOND_MATCH)) == SMMU_S2CR_FAULT,
	    "the second stream matches nothing and faults: smr %#x, s2cr %#x", *reg(SMMU + SMMU_SMR(SECOND_MATCH)),
	    *reg(SMMU + SMMU_S2CR(SECOND_MATCH)));
	CHECK(sctlr >= 0 && smr >= 0 && s2cr >= 0 && smr < sctlr && s2cr < sctlr,
	    "before context 0's translation is off (writes %d, %d; sctlr %d)", smr, s2cr, sctlr);
	CHECK(*reg(SMMU + SMMU_SMR(CORE_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(CORE_MATCH)) == SMMU_S2CR_FAULT,
	    "and the core's own stream as before");
}

/* every table the SMMU can reach from the root is in memory as it is here, or is marked to go there with the next commit */
static unsigned
tables_not_in_memory(const struct gpu_space *space)
{
	unsigned missing = 0;

	for (uint32_t i = 0; i < space->table_count; i++) {
		const uint64_t *table = space->tables[i].table;
		bool reachable = table == space->root;

		for (uint32_t j = 0; j < space->table_count && !reachable; j++) {
			if (j != i && space->tables[j].table != NULL) {
				for (unsigned e = 0; e < 512; e++) {
					if ((space->tables[j].table[e] & 1) && (space->tables[j].table[e] & PTE_ADDRESS) == space->tables[i].phys) {
						reachable = true;
					}
				}
			}
		}
		if (reachable && !space->tables[i].changed && !in_memory(table)) {
			fprintf(stderr, "table %u (%p) is reached and neither in memory nor marked changed\n", i, (const void *)table);
			missing++;
		}
	}
	return missing;
}

/*
 * A mapping whose table at the last level cannot be made, after the one above it has been made and
 * linked into the root: that table, empty here, is not empty in memory until it is written out
 */
static void
map_fails_between_levels(void)
{
	static struct gpu_space space = { .name = "the test's", .context = 0 };

	phone();
	/* a page of the kernel's holds four tables: the root and two below it for the first page mapped, one more for the next */
	CHECK(space_map(&space, 0x01000000, 0x80000000, PTE_CORE), "the first page is mapped");
	CHECK(space.table_count == 3 && allocations == 1, "with three tables of one page (%u, %u)", space.table_count, allocations);
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0, "all three in memory");
	fail_allocation = 2;
	CHECK(!space_map(&space, 0x40000000, 0x80001000, PTE_CORE), "a page a gigabyte on is not, there being no memory");
	CHECK(space.table_count == 4, "a table below the root was made before (%u)", space.table_count);
	CHECK(tables_not_in_memory(&space) == 0, "what the SMMU can reach is in memory or goes there with the next commit");
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0 && in_memory(space.tables[3].table), "and after that commit, in memory");
}

/* hakios_gpu_unmap() of addresses nothing was mapped at: no tables are made for them */
static void
unmap_makes_no_tables(void)
{
	phone();
	CHECK(hakios_gpu_map(0x01000000, 0x80000000, false), "a page is mapped");
	CHECK(core_space.table_count == 3, "with three tables (%u)", core_space.table_count);
	hakios_gpu_unmap(0x40000000, 0x10000);
	CHECK(core_space.table_count == 3, "an unmap where nothing was mapped makes none (%u tables)", core_space.table_count);
	CHECK(core_space.root[1] == 0, "nor an entry in the root for them: %#llx", (unsigned long long)core_space.root[1]);
	hakios_gpu_unmap(0x01200000, 0x1000);
	CHECK(core_space.table_count == 3, "nor where the level above has a table and the level below none (%u)",
	    core_space.table_count);
	hakios_gpu_unmap(0x01000000, 0x1000);
	CHECK(core_space.table_count == 3 && core_space.tables[2].table[0] == 0, "the page mapped is unmapped (%#llx)",
	    (unsigned long long)core_space.tables[2].table[0]);
	allocations = 0;
	fail_allocation = 0;
	hakios_gpu_unmap(0x7f00000000ull, 0x4000);
	CHECK(allocations == 0, "and no memory was asked for (%u)", allocations);
}

/*
 * The next kernel's step 4 finds CX on with the GMU's clocks running: the register bus's clock reads
 * 0 in its control register, as on the phone, but measures running. The whole of the stop is done
 */
static void
stale_stop_measures_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_AHB_CBCR) = 0;
	clock_runs[GPUCC_DEBUG_AHB] = true;
	*reg(SMMU + SMMU_SMR(0)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16;
	*reg(SMMU + SMMU_SMR(1)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | GMU_STREAM;
	*reg(SMMU + SMMU_SMR(2)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(written(GMU + GMU_CM3_SYSRESET, 1, 0) >= 0, "the GMU's processor is put into reset: %s", log_text);
	for (uint32_t match = 0; match < 3; match++) {
		CHECK(written(SMMU + SMMU_SMR(match), 0, 0) >= 0 && written(SMMU + SMMU_S2CR(match), SMMU_S2CR_FAULT, 0) >= 0,
		    "stream table entry %u is taken away", match);
	}
	CHECK(!logged("the GMU's clocks are off"), "the clocks are not said to be off: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on again for the steps");
}

/* ... and one whose register bus has no clock by measurement either: CX alone is switched off, nothing of the GMU touched */
static void
stale_stop_without_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(logged("the GMU's clocks are off"), "said: %s", log_text);
	CHECK(writes_to(GMU, GPUCC) == 0 && writes_to(SMMU, SMMU + 0x20000) == 0, "the GMU and the SMMU are not written");
	CHECK(written(GPUCC + GPUCC_CX_GDSCR, GDSC_POWER_ON | GDSC_SW_COLLAPSE, 0) >= 0, "CX is switched off first");
}

/*
 * The steps from 4 on (adreno_skip=0xe: the earlier ones read what the model does not have), on a phone whose GPU bus
 * clock does not come on: step 5 fails, after CX and the memory interconnect's clock were switched on by the run
 */
static void
steps_from_4(const char *arguments)
{
	phone();
	boot_args = arguments;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_SW_COLLAPSE;
	*reg(GCC + GCC_GPU_SNOC_DVM_GFX_CBCR) = CBCR_OFF;      /* (stays off, and step 5 must have it) */
	hakios_adreno_init();
}

/* a step fails after CX was switched on (here 5; the same for 6 to 13): CX goes off again, and the clocks step 5 voted for */
static void
stop_after_cx(void)
{
	steps_from_4("adreno=5 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 5: FAILED") && written(GPUCC + GPUCC_CX_GDSCR, 0, 0) >= 0, "CX was switched on, and step 5 failed: %s",
	    log_text);
	CHECK(!(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON), "CX is off at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
	CHECK(!(*reg(GCC + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE), "and the bus clock step 5 turned on");
}

/* a run that stops where adreno=N asked, before step 13, nothing failed: CX stays on, for the next kernel's adreno_only=N+1 */
static void
stop_as_asked_keeps_cx(void)
{
	steps_from_4("adreno=4 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 4: done") && !logged("FAILED"), "step 4 done: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
}

/* ... and one that found CX on and could not switch it off: it is not switched off at the end either (it was not ours) */
static void
stop_with_cx_not_ours(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = 0;
	*reg(GPUCC + GPUCC_CX_HW_CTRL) = GDSC_POWER_ON;         /* (on by the other register, which a collapse does not change here) */
	CHECK(step_cx_power(), "step 4 goes on with CX as it is");
	write_count = 0;
	gpu_block_stop();
	CHECK(writes_to(GPUCC, GPUCC + 0x9000) == 0, "nothing of the GPU's clock controller is written at the end");
}

/* the GMU's message queues, in memory of the test's */
static void
queues(void)
{
	phone();
	step = newest_step = 17;
	hfi = calloc(1, HFI_QUEUE_AT(HFI_QUEUES));
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].words = HFI_QUEUE_WORDS;
	}
}

static void
answer(uint32_t *words, unsigned count)
{
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(1));

	for (unsigned i = 0; i < count; i++) {
		data[hfi->queue[1].write % HFI_QUEUE_WORDS] = words[i];
		hfi->queue[1].write = (hfi->queue[1].write + 1) % HFI_QUEUE_WORDS;
	}
	hfi->queue[1].write = (hfi->queue[1].write + 3) / 4 * 4 % HFI_QUEUE_WORDS;
}

/* an answer of two words has no verdict: it is not a yes; one of three with a 0 in its third is */
static void
short_answer(void)
{
	uint32_t verdict = 0, two[2] = { HFI_ANSWER << 16 | 2 << 8 | HFI_PERF_TABLE, 5u << 20 },
	         three[3] = { HFI_ANSWER << 16 | 3 << 8 | HFI_PERF_TABLE, 6u << 20, 0 };
	bool answered;

	queues();
	answer(two, 2);
	answered = hfi_receive(1, 5, &verdict);
	CHECK(!(answered && verdict == 0), "an answer of two words is not taken for a yes (answered %d, verdict %#x)", answered,
	    verdict);
	CHECK(hfi->queue[1].read == hfi->queue[1].write, "it is read past");
	verdict = ~0u;
	answer(three, 3);
	CHECK(hfi_receive(1, 6, &verdict) && verdict == 0, "one of three words with a 0 is (verdict %#x)", verdict);
}

/* the GMU's report of an error: its text goes into the log without what is not a printable character */
static void
error_text(void)
{
	volatile uint32_t *data;
	uint32_t ignored = 0, message[8] = { HFI_ERROR | 8 << 8, 7u << 16 | 3 };

	queues();
	memcpy(&message[2], "\x1b[2Jbad\n\xff\x7fok", 13);
	data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(2));
	for (unsigned i = 0; i < 8; i++) {
		data[i] = message[i];
	}
	hfi->queue[2].write = 8;
	hfi_receive(2, ~0u, &ignored);
	CHECK(logged("THE GMU REPORTS AN ERROR: 7, 3, \"?[2Jbad???ok\""), "said, filtered: %s", log_text);
	CHECK(strchr(log_text, 0x1b) == NULL && strchr(log_text, 0x7f) == NULL && strchr(log_text, (char)0xff) == NULL,
	    "no escape, DEL or byte above 0x7e in the log");
}

/* a zap shader's header file of three bytes: refused, and no byte past its end is read (the sanitizers say so) */
static void
zap_header_short(void)
{
	uint8_t *file = malloc(3);
	uint64_t phys = 0;

	phone();
	memcpy(file, "\177EL", 3);
	image_data = file;
	image_size = 3;
	CHECK(!zap_header(&phys), "refused");
	CHECK(logged("that is not such a header"), "and said: %s", log_text);
	free(file);
}

/* display_probe=1 on an interface whose frame counter never holds still between two reads: it gives up, and does not hang */
static void
display_probe_bounded(void)
{
	phone();
	CHECK(display_layout_known(), "the test's phone has a display");
	*reg(GCC + GCC_DISP_AHB_CBCR) = CBCR_ENABLE;
	*reg(DISPCC + DISPCC_MDSS_CORE_GDSCR) = GDSC_POWER_ON;
	*reg(DISPCC + DISPCC_MDSS_AHB_CBCR) = CBCR_ENABLE;
	frames_run = true;
	display_probe();
	CHECK(frame_reads < 1000, "the frame counter was read %u times", frame_reads);
	CHECK(logged("the interface's counters"), "and the probe got to its end: %s", log_text);
}

static void
gen7_fill(void)
{
	CHECK(!g7_layout(0, 100, false) && !g7_layout(32, 0, false) && !g7_layout(~0u, 32, false), "invalid image");
	CHECK(!g7_layout(8192, 8192, false) && !g7_layout(8191, 16, false), "oversized image or packed row");
	CHECK(!g7_layout(24, 9, false) && !g7_layout(24, 4, false), "partial row or missing band");
	CHECK(g7_layout(32, 7, false) && g7_pitch == 128 && g7_rows == 7, "native pitch");
	CHECK(g7_layout(24, 10, false) && g7_pitch == 192 && g7_rows == 5, "pack pairs of rows");
	uint32_t image[240];
	for (unsigned i = 0; i < 240; i++) {
		image[i] = g7_colors[i < 48 ? 0 : i < 144 ? 1 : 2];
	}
	CHECK(g7_check_pixels(image), "three unequal bands");
	image[239] ^= 1;
	CHECK(!g7_check_pixels(image), "missed final pixel");
	uint32_t packets[14] = {0};
	core_ring.memory = (vm_offset_t)packets;
	g7_fill(1, 3, 0xff123456);
	CHECK(ring_at == 14 && packets[1] == (1 << 16) && packets[3] == ((2 << 16) | 47),
	    "inclusive bottom right corner");
	CHECK(packets[5] == 0x12 && packets[7] == 0x34 && packets[9] == 0x56 && packets[11] == 0xff &&
	    ((packets[12] >> 16) & 127) == CP_BLIT && packets[13] == 3, "solid source and CP_BLIT");
}

static void
gen7_copy(void)
{
	static uint32_t packets[RING_WORDS];
	core_ring.memory = (vm_offset_t)packets;
	CHECK(!g7_copy(0) && !g7_copy(3) && !g7_copy(~3u) && !ring_at, "invalid copy length");
	CHECK(g7_copy(G7_COPY_BYTES + 12) && ring_at == 14, "split last partial packet");
	CHECK(packets[1] == G7_COPY_BYTES / 4 && packets[2] == G7_IMAGE + G7_GUARD &&
	    packets[4] == G7_SCANOUT, "skip leading guard");
	CHECK(packets[7] == 3 && packets[8] == packets[2] + G7_COPY_BYTES &&
	    packets[10] == packets[4] + G7_COPY_BYTES, "exact final three pixels");
	CHECK(((packets[12] >> 16) & 127) == 0x12 && ((packets[13] >> 16) & 127) == CP_WAIT_FOR_IDLE,
	    "wait for memory writes and idle");
	ring_at = RING_WORDS - 8;
	CHECK(!g7_copy(4) && ring_at == RING_WORDS - 8, "wrapped one-shot ring");
}

/* Compare the integer pixel check against a floating-point reference
 * on the host. A missing edge, swapped channels or a stray pixel in
 * the black border must prevent presentation. */
static void
gen7_triangle(void)
{
	static uint32_t image[801 * 803];
	CHECK(g7_layout(767, 800, true) && !g7_draw_prepare(7), "narrow panel");
	CHECK(g7_layout(800, 767, true) && !g7_draw_prepare(7), "short panel");
	CHECK(!allocations, "allocated a tile that cannot fit");
	CHECK(!g7_layout(801, 803, false) && g7_layout(801, 803, true), "odd packed stride");
	CHECK(g7_pitch == 801 * 4 && g7_rows == 803 && g7_draw_prepare(7), "native layout");
	if (!g7_tile.memory) {
		return;
	}
	CHECK(g7_left == 16 && g7_top == 17, "centred square");
	uint32_t *tile = (uint32_t *)(g7_tile.memory + 4096);
	unsigned covered = 0;
	for (unsigned y = 0; y < 768; y++) {
		for (unsigned x = 0; x < 768; x++) {
			double v = (y + 0.5 - 48) / 672.0, u = (x + 0.5 - 384) / 672.0;
			double r = 1 - v, g = v / 2 - u, b = v / 2 + u;
			if (r > 0 && g > 0 && b > 0) {
				uint32_t color = 0xff000000u | ((uint32_t)(255 * r + 0.5) << 16) |
				    ((uint32_t)(255 * g + 0.5) << 8) | (uint32_t)(255 * b + 0.5);
				tile[y * 768 + x] = image[(y + 17) * 801 + x + 16] = color;
				covered++;
			}
		}
	}
	CHECK(covered == 225792 && g7_triangle_check(tile), "coverage and colour interpolation");
	CHECK(g7_check_pixels(image), "centred packed frame");
	image[801 * 803 - 1] = 1;
	CHECK(!g7_check_pixels(image), "ignored final border pixel");
	tile[49 * 768 + 383] = 0;
	CHECK(!g7_triangle_check(tile), "missing first covered pixel");
	CHECK(!g7_triangle_pixel(96, 696, 0xff090ee9), "swapped green and blue");
	CHECK(!g7_triangle_pixel(384, 384, 0x007f4040), "missing opacity");
}

static void
gen7_draw_packets(bool textured, unsigned expected_draws)
{
	static uint32_t packets[RING_WORDS];
	core_ring.memory = (vm_offset_t)packets;
	g7_draw_state(G7_MRT, 0, 0);
	unsigned draws = 0, programs = 0;
	bool sampler = false;
	uint32_t descriptor = 0, blend = 0, factors = 0;
	for (unsigned i = 0; i < ring_at;) {
		uint32_t header = packets[i++];
		unsigned type = header >> 28, count = header & (type == 4 ? 127 : 16383);
		CHECK((type == 4 || type == 7) && i + count <= ring_at, "malformed PM4 packet");
		if (i + count > ring_at) {
			return;
		}
		if (type == 4) {
			unsigned regno = header >> 8 & 0x3ffff;
			if (regno == 0xa81c && packets[i] == G7_VS) { programs |= 1; }
			if (regno == 0xa983 && packets[i] == G7_FS) { programs |= 2; }
			if (regno == 0x8825 && packets[i] == G7_MRT) { programs |= 4; }
			if (regno == 0xa010 && packets[i] == G7_VBO) { programs |= 8; }
			if (regno == 0xab0a) { descriptor = packets[i]; }
			if (regno == 0x8820) { blend = packets[i]; }
			if (regno == 0x8821) { factors = packets[i]; }
			if (regno == 0xab04 && packets[i] == 0x103) { sampler = true; }
		} else if (((header >> 16) & 127) == 0x38) {
			uint32_t expected = textured ? (G7_DESC + draws * 128) | 3 : 0;
			CHECK(descriptor == expected && sampler == textured, "descriptor binding and sampler");
			CHECK(blend == (draws ? 0x783 : 0x780) && factors == (draws ? 0x07010701 : 0),
			    "enable source-over only on second draw");
			CHECK(programs == 15 && count == 3 && packets[i] == (textured ? 0xd86 : 0xd84) &&
			    packets[i + 1] == 1 && packets[i + 2] == (textured ? 4 : 3), "primitive and vertex count");
			draws++;
		}
		i += count;
	}
	CHECK(draws == expected_draws, "unexpected draw count");
}

static void
gen7_triangle_packets(void)
{
	gen7_draw_packets(false, 1);
}

static void
gen7_texture(void)
{
	static uint32_t source[64][96];
	static uint32_t tile[768][768];
	CHECK(!g7_texture_prepare(NULL, 0), "accepted missing file");
	image_data = (const uint8_t *)source;
	image_size = sizeof(source) - 1;
	CHECK(!g7_texture_prepare(NULL, 0), "accepted short file");
	image_size += 2;
	CHECK(!g7_texture_prepare(NULL, 0), "accepted oversized file");
	image_size = sizeof(source);
	CHECK(!g7_texture_prepare(NULL, 0) && !allocations, "accepted blank file");
	/* Write a distinct colour per texel and expand by replication.
	 * This reference does not use the GPU's padded row pitch. */
	for (unsigned y = 0; y < 64; y++) {
		for (unsigned x = 0; x < 96; x++) {
			source[y][x] = 0xff000055 | (x << 16) | (y << 8);
			for (unsigned j = 0; j < 7; j++) {
				for (unsigned i = 0; i < 7; i++) {
					tile[160 + y * 7 + j][48 + x * 7 + i] = source[y][x];
				}
			}
		}
	}
	bool ready = g7_layout(801, 803, true) && g7_draw_prepare(8);
	CHECK(ready, "texture upload failed");
	if (!ready) {
		return;
	}
	const uint32_t *desc = (const uint32_t *)(g7_program.memory + G7_DESC - G7_SHADER);
	CHECK(desc[1] == 0x200060 && desc[2] == 0x20010002 && desc[4] == G7_TEXTURE &&
	    desc[16] == 0x920, "texture dimensions, pitch, address and nearest sampler");
	for (unsigned y = 0; y < 64; y++) {
		const uint32_t *row = (const uint32_t *)(g7_texture[0].memory + y * 512);
		CHECK(!memcmp(row, source[y], 384) && !row[96] && !row[127], "padded row %u", y);
	}
	CHECK(g7_texture_check(&tile[0][0], 0, 0, 1), "valid 7x texture rejected");
	tile[384][384] = 0;
	CHECK(!g7_texture_check(&tile[0][0], 0, 0, 1), "missed hole at primitive boundary");
	tile[384][384] = source[32][48];
	tile[607][719] = source[63][94];
	CHECK(!g7_texture_check(&tile[0][0], 0, 0, 1), "missed incorrect last texel");
	tile[607][719] = source[63][95];
	tile[608][719] = source[63][95];
	CHECK(!g7_texture_check(&tile[0][0], 0, 0, 1), "missed write outside the rectangle");
	gen7_draw_packets(true, 1);
}

static void
gen7_linear(void)
{
	static uint32_t source[64 * 96];
	for (unsigned i = 0; i < 64 * 96; i++) {
		source[i] = 0xff000000;
	}
	source[1] = 0xff310000;
	source[96] = 0xff003100;
	source[97] = 0xff000031;
	source[64 * 96 - 1] = 0xffffffff;
	image_data = (const uint8_t *)source;
	image_size = sizeof(source);
	CHECK(g7_bilinear(image_data, 0, 0) == 0xff000000 &&
	    g7_bilinear(image_data, 671, 447) == 0xffffffff, "clamp to edge");
	CHECK(g7_bilinear(image_data, 10, 3) == source[1], "texel centre");
	/* At (5,6), the horizontal and vertical fractions are 2/7 and
	 * 3/7. The four weights are 20, 8, 15 and 6 divided by 49. */
	CHECK(g7_bilinear(image_data, 5, 6) == 0xff080f06, "four neighbouring texels");
	if (!g7_layout(801, 803, true) || !g7_draw_prepare(9)) {
		CHECK(false, "bilinear setup failed");
		return;
	}
	const uint32_t *desc = (const uint32_t *)(g7_program.memory + G7_DESC - G7_SHADER);
	CHECK(desc[16] == 0x92a, "linear minification and magnification");
	gen7_draw_packets(true, 1);
}

static void
gen7_blend(void)
{
	static uint32_t background[64 * 96], overlay[64 * 96];
	CHECK(g7_over(0, 0xff883322) == 0xff883322, "transparent source");
	CHECK(g7_over(0xff204080, 0xff883322) == 0xff204080, "opaque source");
	CHECK(g7_over(0x80800000, 0xff0000ff) == 0xff80007f, "premultiplied half red over blue");
	CHECK(g7_over(0x80800000, 0x80000080) == 0xc0800040, "destination alpha");
	for (unsigned i = 0; i < 64 * 96; i++) {
		background[i] = 0xff000000 | i;
	}
	image_size = sizeof(background);
	image_data = (const uint8_t *)background;
	overlay_data = (const uint8_t *)overlay;
	overlay[0] = 0xffffffff;
	CHECK(!g7_texture_prepare(NULL, 1), "accepted overlay without partial alpha");
	overlay[1] = 0x80ff0000;
	CHECK(!g7_texture_prepare(NULL, 1), "accepted RGB above alpha");
	overlay[1] = 0x80800000;
	if (!g7_layout(801, 803, true) || !g7_draw_prepare(10)) {
		CHECK(false, "source-over setup failed");
		return;
	}
	const uint32_t *desc = (const uint32_t *)(g7_program.memory + G7_DESC - G7_SHADER);
	CHECK(desc[4] == G7_TEXTURE && desc[36] == G7_TEXTURE + 32768 &&
	    desc[16] == 0x92a && desc[48] == 0x92a, "independent texture addresses and samplers");
	gen7_draw_packets(true, 2);
}

static void
gen7_animation(void)
{
	static uint32_t background[64 * 96], overlay[64 * 96], packets[RING_WORDS];
	for (unsigned i = 0; i < 64 * 96; i++) {
		background[i] = 0xff000000 | i;
	}
	overlay[0] = 0xffffffff;
	overlay[1] = 0x80800000;
	image_data = (const uint8_t *)background;
	overlay_data = (const uint8_t *)overlay;
	image_size = sizeof(background);
	if (!g7_layout(801, 803, true) || !g7_draw_prepare(11)) {
		CHECK(false, "animation setup failed");
		return;
	}
	CHECK(g7_tile.memory != g7_spare.memory && g7_tile.address + g7_tile.size <= g7_spare.address &&
	    g7_spare.address + g7_spare.size <= G7_SCANOUT, "overlapping render targets");
	unsigned right, up;
	for (unsigned n = 0; n <= G7_FRAMES; n++) {
		g7_motion(n, &right, &up);
		CHECK(right <= 240 && up <= 40, "motion bounds");
		if (n % 120 == 0) { CHECK(!right && !up, "round trip"); }
		if (n % 120 == 60) { CHECK(right == 240 && !up, "turnaround"); }
		if (n % 60 == 30) { CHECK(right == 120 && up == 40, "arc"); }
	}
	for (unsigned i = 324; i <= 624; i++) {
		float f = i;
		uint32_t bits;
		memcpy(&bits, &f, sizeof(bits));
		CHECK(g7_offset(i) == bits, "viewport offset %u", i);
	}
	core_ring.memory = (vm_offset_t)packets;
	uint32_t mrt = (uint32_t)g7_spare.address + 4096;
	g7_draw_state(mrt, 120, 40);
	unsigned draws = 0;
	uint32_t base = 0, x = 0, y = 0, origin = 0, end = 0;
	for (unsigned i = 0; i < ring_at;) {
		uint32_t h = packets[i++];
		unsigned type = h >> 28, count = h & (type == 4 ? 127 : 16383);
		if (type == 4) {
			switch (h >> 8 & 0x3ffff) {
			case 0x8825: base = packets[i]; break;
			case 0x8010: x = packets[i]; break;
			case 0x8012: y = packets[i]; break;
			case 0x80f0: origin = packets[i]; break;
			case 0x80f1: end = packets[i]; break;
			}
		} else if (((h >> 16) & 127) == 0x38) {
			CHECK(base == mrt && x == g7_offset(draws ? 504 : 384) &&
			    y == g7_offset(draws ? 344 : 384), "only the overlay moves");
			CHECK(origin == (draws ? 0x00a00030 : 0) && end == (draws ? 0x025f02cf : 0x02ff02ff),
			    "clip moving foreground to background");
			draws++;
		}
		i += count;
	}
	CHECK(draws == 2 && ring_at + 8 < RING_WORDS, "draw submission");
	/* Wrap inside the first copy and check every source/destination pair. */
	ring_at = RING_WORDS - 3;
	g7_copy_rectangle(mrt);
	for (unsigned row = 0; row < 448; row++) {
		unsigned at = (RING_WORDS - 3 + 6 * row) % RING_WORDS;
		CHECK(((packets[at] >> 16) & 127) == 0x75 && packets[(at + 1) % RING_WORDS] == 672 &&
		    packets[(at + 2) % RING_WORDS] == mrt + 4 * (768 * (160 + row) + 48) &&
		    packets[(at + 4) % RING_WORDS] == G7_SCANOUT + 4 * (801 * (177 + row) + 64),
		    "wrong copy at row %u", row);
	}
	CHECK(ring_at == 448 * 6 + 2 - 3, "rectangle submission and wait");
}

static uint32_t client_ring[RING_WORDS], client_scratch[2048];

/* Model the state after the CP store check. The real CP completes
 * asynchronously, so the test supplies its RPTR and fence explicitly. */
static void
gen7_service(void)
{
	static const struct hakios_gen7 profile = { .chip_id = 0x07030002, .min_khz = 220000 };
	gpu_gen7 = &profile;
	core_khz = profile.min_khz;
	smmu.base = g7_smmu = SMMU;
	smmu_page = 4096;
	smmu_pages = 16;
	g7_gmu = GMU;
	gpu.base = g7_gpu = 0x3d00000;
	g7_slots = 6;
	g7_cp = g7_oob = g7_started = true;
	core_ring.memory = (vm_offset_t)client_ring;
	core_scratch.memory = (vm_offset_t)client_scratch;
	client_scratch[0] = ring_at = 22;
	client_scratch[1024] = 0x1234;
	*reg(G7_R(0x806)) = ring_at;
	gpu_start_service();
	CHECK(hakios_gpu_ready() && service_starts == 1, "service not registered");
	CHECK(client_scratch[0] == 22 && client_scratch[1024] == 0x1234, "lost RPTR or restore data");
}

static void
gen7_client(void)
{
	gen7_service();
	uint64_t value;
	CHECK(hakios_gpu_parameter(3, &value) && value == 0x07030002, "wrong chip");
	CHECK(hakios_gpu_parameter(4, &value) && value == 220000000, "wrong frequency");
	CHECK(hakios_gpu_parameter(2, &value) && value == 2u << 20, "wrong GMEM size");
	CHECK(hakios_gpu_parameter(0x10, &value) && value == 16, "wrong bank bit");
	uint64_t addr = hakios_gpu_address(4096);
	uint32_t words = 4;
	CHECK(addr && hakios_gpu_map(addr, 0x80000000, true), "IB not mapped");
	hakios_gpu_mapped();
	CHECK(!hakios_gpu_submit(&addr, &words, 0) && !hakios_gpu_submit(&addr, &words, RING_WORDS / 6),
	    "accepted empty or oversized job");
	unsigned start = ring_at;
	const uint64_t ib[] = { addr, addr + 16 };
	const uint32_t sizes[] = { words, 8 };
	CHECK(hakios_gpu_submit(ib, sizes, 2) == 1 && !hakios_gpu_done(1), "premature completion");
	const uint32_t *p = client_ring + start;
	CHECK(ring_at == start + 39 && p[1] == 0x80000001 && p[3] == 51, "invalid submission header or size");
	for (unsigned i = 0; i < 2; i++) {
		const uint32_t *entry = p + 12 + 6 * i;
		CHECK(entry[0] == 0x70970001 && entry[1] == 3 && ((entry[2] >> 16) & 127) == CP_INDIRECT_BUFFER &&
		    entry[3] == ib[i] && !entry[4] && entry[5] == sizes[i], "bad BR + BV entry for IB %u", i);
	}
	CHECK(p[25] == 0x80000001 && p[35] == (49 | (1u << 27)) &&
	    p[36] == CORE_SCRATCH_ADDRESS + GPU_FENCE_AT && !p[37] && p[38] == 1, "bad completion packet");
	client_scratch[GPU_FENCE_AT / 4] = 1;
	*reg(G7_R(0x806)) = ring_at;
	CHECK(hakios_gpu_done(1) && hakios_gpu_unmap(addr, 4096), "IB not retired");
	CHECK(written(SMMU + smmu_context(&core_space) + SMMU_CB_TLBIASID, 2, 0) >= 0, "wrong ASID");
	hakios_gpu_address_free(addr, 4096);
	CHECK(hakios_gpu_address(4096) == addr, "IOVA not recycled");
	hakios_gpu_stop();
	CHECK(logged("shutdown PASS fence 1/1") && !hakios_gpu_ready(), "shutdown failed: %s", log_text);
	unsigned count = write_count;
	CHECK(!hakios_gpu_submit(&addr, &words, 1), "accepted job after stop");
	hakios_adreno_quiesce();
	CHECK(write_count == count, "touched hardware after stop");
}

static void
gen7_no_firmware(void)
{
	const struct hakios_gen7 profile = { .chip_id = 0x07030002 };
	gen7_probe(&profile, 4, true);
	CHECK(logged("GPU stays off") && !service_starts && !write_count && !allocations,
	    "started without firmware: %s", log_text);
}

static void
gen7_client_fault(void)
{
	gen7_service();
	vm_offset_t fsr = SMMU + smmu_context(&core_space) + SMMU_CB_FSR;
	*reg(fsr) = 2;
	hakios_gpu_report("test");
	CHECK(written(fsr, SMMU_FSR_ALL, 0) < 0, "client report cleared an unrecovered fault");
	hakios_gpu_stop();
	CHECK(logged("shutdown FAIL") && !g7_slots && !hakios_gpu_ready(), "missed fault: %s", log_text);
}

static void
gen7_lost_gx(void)
{
	gen7_service();
	*reg(G7_M(0x1f8d0)) = 3;
	uint64_t addr = GPU_ADDRESSES_START;
	uint32_t words = 4;
	gpu_recover = 1;
	CHECK(!hakios_gpu_submit(&addr, &words, 1) && gpu_gx_lost, "ignored GX power loss");
	CHECK(!hakios_gpu_recover() && !write_count, "attempted A6xx recovery");
	hakios_adreno_quiesce();
	CHECK(!hakios_gpu_ready() && !g7_slots && !g7_started &&
	    written(G7_R(0x808), 3, 0) < 0, "unsafe shutdown with GX off");
}

static void
gen7_quiesce(void)
{
	g7_smmu = SMMU;
	g7_gmu = GMU;
	g7_gpu = 0x3d00000;
	g7_slots = 6;
	g7_cp = g7_oob = g7_started = true;
	*reg(SMMU + SMMU_S2CR(6)) = 0x55;
	hakios_adreno_quiesce();
	CHECK(written(G7_R(0x808), 3, 0) == 0 && written(G7_M(0x1f994), 1u << 31, 0) == 1 &&
	    written(G7_RESET, 1, 0) == 2, "halt SQE before releasing power and resetting GMU");
	for (unsigned i = 0; i < 6; i++) {
		CHECK(*reg(SMMU + SMMU_S2CR(i)) == SMMU_S2CR_FAULT, "stream slot %u still active", i);
	}
	CHECK(*reg(SMMU + SMMU_S2CR(6)) == 0x55, "changed another stream");
	unsigned count = write_count;
	hakios_adreno_quiesce();
	CHECK(write_count == count, "quiesce touched stopped hardware");
}

static void
gen7_bad_ack(void)
{
	static uint32_t shared[4096];
	g7_hfi = (volatile struct hfi_table *)shared;
	g7_gmu = GMU;
	volatile uint32_t *rx = shared + 18, *reply = shared + 212 + 1024;
	uint32_t start = 0;
	rx[11] = 4;
	reply[0] = 0x1030a;
	reply[1] = 0x20010a; /* another sequence */
	CHECK(!g7_send(HFI_START, &start, 1) && !rx[10], "accepted unrelated ack");
	shared[16] = shared[17];
	reply[1] = 0x20010a;
	reply[2] = 1;
	CHECK(!g7_send(HFI_START, &start, 1) && !rx[10], "accepted failed ack");
	shared[16] = shared[17];
	reply[1] = 0x30010a;
	reply[2] = 0;
	CHECK(g7_send(HFI_START, &start, 1) && rx[10] == 4, "failed to consume good ack");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "gen7_fill", gen7_fill }, { "gen7_copy", gen7_copy },
		{ "gen7_triangle", gen7_triangle }, { "gen7_triangle_packets", gen7_triangle_packets },
		{ "gen7_texture", gen7_texture }, { "gen7_linear", gen7_linear }, { "gen7_blend", gen7_blend },
		{ "gen7_animation", gen7_animation },
		{ "gen7_client", gen7_client }, { "gen7_lost_gx", gen7_lost_gx },
		{ "gen7_no_firmware", gen7_no_firmware }, { "gen7_client_fault", gen7_client_fault },
		{ "gen7_quiesce", gen7_quiesce }, { "gen7_bad_ack", gen7_bad_ack },
		{ "quiesce_second_stream", quiesce_second_stream }, { "map_fails_between_levels", map_fails_between_levels },
		{ "unmap_makes_no_tables", unmap_makes_no_tables }, { "stale_stop_measures_ahb", stale_stop_measures_ahb },
		{ "stale_stop_without_ahb", stale_stop_without_ahb }, { "stop_after_cx", stop_after_cx },
		{ "stop_as_asked_keeps_cx", stop_as_asked_keeps_cx },
		{ "stop_with_cx_not_ours", stop_with_cx_not_ours }, { "short_answer", short_answer }, { "error_text", error_text },
		{ "zap_header_short", zap_header_short }, { "display_probe_bounded", display_probe_bounded },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
