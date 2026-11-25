/*
 * ps1-bare-metal - Copyright (C) 2023-2026 spicyjpeg
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include "ps1/gpucmd.h"
#include "ps1/registers.h"

// In order for GTE Z averaging to work properly, GPU_ORDERING_TABLE_SIZE should
// be set to either a relatively high value (1024 or more) or a multiple of 12
// (i.e. both 3 and 4). Higher values will take up more memory but are required
// to render more complex scenes with wide depth ranges correctly.
#define GPU_CHAIN_BUFFER_SIZE   4096
#define GPU_ORDERING_TABLE_SIZE  240

typedef struct {
	uint32_t buffers[2][GPU_CHAIN_BUFFER_SIZE];
	uint32_t *currentBuffer, *nextPacket;
} GP0Allocator;

typedef struct {
	uint32_t orderingTables[2][GPU_ORDERING_TABLE_SIZE];
	uint32_t buffers[2][GPU_CHAIN_BUFFER_SIZE];
	uint32_t *currentTable, *currentBuffer, *nextPacket;
} OrderedGP0Allocator;

typedef struct {
	uint8_t  u, v;
	uint16_t width, height;
	uint16_t page, clut;
} TextureInfo;

#ifdef __cplusplus
extern "C" {
#endif

static inline GP1VideoMode getCurrentVideoMode(void) {
	return ((GPU_STAT & GPU_STAT_NPB_BITMASK) == GPU_STAT_NPB_PAL)
		? GP1_MODE_PAL
		: GP1_MODE_NTSC;
}

void setupGPU(
	GP1VideoMode     mode,
	GP1HorizontalRes horizontalRes,
	GP1VerticalRes   verticalRes,
	unsigned int     width,
	unsigned int     height
);
void waitForGP0Ready(void);
void waitForGP0ReadReady(void);
void waitForGPUDMADone(void);
void waitForVSync(void);

void sendGPULinkedList(const void *data);
void sendVRAMData(
	const void   *data,
	unsigned int x,
	unsigned int y,
	unsigned int width,
	unsigned int height
);
void receiveVRAMData(
	void         *data,
	unsigned int x,
	unsigned int y,
	unsigned int width,
	unsigned int height
);

void clearOrderingTable(uint32_t *table, size_t numEntries);

static inline void initGP0Allocator(GP0Allocator *alloc) {
	alloc->currentBuffer = alloc->buffers[0];
	alloc->nextPacket    = alloc->buffers[0];
}
static inline void initOrderedGP0Allocator(OrderedGP0Allocator *alloc) {
	alloc->currentTable  = alloc->orderingTables[0];
	alloc->currentBuffer = alloc->buffers[0];
	alloc->nextPacket    = alloc->buffers[0];

	clearOrderingTable(alloc->orderingTables[0], GPU_ORDERING_TABLE_SIZE);
}

uint32_t *allocateGP0Packet(GP0Allocator *alloc, size_t numCommands);
uint32_t *allocateOrderedGP0Packet(
	OrderedGP0Allocator *alloc,
	unsigned int        zIndex,
	size_t              numCommands
);
void submitGP0Chain(GP0Allocator *alloc);
void submitOrderedGP0Chain(OrderedGP0Allocator *alloc);

void uploadTexture(
	TextureInfo  *info,
	const void   *data,
	unsigned int x,
	unsigned int y,
	unsigned int width,
	unsigned int height
);
void uploadIndexedTexture(
	TextureInfo   *info,
	const void    *image,
	const void    *palette,
	unsigned int  imageX,
	unsigned int  imageY,
	unsigned int  paletteX,
	unsigned int  paletteY,
	unsigned int  width,
	unsigned int  height,
	GP0ColorDepth colorDepth
);

#ifdef __cplusplus
}
#endif
