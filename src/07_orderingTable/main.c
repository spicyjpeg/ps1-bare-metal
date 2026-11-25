/*
 * ps1-bare-metal - Copyright (C) 2023-2026 spicyjpeg
 * SPDX-License-Identifier: MIT
 */

/*
 * We have seen pretty much every core feature of the PS1's GPU at this point.
 * However, an important piece of functionality is still missing: we do not know
 * how to control the order the GPU processes our linked list packets in. This
 * may not sound particularly useful for 2D graphics but is crucial for 3D, as
 * we'll have to sort our polygons by distance to make sure items closest to the
 * camera are drawn last (the GPU has no depth buffer to help with this).
 *
 * Fortunately, linked lists lend themselves well to manipulation and sorting.
 * The DMA unit, which we've only used for its GPU channel so far, includes
 * another channel known as OTC, which can quickly generate a series of empty
 * (header-only) GPU DMA packets linked to each other and write them to RAM.
 * These packets will form what's known as an ordering table, a chain of dummy
 * packets whose purpose is to serve as "anchor points" for other packets to be
 * linked to. By having an ordering table with N items it is thus possible to
 * have N different "buckets" to sort packets into, with the ordering table
 * linking all buckets together and making sure the GPU draws them in order.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "common/gpu.h"
#include "ps1/gpucmd.h"
#include "ps1/registers.h"

static void clearOrderingTable_(uint32_t *table, size_t numEntries) {
	assert(!((uintptr_t) table % 4));

	// Set up the OTC DMA channel to write a new empty ordering table to RAM.
	// The table is always reversed and generated "backwards" (the last item in
	// the table is the first one that will be written), so we must give DMA a
	// pointer to the end of the table rather than its beginning. Since OTC is
	// not connected to an external peripheral, it must run in "burst" mode
	// (transferring all data at once with no chunking nor synchronization) with
	// a manual trigger rather than the slice mode we used for GPU DMA.
	DMAC_MADR(DMA_OTC) = (uintptr_t) &table[numEntries - 1];
	DMAC_BCR (DMA_OTC) = numEntries;
	DMAC_CHCR(DMA_OTC) = 0
		| DMAC_CHCR_DIR_READ
		| DMAC_CHCR_REVERSE
		| DMAC_CHCR_MODE_BURST
		| DMAC_CHCR_ENABLE
		| DMAC_CHCR_TRIGGER;

	// Wait for DMA to finish generating the table.
	while (DMAC_CHCR(DMA_OTC) & DMAC_CHCR_ENABLE)
		__asm__ volatile("");
}

// We are going to extend our GP0 packet allocator with a 32-entry ordering
// table for each packet buffer, which will give us 32 different Z indices.
#define DMA_CHUNK_SIZE           16
#define GPU_ORDERING_TABLE_SIZE_ 32

typedef struct {
	uint32_t orderingTables[2][GPU_ORDERING_TABLE_SIZE];
	uint32_t buffers[2][GPU_CHAIN_BUFFER_SIZE];
	uint32_t *currentTable, *currentBuffer, *nextPacket;
} OrderedGP0Allocator_;

static inline void initOrderedGP0Allocator_(OrderedGP0Allocator_ *alloc) {
	alloc->currentTable  = alloc->orderingTables[0];
	alloc->currentBuffer = alloc->buffers[0];
	alloc->nextPacket    = alloc->buffers[0];

	// Initialize one of the tables using OTC DMA prior to first use.
	clearOrderingTable_(alloc->orderingTables[0], GPU_ORDERING_TABLE_SIZE);
}

// We need a new variant of allocateGP0Packet() that takes the packet's Z index
// (i.e. the index of the "bucket" to link it to) as an additional argument. The
// table is reversed, so packets with higher Z values will be drawn first and
// between two packets with the same Z index the most recently added one will
// take precedence.
static uint32_t *allocateOrderedGP0Packet_(
	OrderedGP0Allocator_ *alloc,
	unsigned int         zIndex,
	size_t               numCommands
) {
	// Ensure both the packet length and index are within valid range.
	assert(numCommands <= DMA_CHUNK_SIZE);
	assert(zIndex      <  GPU_ORDERING_TABLE_SIZE_);

	uint32_t *ptr      = alloc->nextPacket;
	alloc->nextPacket += numCommands + 1;

	// Splice the new packet into the ordering table by:
	// - taking the address the ordering table entry currently points to;
	// - replacing that address with a pointer to the packet;
	// - linking the packet to the old address.
	*ptr = gp0_tag(numCommands, (void *) alloc->currentTable[zIndex]);
	alloc->currentTable[zIndex] = gp0_tag(0, ptr);

	assert(alloc->nextPacket < &(alloc->currentBuffer)[GPU_CHAIN_BUFFER_SIZE]);

	return &ptr[1];
}

static void submitOrderedGP0Chain_(OrderedGP0Allocator_ *alloc) {
	// Give DMA a pointer to the first (last) entry in the current table. There
	// is no need to explicitly terminate the linked list as OTC DMA already
	// inserts a terminator packet at the end of the table.
	sendGPULinkedList(&(alloc->currentTable)[GPU_ORDERING_TABLE_SIZE - 1]);

	// Switch to the other table and clear it to prepare for the next frame.
	if (alloc->currentBuffer == alloc->buffers[0]) {
		alloc->currentTable  = alloc->orderingTables[1];
		alloc->currentBuffer = alloc->buffers[1];
	} else {
		alloc->currentTable  = alloc->orderingTables[0];
		alloc->currentBuffer = alloc->buffers[0];
	}

	alloc->nextPacket = alloc->currentBuffer;

	clearOrderingTable_(alloc->currentTable, GPU_ORDERING_TABLE_SIZE);
}

#define SCREEN_HRES   GP1_HRES_320
#define SCREEN_VRES   GP1_VRES_256
#define SCREEN_WIDTH  320
#define SCREEN_HEIGHT 240

int main(int argc, const char **argv) {
	(void) argc;
	(void) argv;

	initSIO1TTY(115200);
	initPCSXTTY();
	setupGPU(
		getCurrentVideoMode(),
		SCREEN_HRES,
		SCREEN_VRES,
		SCREEN_WIDTH,
		SCREEN_HEIGHT
	);

	static OrderedGP0Allocator_ alloc;
	unsigned int                frameCounter = 0;

	initOrderedGP0Allocator_(&alloc);

	for (;;) {
		uint32_t *ptr;

		// Draw 16 stacked squares, animating their Z indices. The packets are
		// always allocated in the same order (top left to bottom right square),
		// but the table will reorder them as they are sent to the GPU.
		int x = 16, y = 24;

		int frontSquare = (frameCounter / 10) % 16;

		for (int i = 0; i < 16; i++) {
			uint32_t color  = gp0_rgb(i * 15, i * 15, 0);
			int      zIndex = (i < frontSquare)
				? (frontSquare - i)
				: (i - frontSquare);

			ptr    = allocateOrderedGP0Packet_(&alloc, zIndex, 3);
			ptr[0] = color | gp0_rectangle(false, false, false);
			ptr[1] = gp0_xy(x, y);
			ptr[2] = gp0_xy(32, 32);

			x += 16;
			y += 10;
		}

		// Place the framebuffer offset and screen clearing commands last as the
		// "furthest away" items in the table. This ensures they will be
		// executed first.
		int backBufferX = (frameCounter % 2) ? SCREEN_WIDTH : 0;
		int backBufferY = 0;
		int midBufferX  = (frameCounter % 2) ? 0 : SCREEN_WIDTH;
		int midBufferY  = 0;

		ptr    =
			allocateOrderedGP0Packet_(&alloc, GPU_ORDERING_TABLE_SIZE_ - 1, 3);
		ptr[0] = gp0_rgb(64, 64, 64) | gp0_vramFill();
		ptr[1] = gp0_xy(backBufferX, backBufferY);
		ptr[2] = gp0_xy(SCREEN_WIDTH, SCREEN_HEIGHT);

		ptr    =
			allocateOrderedGP0Packet_(&alloc, GPU_ORDERING_TABLE_SIZE_ - 1, 4);
		ptr[0] = gp0_setPage(0, true, false);
		ptr[1] = gp0_fbOffset1(backBufferX, backBufferY);
		ptr[2] = gp0_fbOffset2(
			backBufferX + SCREEN_WIDTH  - 1,
			backBufferY + SCREEN_HEIGHT - 1
		);
		ptr[3] = gp0_fbOrigin(backBufferX, backBufferY);

		waitForGPUDMADone();
		waitForVSync();
		GPU_GP1 = gp1_fbOffset(midBufferX, midBufferY);

		submitOrderedGP0Chain_(&alloc);
		frameCounter++;
	}

	return 0;
}
