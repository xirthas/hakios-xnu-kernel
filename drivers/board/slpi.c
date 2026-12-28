/*
 * A separate sensors low-power island (SLPI). Qualcomm's DSPS host has
 * its own private SMEM partition and PAS ID. Build the common steps in
 * a second translation unit so the two link threads never share queues.
 * IPCRTR and FastRPC must both reach the same sensor host.
 */
#define HAKIOS_SLPI 1
#define DSP_NAME "slpi"
#define DSP_LABEL "SENSOR DSP"
#define SMEM_ADSP 3
#define ITEM_SMP2P_OURS 430
#define ITEM_SMP2P_THEIRS 481
#define ITEM_CRASH_REASON 424
#define IPCC_LPASS 4u
#define PAS_ADSP 12
#include "adsp.c"

void hakios_slpi_start(void);
void hakios_slpi_stop(void);
void hakios_slpi_quiesce(void);

/* Called on the ADSP worker only after it handed the shared rails over.
 * Order normal shutdown against a boot still waiting for a DSP reply. */
static LCK_MTX_DECLARE(lifecycle, &adsp_lock_group);
static bool stopping;

void
hakios_slpi_start(void)
{
	static bool (*const boot[])(void) = {
		step_survey, step_firmware, step_mailbox, step_header, step_image,
		step_our_item, step_start, step_queues, step_link, step_qrtr,
	};
	const struct hakios_board *b = hakios_board();
	if (!b || !hakios_board_has(HAKIOS_HAS_SLPI) || !b->slpi.memory || !b->slpi.memory_size) return;
	lck_mtx_lock(&lifecycle);
	if (stopping || dsp_started) {
		lck_mtx_unlock(&lifecycle);
		return;
	}
	rsc.phys = b->rpmh.rsc;
	aoss.phys = b->ipc.aoss;
	ipcc.phys = b->ipc.ipcc;
	smem_lock.phys = b->ipc.smem_lock;
	adsp_firmware = b->adsp.firmware;
	adsp_memory = b->slpi.memory;
	adsp_memory_size = b->slpi.memory_size;
	quiet = true;
	new_from = STEPS + 1;
	pause_ms = 0;
	listen_seconds = 2;
	tell("slpi: starting sensor DSP at %#x, PAS %u\n", adsp_memory, PAS_ADSP);
	for (unsigned i = 0; i < sizeof(boot) / sizeof(boot[0]); i++) {
		step = i + 1;
		if (!boot[i]()) {
			tell("slpi: FAILED at step %u (%s)\n", step, last_write);
			if (dsp_started) dsp_shutdown("bring-up failed");
			image_forget();
			lck_mtx_unlock(&lifecycle);
			return;
		}
	}
	unsigned services = 0;
	lck_mtx_lock(&qrtr_lock);
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there) {
			services++;
			tell("slpi: QRTR service %u at node %u port %u\n",
			    qrtr_servers[i].service, qrtr_servers[i].node, qrtr_servers[i].port);
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	tell("slpi: SLPI UP AND LINKED, node %u, %u services\n", qrtr_peer, services);
	/* The sensor domain needs its registry before SSC can find the chips. */
	if (b->slpi.fastrpc_stream) hakios_fastrpc_dsp_up(&sensor_link);
	hakios_ssc_dsp_up(&qrtr_ops);
	lck_mtx_unlock(&lifecycle);
}

void
hakios_slpi_stop(void)
{
	lck_mtx_lock(&lifecycle);
	stopping = true;
	if (dsp_started) {
		hakios_ssc_dsp_down();
		hakios_fastrpc_dsp_down();
		bool down = dsp_shutdown("the run is about to end");
		tell("slpi: stop ack %u, PAS shutdown %s\n", stopped_by_its_word, down ? "ok" : "FAILED");
	}
	lck_mtx_unlock(&lifecycle);
}

void
hakios_slpi_quiesce(void)
{
	if (!dsp_started) return;
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}
