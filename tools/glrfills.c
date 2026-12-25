// Checks the GPU renderer's (src/glr.c) bookkeeping of what is drawn on the GPU and what is in RDRAM: runs of
// fills, CPU writes and CPU reads on it and on the software RDP must leave the same RDRAM. No ROM is needed.
//
//   glrfills [RUNS]    (300 random ones by default, after the fixed ones; N64RUN_VULKAN=1 for Vulkan)
//
// Prints each run that differs, with its commands, and exits with 1 if any does.
#include "n64.h"
#include "rdp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE = 0x200000, WIDTH = 320, ROWS = 240, STEPS = 12 };

// FILL: from x0, y0 to x1, y1 (both in) in color with the scissor's bottom at bottom. WRITE and READ: the
// CPU's, of bytes bytes from pixel x0 of row y0.
struct Step { enum { FILL, WRITE, READ } kind; int x0, y0, x1, y1, bottom, bytes; uint32_t color; };

static uint32_t seed = 1;
static uint32_t dice(uint32_t n) {
	seed = seed * 1664525u + 1013904223u;
	return (seed >> 8) % n;
}

static void apply(struct N64* n, const struct Step* s) {
	uint32_t const at = IMAGE + (uint32_t) (s->y0 * WIDTH + s->x0) * 2;
	if (s->kind == WRITE) {
		n64RdramWrite(n, at, (uint32_t) s->bytes);
		memset(&n->rdram[at], (int) (s->color & 0xFF), (size_t) s->bytes);
	} else if (s->kind == READ) {
		rdpWaitRead(n, at, (uint32_t) s->bytes);
	} else {
		uint64_t const commands[] = {
			0x27ull << 56,
			0x3Full << 56 | 2ull << 51 | (uint64_t) (WIDTH - 1) << 32 | IMAGE,
			0x3Eull << 56 | 0x3C0000,
			0x2Full << 56 | 3ull << 52,
			0x2Dull << 56 | (uint64_t) (WIDTH * 4) << 12 | (uint64_t) (s->bottom * 4),
			0x37ull << 56 | s->color,
			0x36ull << 56 | (uint64_t) (s->x1 * 4) << 44 | (uint64_t) (s->y1 * 4) << 32 | (uint64_t) (s->x0 * 4) << 12 | (uint64_t) (s->y0 * 4),
		};
		rdpCommands(n, commands, sizeof commands / sizeof *commands);
	}
}

// Runs the steps on both and compares the image. The machines go on from the run before.
static bool same(struct N64* gpu, struct N64* cpu, const struct Step* steps, int count, const char* name) {
	for (int i = 0; i < count; ++i) {
		apply(gpu, &steps[i]);
		apply(cpu, &steps[i]);
	}
	uint32_t const bytes = WIDTH * ROWS * 2;
	rdpWaitRead(gpu, IMAGE, bytes);
	rdpWaitRead(cpu, IMAGE, bytes);
	if (!memcmp(&gpu->rdram[IMAGE], &cpu->rdram[IMAGE], bytes)) {
		return true;
	}
	uint32_t at = 0;
	while (gpu->rdram[IMAGE + at] == cpu->rdram[IMAGE + at]) {
		++at;
	}
	printf("%s differs, first at %u,%u\n", name, at / 2 % WIDTH, at / 2 / WIDTH);
	for (int i = 0; i < count; ++i) {
		const struct Step* s = &steps[i];
		if (s->kind == FILL) {
			printf("  fill %d,%d-%d,%d %08x, scissor bottom %d\n", s->x0, s->y0, s->x1, s->y1, s->color, s->bottom);
		} else {
			printf("  CPU %s %d bytes at %d,%d\n", s->kind == WRITE ? "write" : "read", s->bytes, s->x0, s->y0);
		}
	}
	// The runs after this one start from the same image.
	n64RdramWrite(gpu, IMAGE, bytes);
	memcpy(&gpu->rdram[IMAGE], &cpu->rdram[IMAGE], bytes);
	return false;
}

int main(int argc, char** argv) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	static struct GfxOwnHost host = { .application = "glrfills" };
	host.vulkan = getenv("N64RUN_VULKAN") != NULL;
	struct N64* gpu = n64Create(), * cpu = n64Create();
	gpu->glrHost = gfxOwnHost(&host);
	gpu->rdpGl = true, cpu->rdpGl = false;
	gpu->rdpGpu = cpu->rdpGpu = false;
	gpu->rdpThreads = cpu->rdpThreads = 0;
	rdpStartRenderers(gpu);
	if (!gpu->rdpGl || !gpu->glr) {
		printf("no GPU renderer\n");
		return 2;
	}
	int bad = 0;
	// Two halves of a color wholly below the scissor, over rows the CPU has read back.
	static const struct Step below[] = { { FILL, 0, 0, 319, 239, 240, 0, 0x00010001 }, { READ, 0, 0, 0, 0, 0, 4, 0 }, { FILL, 10, 150, 20, 150, 40, 0, 0xD801E001 } };
	bad += !same(gpu, cpu, below, 3, "fill below the scissor");
	// The CPU writes above drawn rows, then a draw that reaches them.
	static const struct Step above[] = { { FILL, 6, 163, 105, 192, 240, 0, 0xE895E895 }, { WRITE, 14, 95, 0, 0, 0, 64, 0x4E }, { FILL, 217, 20, 224, 220, 240, 0, 0xE3B9E3B9 } };
	bad += !same(gpu, cpu, above, 3, "CPU write above drawn rows");
	// The same with a draw that stays above the row written.
	static const struct Step shorter[] = { { FILL, 6, 163, 105, 192, 240, 0, 0x18C718C7 }, { WRITE, 14, 95, 0, 0, 0, 64, 0x72 }, { FILL, 217, 20, 224, 40, 240, 0, 0x5A5B5A5B } };
	bad += !same(gpu, cpu, shorter, 3, "CPU write between drawn rows");
	int const runs = argc > 1 ? atoi(argv[1]) : 300;
	for (int k = 0; k < runs; ++k) {
		struct Step steps[STEPS];
		int const count = 3 + (int) dice(STEPS - 2);
		for (int i = 0; i < count; ++i) {
			struct Step* s = &steps[i];
			uint32_t const what = dice(8);
			*s = (struct Step) { .kind = what < 5 ? FILL : what < 7 ? WRITE : READ, .x0 = (int) dice(WIDTH - 64), .y0 = (int) dice(ROWS - 4), .color = dice(1 << 16) };
			s->x1 = s->x0 + (int) dice(64), s->y1 = s->y0 + (int) dice((uint32_t) (ROWS - s->y0));
			s->bottom = dice(4) ? ROWS : 1 + (int) dice(ROWS);
			s->bytes = 4 << dice(9);
			s->color = s->color | (dice(4) ? s->color : dice(1 << 16)) << 16;
		}
		char name[32];
		snprintf(name, sizeof name, "run %d", k);
		bad += !same(gpu, cpu, steps, count, name);
	}
	printf("%d of %d runs differ from the software RDP\n", bad, runs + 3);
	fflush(stdout);
	_Exit(bad != 0);
}
