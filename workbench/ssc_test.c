/* Exercise SSC's actual event decoder and the motion ABI without a DSP. */
#include <assert.h>
#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wformat"
#include "board/ssc.c"

void hakios_als_report(uint32_t value, const char *name) {}
const struct hakios_board *hakios_board(void) { return NULL; }
bool hakios_board_has(uint32_t feature) { return false; }

static void
send_report(uint32_t message, uint64_t time, const uint8_t *body, size_t length)
{
	uint8_t frame[96], id[24], event[48];
	struct pb f = { frame, sizeof(frame), 0, false };
	struct pb i = { id, sizeof(id), 0, false };
	struct pb e = { event, sizeof(event), 0, false };
	pb_fixed(&i, 1, 1, 8);
	pb_fixed(&i, 2, 2, 8);
	pb_fixed(&e, 1, message, 4);
	pb_fixed(&e, 2, time, 8);
	pb_bytes(&e, 3, body, length);
	pb_bytes(&f, 1, id, i.length);
	pb_bytes(&f, 2, event, e.length);
	assert(!f.overflow && !i.overflow && !e.overflow);
	report(frame, f.length);
}

static void
steps(void)
{
	const unsigned s = HAKIOS_MOTION_STEPS;
	const uint8_t zero[] = { 8, 0 }, batch[] = { 8, 0xac, 2 };
	const uint8_t missing[] = { 16, 1 }, truncated[] = { 8, 0x80 };
	const uint8_t too_many[] = { 8, 0x80, 0x80, 0x80, 0x80, 0x10 };
	const uint8_t overflow[] = { 8, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 2 };
	const uint8_t duplicate[] = { 8, 1, 8, 2 };
	const uint32_t totals[] = { 0, 1, 300, 0xffffff, 0x1000001, 0x1000003, 0xffffffff };
	for (unsigned i = 0; i < sizeof(totals) / sizeof(totals[0]); i++) {
		float f = (float)totals[i];
		uint32_t expected;
		memcpy(&expected, &f, sizeof(expected));
		assert(step_bits(totals[i]) == expected);
	}

	ssc.peer = 1;
	ssc.sensor[s].found = true;
	ssc.sensor[s].low = 1;
	ssc.sensor[s].high = 2;
	active = 1u << s;
	send_report(775, 11, zero, sizeof(zero));
	send_report(1028, 12, batch, sizeof(batch));
	send_report(1028, 13, missing, sizeof(missing));
	send_report(1028, 14, truncated, sizeof(truncated));
	send_report(1028, 15, too_many, sizeof(too_many));
	send_report(1028, 16, duplicate, sizeof(duplicate));
	send_report(1028, 17, overflow, sizeof(overflow));
	assert(ssc.bad == 5 && ssc.motion.streaming == active);
	assert(ssc.motion.sample[s].count == 2 && ssc.motion.sample[s].hub_time == 12);
	assert(ssc.motion.sample[s].v[0] == step_bits(300));
	assert(ssc.ring.count[s] == 2 && ssc.ring.sample[s][0].v[0] == 0);
	assert(ssc.ring.sample[s][1].v[0] == step_bits(300));
	/* Other hubs report the same value as a standard float sample. */
	const uint8_t standard[] = { 0x0d, 0, 0, 0x80, 0x3f };
	send_report(1025, 18, standard, sizeof(standard));
	assert(ssc.motion.sample[s].count == 3 && ssc.motion.sample[s].v[0] == step_bits(1));
}

int
main(int argc, char **argv)
{
	if (argc == 1) {
		puts("steps");
		return 0;
	}
	if (strcmp(argv[1], "steps") != 0) return 1;
	steps();
	return 0;
}
