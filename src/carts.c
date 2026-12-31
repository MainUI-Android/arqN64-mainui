/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
// Cartridges whose save chip is a 16 Kbit EEPROM (every other cartridge answers as a 4 Kbit EEPROM),
// by the game ID at 0x3B in the header: the games ares's database (ISC licence) lists with a 2 KiB
// EEPROM, with its rules by region (0x3E) and revision (0x3F).
#include "n64.h"

#include <string.h>

static const char gameIds16k[][4] = {
	"N3D", "NB7", "NCW", "NCZ", "ND2", "ND6", "NDO", "NEP", "NEV", "NFU", "NGC", "NGT",
	"NIM", "NM8", "NMV", "NMX", "NNB", "NPD", "NPP", "NR7", "NRZ", "NUB", "NYS",
	// The kiosk demos of two of those games, under IDs of their own (they only read the EEPROM's
	// status; an unreleased cartridge that shares one of the IDs never touches its EEPROM).
	"NDP", "NNX",
};

bool cartEeprom16k(const uint8_t* rom) {
	for (size_t i = 0; i < sizeof(gameIds16k) / sizeof(*gameIds16k); ++i) {
		if (!memcmp(rom + 0x3B, gameIds16k[i], 3)) {
			return true;
		}
	}
	// Two games have it in their Japanese releases only (the others save to a Controller Pak), and
	// one in all its releases but the first two Japanese ones (which have SRAM).
	bool const japan = rom[0x3E] == 'J';
	if (japan && (!memcmp(rom + 0x3B, "ND3", 3) || !memcmp(rom + 0x3B, "ND4", 3))) {
		return true;
	}
	return !memcmp(rom + 0x3B, "NK4", 3) && (!japan || rom[0x3F] >= 2);
}

// Hacks of a 1996 3D platformer, told by their size: the game itself is 8 MiB. Some crash with the console's
// time for a cartridge DMA, in lle too.
bool cartQuickPi(const uint8_t* rom, size_t size) {
	return !memcmp(rom + 0x3B, "NSM", 3) && size > 8 << 20;
}

// Games that miss a frame with the RDP's times as measured, which on a console they don't: an action game's
// fade never ends once its first frame, 15.4 of the 16.7 ms there are, is late. (What its pixels that fail
// the alpha compare cost isn't measured.)
static const char gameIdsQuickRdp[][4] = {
	"NHC",
};

bool cartQuickRdp(const uint8_t* rom) {
	for (size_t i = 0; i < sizeof(gameIdsQuickRdp) / sizeof(*gameIdsQuickRdp); ++i) {
		if (!memcmp(rom + 0x3B, gameIdsQuickRdp[i], 3)) {
			return true;
		}
	}
	return false;
}

// Games whose controller thread drops a request that comes while its SI transfer is still going, which
// the CPU's and the graphics' timings in hle accuracy bring about: the SI takes the emulators' time there.
static const char gameIdsQuickSi[][4] = {
	"NFO",
};

bool cartQuickSi(const uint8_t* rom) {
	for (size_t i = 0; i < sizeof(gameIdsQuickSi) / sizeof(*gameIdsQuickSi); ++i) {
		if (!memcmp(rom + 0x3B, gameIdsQuickSi[i], 3)) {
			return true;
		}
	}
	return false;
}

// Games whose own graphics microcode keeps their timing races won in lle and mle accuracy, where the
// built-in one finishes tasks sooner (the controller thread then waits for a read the SI refused).
static const char gameIdsGfxRsp[][4] = {
	"NFO",
};

bool cartGfxRsp(const uint8_t* rom) {
	for (size_t i = 0; i < sizeof(gameIdsGfxRsp) / sizeof(*gameIdsGfxRsp); ++i) {
		if (!memcmp(rom + 0x3B, gameIdsGfxRsp[i], 3)) {
			return true;
		}
	}
	return false;
}

// Images, by the two CRCs at 0x10 in the header, that boot only with the fast CPU from power-on: made
// on emulators, they hang with the caches' timing (in lle too).
static const uint64_t bootUntimed[] = {
	0x01CE221E1457165Aull, // a fan-made 3D platformer (a hack)
};

bool cartBootUntimed(const uint8_t* rom) {
	uint64_t id = (uint64_t) be32(rom + 0x10) << 32 | be32(rom + 0x14);
	for (size_t i = 0; i < sizeof(bootUntimed) / sizeof(*bootUntimed); ++i) {
		if (bootUntimed[i] == id) {
			return true;
		}
	}
	return false;
}

// Retail cartridges that leave the Expansion Pak unused, by the two CRCs at 0x10 in the header and
// their size (a hack keeping the CRCs of the game it changes is mostly a different size). Each ran
// 40 seconds with and without one, Start and A pressed along the way, wrote nothing above 4 MiB and
// came out the same; none is on Nintendo's list of the games that use it.
static const struct {
	uint64_t id;
	uint32_t size;
} noExpansion[] = {
#include "carts_pak.inc"
};

bool cartNoExpansion(const uint8_t* rom, size_t size) {
	uint64_t id = (uint64_t) be32(rom + 0x10) << 32 | be32(rom + 0x14);
	for (size_t i = 0; i < sizeof(noExpansion) / sizeof(*noExpansion); ++i) {
		if (noExpansion[i].id == id && noExpansion[i].size == size) {
			return true;
		}
	}
	return false;
}

// The boot code's checksum over the first megabyte after the header (as the boot code works it out
// for each lockout chip). False if the header has it already.
bool cartBootChecksum(const uint8_t* rom, size_t size, int cic, uint8_t seedByte, uint32_t out[2]) {
	if (size < 0x101000) {
		return false;
	}
	uint32_t seed = cic == 6103 ? 0xA3886759u : cic == 6105 ? 0xDF26F436u : cic == 6106 ? 0x1FEA617Au : seedByte * 0x5D588B65u + 1;
	uint32_t t1 = seed, t2 = seed, t3 = seed, t4 = seed, t5 = seed, t6 = seed;
	for (uint32_t i = 0x1000; i < 0x101000; i += 4) {
		uint32_t d = be32(rom + i);
		if (t6 + d < t6) {
			++t4;
		}
		t6 += d;
		t3 ^= d;
		uint32_t s = d & 31;
		uint32_t r = s ? d << s | d >> (32 - s) : d;
		t5 += r;
		t2 ^= t2 >= d ? r : t6 ^ d;
		t1 += cic == 6105 ? be32(rom + 0x40 + 0x710 + (i & 0xFF)) ^ d : t5 ^ d;
	}
	uint32_t crc1, crc2;
	if (cic == 6103) {
		crc1 = (t6 ^ t4) + t3, crc2 = (t5 ^ t2) + t1;
	} else if (cic == 6106) {
		crc1 = t6 * t4 + t3, crc2 = t5 * t2 + t1;
	} else {
		crc1 = t6 ^ t4 ^ t3, crc2 = t5 ^ t2 ^ t1;
	}
	out[0] = crc1;
	out[1] = crc2;
	return crc1 != be32(rom + 0x10) || crc2 != be32(rom + 0x14);
}

// The cartridge's SRAM (32 KB) or FlashRAM (128 KB, a Macronix MX29L1101: a new part as libultra
// tells them apart, pages of 128 bytes at their own addresses) at 0x08000000. Which one the game
// has shows in its first use: a flash command, or the SRAM reached first.
enum { FLASH_READ, FLASH_ID, FLASH_STATUS, FLASH_SECTOR_ERASE, FLASH_CHIP_ERASE, FLASH_PROGRAM };

static void flashCommand(struct N64* n, uint32_t v) {
	uint32_t const offset = (v & 0xFFFF) * 128;
	switch (v >> 24) {
	case 0x4B:
		n->flashMode = FLASH_SECTOR_ERASE;
		n->flashOffset = offset;
		break;
	case 0x3C:
		n->flashMode = FLASH_CHIP_ERASE;
		break;
	case 0x78:
		if (n->flashMode == FLASH_SECTOR_ERASE && n->flashOffset < sizeof(n->flash)) {
			uint32_t size = sizeof(n->flash) - n->flashOffset < 0x4000 ? sizeof(n->flash) - n->flashOffset : 0x4000;
			memset(&n->flash[n->flashOffset], 0xFF, size);
		} else if (n->flashMode == FLASH_CHIP_ERASE) {
			memset(n->flash, 0xFF, sizeof(n->flash));
		}
		n->flashStatus = 0x08;
		n->flashMode = FLASH_STATUS;
		n->saveDirty = true;
		break;
	case 0xA5:
		if (offset + 128 <= sizeof(n->flash)) {
			memcpy(&n->flash[offset], n->flashPage, 128);
		}
		n->flashStatus = 0x04;
		n->flashMode = FLASH_STATUS;
		n->saveDirty = true;
		break;
	case 0xB4:
		n->flashMode = FLASH_PROGRAM;
		break;
	case 0xD2:
		n->flashMode = FLASH_STATUS;
		break;
	case 0xE1:
		// A 2000 puzzle game waits for status bit 0 after asking for the ID (mupen64plus).
		n->flashMode = FLASH_ID;
		n->flashStatus |= 1;
		break;
	case 0xF0:
		n->flashMode = FLASH_READ;
		break;
	}
}

// A byte the PI reads at offset in the save chip's space (a DMA to RDRAM).
uint8_t cartSaveByte(struct N64* n, uint32_t offset) {
	static const uint8_t flashId[8] = { 0x11, 0x11, 0x80, 0x01, 0x00, 0xC2, 0x00, 0x1D };
	if (n->saveKind == SAVE_UNKNOWN) {
		n->saveKind = SAVE_SRAM;
	}
	if (n->saveKind == SAVE_SRAM) {
		return offset < sizeof(n->sram) ? n->sram[offset] : 0;
	}
	switch (n->flashMode) {
	case FLASH_READ:
		return n->flash[offset & (sizeof(n->flash) - 1)];
	case FLASH_ID:
		return offset < 8 ? flashId[offset] : 0;
	}
	return 0;
}

// A byte the PI writes there (a DMA from RDRAM): to the SRAM, or the flash's page buffer.
void cartSaveStore(struct N64* n, uint32_t offset, uint8_t v) {
	if (n->saveKind == SAVE_UNKNOWN) {
		n->saveKind = SAVE_SRAM;
	}
	if (n->saveKind == SAVE_SRAM) {
		if (offset < sizeof(n->sram)) {
			n->sram[offset] = v;
			n->saveDirty = true;
		}
	} else if (n->flashMode == FLASH_PROGRAM && offset < sizeof(n->flashPage)) {
		n->flashPage[offset] = v;
	}
}

// A word the CPU reads there: the flash's status, or the SRAM.
uint32_t cartSaveRead32(struct N64* n, uint32_t offset) {
	if (n->saveKind == SAVE_FLASH) {
		return n->flashMode == FLASH_STATUS && offset == 0 ? n->flashStatus : 0;
	}
	return offset + 4 <= sizeof(n->sram) ? be32(&n->sram[offset]) : 0;
}

// A word the CPU writes there: a flash command (at 0x10000), its status, or the SRAM.
void cartSaveWrite32(struct N64* n, uint32_t offset, uint32_t v) {
	if (offset >= 0x10000) {
		n->saveKind = SAVE_FLASH;
		flashCommand(n, v);
	} else if (n->saveKind == SAVE_FLASH) {
		if (n->flashMode == FLASH_STATUS) {
			n->flashStatus = (uint8_t) v;
		}
	} else if (offset + 4 <= sizeof(n->sram)) {
		put32(&n->sram[offset], v);
		n->saveDirty = true;
	}
}

// A Controller Pak as libultra formats one: the ID block in block 1 of page 0 (and its copies in
// blocks 3, 4 and 6), the index table in page 1 (and its copy in page 2) with every page free, and
// no notes.
void pakFormat(uint8_t* pak) {
	memset(pak, 0, 0x8000);
	// Repaired, a random number, the serial number, the device ID (bit 0: a Controller Pak), one bank
	// and version 0, then the sums of the first 14 halfwords and of their complements.
	uint8_t id[32] = {
		0xFF, 0xFF, 0xFF, 0xFF, 0x05, 0x1A, 0x5F, 0x13, 0, 0, 0, 0, 0, 0, 0, 0,
		0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x01, 0x01, 0x00,
	};
	uint16_t sum = 0, isum = 0;
	for (int i = 0; i < 28; i += 2) {
		uint16_t h = (uint16_t) (id[i] << 8 | id[i + 1]);
		sum = (uint16_t) (sum + h);
		isum = (uint16_t) (isum + (uint16_t) ~h);
	}
	id[28] = (uint8_t) (sum >> 8), id[29] = (uint8_t) sum, id[30] = (uint8_t) (isum >> 8), id[31] = (uint8_t) isum;
	static const int blocks[4] = { 1, 3, 4, 6 };
	for (int i = 0; i < 4; ++i) {
		memcpy(&pak[blocks[i] * 32], id, 32);
	}
	// The index table: pages 0-4 the system's, the rest free (3), and byte 1 the sum of the bytes
	// from entry 5 on.
	uint8_t* table = &pak[0x100];
	uint8_t check = 0;
	for (int i = 5; i < 128; ++i) {
		table[2 * i + 1] = 3;
		check = (uint8_t) (check + 3);
	}
	table[1] = check;
	memcpy(&pak[0x200], table, 0x100);
}
