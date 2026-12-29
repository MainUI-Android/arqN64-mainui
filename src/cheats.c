/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "n64.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void cheatsClear(struct Cheats* c) {
	for (size_t i = 0; i < c->count; ++i) {
		free(c->list[i].words);
	}
	free(c->list);
	c->list = NULL;
	c->count = 0;
}

static bool isWrite(uint32_t type) {
	return type == 0x80 || type == 0x81 || type == 0x88 || type == 0x89 || type == 0xA0 || type == 0xA1 || type == 0xF0 || type == 0xF1;
}

static uint32_t topOf(const struct Cheat* t) {
	uint32_t top = 0;
	for (size_t k = 0; k + 1 < t->count; k += 2) {
		uint32_t const type = t->words[k] >> 24;
		if (!isWrite(type) && (type < 0xD0 || type > 0xD3)) {
			continue;
		}
		bool const repeated = k && t->words[k - 2] >> 24 == 0x50;
		uint32_t const times = repeated ? (t->words[k - 2] >> 8) & 0xFF : 1, step = repeated ? t->words[k - 2] & 0xFF : 0;
		for (uint32_t i = 0; i < times; ++i) {
			uint32_t const end = (t->words[k] & 0xFFFFFF) + i * step + 1;
			top = end <= RDRAM_SIZE && end > top ? end : top;
		}
	}
	return top;
}

// A cheat's GameShark codes: address and value words, 12 hex digits each, with anything but letters and
// digits in and between them (spaces, "+" or ";" between codes). A cheat with a code that isn't whole is
// left off: a value the player is to give (XXXX), or another device's code with 16 digits, would shift
// the ones after it.
void cheatsSet(struct Cheats* c, unsigned index, bool enabled, const char* code) {
	if (index >= c->count) {
		struct Cheat* more = realloc(c->list, ((size_t) index + 1) * sizeof(*more));
		if (!more) {
			return;
		}
		memset(more + c->count, 0, ((size_t) index + 1 - c->count) * sizeof(*more));
		c->list = more, c->count = (size_t) index + 1;
	}
	struct Cheat* t = &c->list[index];
	free(t->words);
	t->words = NULL, t->count = 0, t->top = 0;
	if (!enabled || !code || !(t->words = malloc((strlen(code) / 12 * 2 + 2) * sizeof(uint32_t)))) {
		return;
	}
	uint64_t value = 0;
	size_t got = 0;
	bool whole = true, gap = false;  // gap: something between this code's digits
	for (const char* p = code; *p && whole; ++p) {
		unsigned char const ch = (unsigned char) *p;
		if (isxdigit(ch)) {
			// Digits that go on past a code written with a gap make it a longer one.
			whole = got || !gap;
			value = value << 4 | (uint64_t) (isdigit(ch) ? ch - '0' : tolower(ch) - 'a' + 10);
			if (++got == 12) {
				t->words[t->count++] = (uint32_t) (value >> 16), t->words[t->count++] = (uint32_t) value & 0xFFFF;
				value = 0, got = 0;
			}
		} else if (isalnum(ch) || ch == '?' || ((ch == '+' || ch == ';') && got && got != 8)) {
			whole = false;
		} else {
			gap = got != 0;
		}
	}
	if (!whole || got) {
		free(t->words);
		t->words = NULL, t->count = 0;
	}
	t->top = topOf(t);
}

bool cheatsNeedPak(const struct Cheats* c) {
	for (size_t i = 0; i < c->count; ++i) {
		if (c->list[i].top > RDRAM_SIZE / 2) {
			return true;
		}
	}
	return false;
}

// One code's write, only when memory doesn't hold its value already (a code that patches the game's
// code doesn't throw its compiled blocks away every frame).
static void cheatWrite(struct N64* n, uint32_t address, uint32_t value) {
	int const size = (address >> 24) & 1 ? 2 : 1;
	uint32_t const vaddr = 0x80000000u | (address & 0xFFFFFF);
	value &= size == 2 ? 0xFFFF : 0xFF;
	// Past the console's memory, nothing.
	if ((address & 0xFFFFFF) >= n->ramSize) {
		return;
	}
	if (n64Peek(n, vaddr, size) != value) {
		n64Poke(n, vaddr, size, value);
	}
}

// The codes on, before each field once the game shows pictures (the VI on; a code written during the
// boot breaks it): writes (80/81, A0/A1 uncached, 88/89 GS button, F0/F1 at boot, all kept up), D0-D3
// (equal or not, 8 or 16 bits) deciding the next code that isn't one of them, so that several in a row
// must all hold, and 50 repeating the code after it (both are one code to a condition).
void cheatsApply(struct N64* n, const struct Cheats* c) {
	if (!(n->vi.reg[0] & 3)) {
		return;
	}
	for (size_t i = 0; i < c->count; ++i) {
		const uint32_t* w = c->list[i].words;
		size_t const count = c->list[i].count;
		// Without the Expansion Pak, one that needs it is left off whole: its other codes may send the game
		// to what it would have put there.
		if (c->list[i].top > n->ramSize) {
			continue;
		}
		for (size_t k = 0; k + 1 < count; k += 2) {
			uint32_t const address = w[k], value = w[k + 1];
			int const type = (int) (address >> 24);
			if (type >= 0xD0 && type <= 0xD3) {
				int const size = type & 1 ? 2 : 1;
				uint32_t const now = (address & 0xFFFFFF) < n->ramSize ? n64Peek(n, 0x80000000u | (address & 0xFFFFFF), size) : 0;
				bool const equal = now == (value & (size == 2 ? 0xFFFF : 0xFF));
				if (equal != (type <= 0xD1)) {
					do {
						k += 2;
					} while (k + 1 < count && w[k] >> 28 == 0xD);
					if (k + 1 < count && w[k] >> 24 == 0x50) {
						k += 2;
					}
				}
			} else if (type == 0x50 && k + 3 < count) {
				uint32_t const times = (address >> 8) & 0xFF, step = address & 0xFF;
				for (uint32_t t = 0; t < times; ++t) {
					cheatWrite(n, w[k + 2] + t * step, w[k + 3] + t * (uint32_t) (int16_t) value);
				}
				k += 2;
			} else if (isWrite((uint32_t) type)) {
				cheatWrite(n, address, value);
			}
		}
	}
}
