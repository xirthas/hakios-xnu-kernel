/*
 * One direct, single-sample Gen7.4 draw, included by adreno_gen7.h. No
 * userspace programs, addresses or command buffers. Register and ISA
 * references: Freedreno a6xx.xml, adreno_pm4.xml and Turnip 25.0.7
 * (sysmem, chip 0x07030002). Register offsets are in dwords.
 *
 * A square render target keeps 3D pitch and viewport independent of the
 * panel stride. 768 is the size of this test fixture, not a screen mode.
 */
#define G7_SIDE 768u
#define G7_SHADER 0x14000000u
#define G7_VS G7_SHADER
#define G7_FS (G7_SHADER + 128)
#define G7_VBO (G7_SHADER + 256)
#define G7_TILE 0x1c000000u
#define G7_MRT (G7_TILE + 4096)
#define G7_TILE_BYTES (G7_SIDE * G7_SIDE * 4)

static struct gpu_block g7_program, g7_tile;
static uint32_t g7_left, g7_top;

static bool
g7_triangle_prepare(void)
{
	const uint32_t width = g7_pitch / 4, height = g7_rows;
	/* Native instructions, little-endian pairs. The VS scales xy by
	 * c1.x (7/8), passing zw and RGBA through. The FS interpolates all
	 * four components using the pixel's perspective barycentrics.
	 * Each occupies one zero-padded group of 16 instructions. */
	static const uint32_t vs[] = {
		0x10040000, 0x40700900, /* (rpt1)mul.f r0.x, (r)r0.x, c1.x */
		0, 0x03000000           /* end */
	};
	static const uint32_t fs[] = {
		0x00002000, 0x47308b02, /* (rpt3)bary.f (ei)r0.z, (r)0, r0.x */
		0, 0x03000000           /* end */
	};
	/* Two float4s per vertex. Store IEEE 754 bits to keep kernel code
	 * free of FP instructions. The viewport's Y axis points down. */
	const uint32_t one = 0x3f800000, neg = 0xbf800000;
	const uint32_t vertices[] = {
		  0, neg, 0, one, one,   0,   0, one, /* red at the top */
		neg, one, 0, one,   0, one,   0, one, /* green at bottom left */
		one, one, 0, one,   0,   0, one, one  /* blue at bottom right */
	};

	if (width < G7_SIDE || height < G7_SIDE ||
	    !block_new(&core_space, &g7_program, G7_SHADER, 4096, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &g7_tile, G7_TILE, G7_TILE_BYTES + 8192, PTE_CORE)) {
		return false;
	}
	g7_left = (width - G7_SIDE) / 2;
	g7_top = (height - G7_SIDE) / 2;
	uint8_t *program = (uint8_t *)g7_program.memory;
	memcpy(program, vs, sizeof(vs));
	memcpy(program + (G7_FS - G7_SHADER), fs, sizeof(fs));
	memcpy(program + (G7_VBO - G7_SHADER), vertices, sizeof(vertices));
	to_memory(g7_program.memory, g7_program.size);
	return true;
}

static void
g7_triangle_state(void)
{
	/* BR only, no visibility pass. Render into linear system memory. */
	ring_command(0x17, 1);
	ring((1u << 27) | 1);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_register(0xab1f, 0x1fffeff); /* HLSQ invalidate */
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_command(0x43, 3); /* CP_SET_DRAW_STATE, disable all deferred groups */
	ring(0x40000);
	ring(0);
	ring(0);
	/* Cold context RAM cannot be assumed zero. Disable unused stages
	 * and initialise both halves of each scissor before the first draw. */
	static const uint16_t zero[] = {
		0x8100, 0x810b, 0x8898, 0x8872, 0x8098, 0x8881, 0x8114, /* LRZ, depth, stencil */
		0x8890, 0x88d4, 0xab21, 0xb307, 0x88d3, /* window and bin offsets */
		0x880e, 0xa9ac, 0x880f, 0xa98a, 0x8821, 0x8864, /* dither, sRGB, blend */
		0x8004, 0x9b00, 0x9109, 0x9802, /* layer, primitive and tessellation */
		0xb300, 0x80a2, 0x8802, 0x80a4, 0x8804, 0xb304, /* MSAA */
		0xa83b, 0xa83f, 0xa863, 0xa867, 0xa894, 0xa898, /* HS, DS, GS */
		0xa81e, 0xa81f, 0xa820, 0xa821, 0xa825, 0xa82d, /* VS private memory */
		0x9b07, 0xa008, 0x910c, 0x910b, /* multiview */
		0xa985, 0xa986, 0xa987, 0xa988, 0xa9a9, 0xaa01, /* FS private memory */
		0xa006, 0x9806, 0xa9aa, 0x880a, 0x8810, 0x8101, 0x8109, /* PS inputs */
		0xaa02, 0xaa03, 0x880b, 0x9216, 0x9305, 0x9808, /* aliases and stream out */
		0x8001, 0x809b, 0xa00e, 0xa00f, 0xa007, /* VS clip, VFD offsets and mode */
		0x80d0, 0x8070, 0x88c0, 0x80b0, 0x80f0, /* scissor origins and Z minimum */
		0x9107, 0x9317, 0x8801, 0x8116, 0x980a, 0x8099, /* raster modes */
		0x88f4, 0xa9ad, 0x80f4 /* fragment shading rate */
	};
	for (unsigned i = 0; i < sizeof(zero) / sizeof(*zero); i++) {
		ring_register(zero[i], 0);
	}
	ring_register(RB_CCU_CNTL, 0x68);
	ring_register(0x88e5, 0x80000000); /* 4 x 256 KiB before colour cache */
	ring_register(0x9804, 0x3f); /* PC_MODE_CNTL */
	ring_register(0x9306, 1); /* disable stream output */
	ring_register(0xb309, 0xa2); /* SP_TP_MODE_CNTL */
	ring_register(0x80a1, 0x03000000); /* GRAS/RB bin control, direct */
	ring_register(0x8800, 0x03000000);
	ring_register(0x8812, 0x3ff);
	ring_register(0x8e06, 0x02080000);
	ring_register(0x8110, 2);
	ring_register(0x8e09, 4);
	ring_command(CP_SET_MARKER, 1);
	ring(1); /* RM6_DIRECT_RENDER */
	ring_command(0x64, 1); /* CP_SET_VISIBILITY_OVERRIDE */
	ring(1);
	ring_command(0x63, 1); /* CP_SET_MODE */
	ring(0);

	/* MRT0, BGRA8 linear, uncompressed. The GPU sees only a private
	 * target here. No framebuffer mapping exists until after readback. */
	ring_register(0x8822, FORMAT_8888 | (1u << 13));
	ring_register(0x8823, G7_SIDE * 4 / 64);
	ring_register(0x8824, G7_TILE_BYTES / 64);
	ring_register(0x8825, G7_MRT);
	ring_register(0x8826, 0);
	ring_register(0xa996, FORMAT_8888);
	ring_register(0x8102, FORMAT_8888);
	ring_register(0xb301, 4); /* single sample in SP, GRAS and RB */
	ring_register(0x80a3, 4);
	ring_register(0x8803, 4);

	/* Shader configuration and constant space. VS input and output
	 * registers are r0.xyzw (position) and r1.xyzw (colour). */
	ring_register(0xab00, 5); /* SP_MODE_CONTROL */
	ring_register(0xab1f, 0x9f);
	ring_register(0xa823, 0x100); /* SP_VS_CONFIG */
	ring_register(0xa827, 0x102); /* HLSQ_VS_CNTL */
	ring_register(0xab04, 0x100); /* SP_FS_CONFIG */
	ring_register(0xab03, 0x101); /* HLSQ_FS_CNTL */
	ring_register(0xa800, 0x100100); /* VS: two full registers */
	ring_register(0xa824, 1);
	ring_register(0xa81b, 0);
	ring_register(0xa81c, G7_VS);
	ring_register(0xa81d, 0);
	ring_command(0x32, 7); /* CP_LOAD_STATE6_GEOM, one vec4 at VS c1 */
	ring(0x604001);
	ring(0);
	ring(0);
	ring(0x3f600000);
	ring(0);
	ring(0);
	ring(0);

	/* Fetch two float4 attributes with no system values or instancing. */
	ring_register(0xa000, 0x202);
	ring_register(0xa001, 0xfcfcfcfc);
	ring_register(0xa002, 0xfcfc);
	ring_register(0xa003, 0xfcfcfcfc);
	ring_register(0xa004, 0xfc);
	ring_register(0xa005, 0xfcfc);
	ring_register(0xa009, 1);
	ring_register(0xa010, G7_VBO);
	ring_register(0xa011, 0);
	ring_register(0xa012, 3 * 32);
	ring_command(0x5c, 2); /* CP_CONTEXT_REG_BUNCH, VFD_FETCH[0].STRIDE */
	ring(0xa013);
	ring(32);
	ring_register(0xa090, 0xc8200000); /* VFD_DECODE position */
	ring_register(0xa091, 1);
	ring_register(0xa092, 0xc8200200); /* byte offset 16 */
	ring_register(0xa093, 1);
	ring_register(0xa0d0, 0xf); /* VFD_DEST r0, r1 */
	ring_register(0xa0d1, 0x4f);

	/* Link the colour at varying 0, followed by clip position at 4. */
	ring_register(0xa803, 0x0f000f04);
	ring_register(0xa813, 0x400);
	ring_register(0x9301, 0xff0408); /* VPC_VS_PACK */
	ring_register(0x9101, 0xffff00);
	ring_register(0x9311, 0xffff00);
	ring_register(0x9b01, 8);
	ring_register(0xa802, 2);
	ring_register(0x9104, 0xffffff);
	ring_register(0x9314, 0xffffff);
	ring_register(0x9200, 0); /* perspective interpolation */
	ring_register(0x9208, 0);
	ring_register(0x9212, 0xfffffff0);
	for (uint32_t i = 1; i < 4; i++) {
		ring_register(0x9212 + i, ~0u);
	}
	ring_register(0x9304, 0xff01ff04);

	/* Pixel barycentrics at r0.xy. Export four components from r0.z. */
	ring_register(0xa980, 0x81500100);
	ring_register(0xab05, 1);
	ring_register(0xa982, 0);
	ring_register(0xa983, G7_FS);
	ring_register(0xa984, 0);
	ring_register(0xa99e, 0x1ff7fc0);
	ring_register(0xa9c7, 7);
	ring_register(0xa9c8, 0xfcfcfcfc);
	ring_register(0xa9c9, 0xfcfcfc00);
	ring_register(0xa9ca, 0xfcfcfcfc);
	ring_register(0xa9cb, 0xfcfc);
	ring_register(0xa9ae, 0x302);
	ring_register(0xa9c6, 3);
	ring_register(0x8005, 1);
	ring_register(0x8809, 0x401);
	ring_register(0xa98c, 0xfcfcfc00);
	ring_register(0xa98e, 2);
	ring_register(0xa98b, 0xf);
	ring_register(0x880d, 0xf);
	ring_register(0xa98d, 1);
	ring_register(0x880c, 1);
	ring_register(0xa989, 0x100);
	ring_register(0x8865, 0xffff0100);
	ring_register(0x8820, 0x780); /* RGBA writes, no blending */

	/* Viewport offset/scale = 384.0 in X/Y. Clip at the target bounds,
	 * no culling, depth, stencil or multisampling. */
	for (uint32_t i = 0; i < 4; i++) {
		ring_register(0x8010 + i, 0x43c00000);
	}
	ring_register(0x8014, 0);
	ring_register(0x8015, 0x3f800000);
	ring_register(0x8071, 0x3f800000);
	ring_register(0x88c1, 0x3f800000);
	const uint32_t br = (G7_SIDE - 1) * 0x10001;
	ring_register(0x80f1, br); /* window */
	ring_register(0x80d1, br); /* viewport */
	ring_register(0x80b1, br); /* screen */
	ring_register(0x80a0, 2);
	ring_register(0x8006, 0x65194);
	ring_register(0x8094, 1);
	ring_register(0x8870, 1);
	ring_register(0x8871, 0);
	ring_register(0x8880, 0);
	ring_register(0x8090, 0x2010);
	ring_register(0x8000, 0xe0);
	ring_register(0x9108, 3);
	ring_register(0x9809, 3);
	ring_register(0x9307, 3);
	ring_command(0x38, 3); /* CP_DRAW_INDX_OFFSET */
	ring(0xd84); /* triangle list, automatic vertex indices */
	ring(1);
	ring(3);
}

/* Compute barycentric weights at pixel centres, in half pixels. The
 * diagonal edges never hit a centre. Allow a single UNORM rounding step. */
static bool
g7_triangle_pixel(uint32_t x, uint32_t y, uint32_t pixel)
{
	const int span = G7_SIDE * 7 / 8;
	int dx = 2 * (int)x + 1 - (int)G7_SIDE;
	int dy = 2 * (int)y + 1 - ((int)G7_SIDE - span);
	if (dy >= 2 * span || dy <= 2 * dx || dy <= -2 * dx) {
		return pixel == 0;
	}
	int weights[] = { dy + 2 * dx, dy - 2 * dx, 4 * span - 2 * dy };
	for (unsigned i = 0; i < 3; i++) {
		int expected = (255 * weights[i] + 2 * span) / (4 * span);
		int delta = (int)((pixel >> (8 * i)) & 255) - expected;
		if (delta < -1 || delta > 1) {
			return false;
		}
	}
	return pixel >> 24 == 255;
}

static bool
g7_triangle_check(const volatile uint32_t *pixels)
{
	for (uint32_t y = 0; y < G7_SIDE; y++) {
		for (uint32_t x = 0; x < G7_SIDE; x++) {
			uint32_t pixel = pixels[y * G7_SIDE + x];
			if (!g7_triangle_pixel(x, y, pixel)) {
				printf("adreno7: triangle mismatch at %u,%u read %#x\n", x, y, pixel);
				return false;
			}
		}
	}
	return true;
}

static bool
g7_triangle_draw(volatile uint32_t *target)
{
	g7_triangle_state();
	if (!g7_finish(target, "CP_DRAW_INDX_OFFSET")) {
		return false;
	}
	hakios_cache_invalidate(g7_tile.memory, g7_tile.memory + g7_tile.size);
	const volatile uint32_t *base = (const volatile uint32_t *)g7_tile.memory;
	const volatile uint32_t *pixels = base + 1024;
	printf("adreno7: triangle top %#x left %#x right %#x center %#x\n",
	    pixels[96 * G7_SIDE + 384], pixels[696 * G7_SIDE + 96],
	    pixels[696 * G7_SIDE + 672], pixels[384 * G7_SIDE + 384]);
	for (unsigned i = 0; i < 1024; i++) {
		if (base[i] || pixels[G7_SIDE * G7_SIDE + i]) {
			printf("adreno7: triangle guard overwritten\n");
			return false;
		}
	}
	if (!g7_triangle_check(pixels) || ring_at + 6 * G7_SIDE + 2 >= RING_WORDS) {
		return false;
	}
	printf("adreno7: verified triangle coverage, RGB interpolation and guards\n");
	/* Only the GPU writes the centred result. Copy whole rows because
	 * the packed scanout stride need not be a valid 3D pitch. */
	for (uint32_t y = 0; y < G7_SIDE; y++) {
		g7_memcpy(G7_MRT + y * G7_SIDE * 4,
		    G7_IMAGE + G7_GUARD + (g7_top + y) * g7_pitch + g7_left * 4, G7_SIDE);
	}
	g7_wait_writes();
	return g7_drain("centre triangle");
}

/* Compare both the staging frame and final scanout to the checked
 * shader output, including every black pixel outside the square. */
static bool
g7_triangle_frame(const volatile uint32_t *pixels)
{
	const uint32_t *tile = (const uint32_t *)(g7_tile.memory + 4096);
	const uint32_t width = g7_pitch / 4;
	for (uint32_t y = 0; y < g7_rows; y++) {
		for (uint32_t x = 0; x < width; x++) {
			uint32_t u = x - g7_left, v = y - g7_top;
			uint32_t want = u < G7_SIDE && v < G7_SIDE ? tile[v * G7_SIDE + u] : 0;
			if (pixels[y * width + x] != want) {
				printf("adreno7: frame mismatch at %u,%u\n", x, y);
				return false;
			}
		}
	}
	return true;
}
