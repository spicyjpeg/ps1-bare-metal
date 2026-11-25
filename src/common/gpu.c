/*
 * ps1-bare-metal - Copyright (C) 2023-2026 spicyjpeg
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "common/gpu.h"
#include "ps1/gpucmd.h"
#include "ps1/registers.h"

#define DMA_CHUNK_SIZE 16

void setupGPU(
	GP1VideoMode     mode,
	GP1HorizontalRes horizontalRes,
	GP1VerticalRes   verticalRes,
	unsigned int     width,
	unsigned int     height
) {
	int x = 0x760;
	int y = (mode == GP1_MODE_PAL) ? 0xa3 : 0x88;

	int offsetX = (width  * gp1_clockMultiplierH(horizontalRes)) / 2;
	int offsetY = (height / gp1_clockDividerV(verticalRes))      / 2;

	GPU_GP1 = gp1_resetGPU();
	GPU_GP1 = gp1_fbRangeH(x - offsetX, x + offsetX);
	GPU_GP1 = gp1_fbRangeV(y - offsetY, y + offsetY);
	GPU_GP1 = gp1_fbMode(
		horizontalRes,
		verticalRes,
		mode,
		verticalRes == GP1_VRES_512,
		GP1_COLOR_16BPP
	);
	GPU_GP1 = gp1_dispBlank(false);

	INTC_MASK &= ~(1 << IRQ_VSYNC);

	DMAC_PCR          |= 0
		| DMAC_PCR_CH_ENABLE(DMA_GPU)
		| DMAC_PCR_CH_ENABLE(DMA_OTC);
	DMAC_CHCR(DMA_GPU) = 0;
	DMAC_CHCR(DMA_OTC) = 0;
}

void waitForGP0Ready(void) {
	while (!(GPU_STAT & GPU_STAT_WFEP))
		__asm__ volatile("");
}

void waitForGP0ReadReady(void) {
	while (!(GPU_STAT & GPU_STAT_RFFL))
		__asm__ volatile("");
}

void waitForGPUDMADone(void) {
	while (DMAC_CHCR(DMA_GPU) & DMAC_CHCR_ENABLE)
		__asm__ volatile("");
	while (!(GPU_STAT & GPU_STAT_WFEP))
		__asm__ volatile("");
}

void waitForVSync(void) {
	INTC_REG = ~(1 << IRQ_VSYNC);

	while (!(INTC_REG & (1 << IRQ_VSYNC)))
		__asm__ volatile("");
}

void sendGPULinkedList(const void *data) {
	waitForGPUDMADone();
	assert(!((uintptr_t) data % 4));

	GPU_GP1 = gp1_dmaRequestMode(GP1_DREQ_GP0_WRITE);

	DMAC_MADR(DMA_GPU) = (uintptr_t) data;
	DMAC_CHCR(DMA_GPU) = 0
		| DMAC_CHCR_DIR_WRITE
		| DMAC_CHCR_MODE_LIST
		| DMAC_CHCR_ENABLE;
}

void sendVRAMData(
	const void   *data,
	unsigned int x,
	unsigned int y,
	unsigned int width,
	unsigned int height
) {
	waitForGPUDMADone();
	assert(!((uintptr_t) data % 4));

	GPU_GP1 = gp1_dmaRequestMode(GP1_DREQ_NONE);

	waitForGP0Ready();
	GPU_GP0 = gp0_vramWrite();
	GPU_GP0 = gp0_xy(x, y);
	GPU_GP0 = gp0_xy(width, height);

	const uint32_t *ptr   = (const uint32_t *) data;
	size_t         length = (width * height + 1) / 2;

	waitForGP0Ready();

	for (; length % DMA_CHUNK_SIZE; length--)
		GPU_GP0 = *(ptr++);

	if (length > 0) {
		length /= DMA_CHUNK_SIZE;
		GPU_GP1 = gp1_dmaRequestMode(GP1_DREQ_GP0_WRITE);

		DMAC_MADR(DMA_GPU) = (uintptr_t) ptr;
		DMAC_BCR (DMA_GPU) = DMA_CHUNK_SIZE | (length << 16);
		DMAC_CHCR(DMA_GPU) = 0
			| DMAC_CHCR_DIR_WRITE
			| DMAC_CHCR_MODE_SLICE
			| DMAC_CHCR_ENABLE;
	}
}

void receiveVRAMData(
	void         *data,
	unsigned int x,
	unsigned int y,
	unsigned int width,
	unsigned int height
) {
	waitForGPUDMADone();
	assert(!((uintptr_t) data % 4));

	GPU_GP1 = gp1_dmaRequestMode(GP1_DREQ_NONE);

	waitForGP0Ready();
	GPU_GP0 = gp0_vramRead();
	GPU_GP0 = gp0_xy(x, y);
	GPU_GP0 = gp0_xy(width, height);

	uint32_t *ptr   = (uint32_t *) data;
	size_t   length = (width * height + 1) / 2;

	waitForGP0ReadReady();

	for (; length % DMA_CHUNK_SIZE; length--)
		*(ptr++) = GPU_GP0;

	if (length > 0) {
		length /= DMA_CHUNK_SIZE;
		GPU_GP1 = gp1_dmaRequestMode(GP1_DREQ_GP0_READ);

		DMAC_MADR(DMA_GPU) = (uintptr_t) ptr;
		DMAC_BCR (DMA_GPU) = DMA_CHUNK_SIZE | (length << 16);
		DMAC_CHCR(DMA_GPU) = 0
			| DMAC_CHCR_DIR_READ
			| DMAC_CHCR_MODE_SLICE
			| DMAC_CHCR_ENABLE;
	}
}

void clearOrderingTable(uint32_t *table, size_t numEntries) {
	assert(!((uintptr_t) table % 4));

	DMAC_MADR(DMA_OTC) = (uintptr_t) &table[numEntries - 1];
	DMAC_BCR (DMA_OTC) = numEntries;
	DMAC_CHCR(DMA_OTC) = 0
		| DMAC_CHCR_DIR_READ
		| DMAC_CHCR_REVERSE
		| DMAC_CHCR_MODE_BURST
		| DMAC_CHCR_ENABLE
		| DMAC_CHCR_TRIGGER;

	while (DMAC_CHCR(DMA_OTC) & DMAC_CHCR_ENABLE)
		__asm__ volatile("");
}

uint32_t *allocateGP0Packet(GP0Allocator *alloc, size_t numCommands) {
	assert(numCommands <= DMA_CHUNK_SIZE);

	uint32_t *ptr      = alloc->nextPacket;
	alloc->nextPacket += numCommands + 1;

	*ptr = gp0_tag(numCommands, alloc->nextPacket);
	assert(alloc->nextPacket < &(alloc->currentBuffer)[GPU_CHAIN_BUFFER_SIZE]);

	return &ptr[1];
}

uint32_t *allocateOrderedGP0Packet(
	OrderedGP0Allocator *alloc,
	unsigned int        zIndex,
	size_t              numCommands
) {
	assert(numCommands <= DMA_CHUNK_SIZE);
	assert(zIndex      <  GPU_ORDERING_TABLE_SIZE);

	uint32_t *ptr      = alloc->nextPacket;
	alloc->nextPacket += numCommands + 1;

	*ptr = gp0_tag(numCommands, (void *) alloc->currentTable[zIndex]);
	alloc->currentTable[zIndex] = gp0_tag(0, ptr);

	assert(alloc->nextPacket < &(alloc->currentBuffer)[GPU_CHAIN_BUFFER_SIZE]);

	return &ptr[1];
}

void submitGP0Chain(GP0Allocator *alloc) {
	*(alloc->nextPacket) = gp0_endTag(0);
	sendGPULinkedList(alloc->currentBuffer);

	alloc->currentBuffer = (alloc->currentBuffer == alloc->buffers[0])
		? alloc->buffers[1]
		: alloc->buffers[0];
	alloc->nextPacket    = alloc->currentBuffer;
}

void submitOrderedGP0Chain(OrderedGP0Allocator *alloc) {
	sendGPULinkedList(&(alloc->currentTable)[GPU_ORDERING_TABLE_SIZE - 1]);

	if (alloc->currentBuffer == alloc->buffers[0]) {
		alloc->currentTable  = alloc->orderingTables[1];
		alloc->currentBuffer = alloc->buffers[1];
	} else {
		alloc->currentTable  = alloc->orderingTables[0];
		alloc->currentBuffer = alloc->buffers[0];
	}

	alloc->nextPacket = alloc->currentBuffer;

	clearOrderingTable(alloc->currentTable, GPU_ORDERING_TABLE_SIZE);
}

void uploadTexture(
	TextureInfo  *info,
	const void   *data,
	unsigned int x,
	unsigned int y,
	unsigned int width,
	unsigned int height
) {
	assert((width <= 256) && (height <= 256));

	sendVRAMData(data, x, y, width, height);
	waitForGPUDMADone();
	GPU_GP0 = gp0_flushCache();

	info->page   = gp0_page(
		x /  64,
		y / 256,
		GP0_BLEND_SEMITRANS,
		GP0_COLOR_16BPP
	);
	info->clut   = 0;
	info->u      = (uint8_t)  (x %  64);
	info->v      = (uint8_t)  (y % 256);
	info->width  = (uint16_t) width;
	info->height = (uint16_t) height;
}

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
) {
	assert((width <= 256) && (height <= 256));

	int numColors    = (colorDepth == GP0_COLOR_8BPP) ? 256 : 16;
	int widthDivider = (colorDepth == GP0_COLOR_8BPP) ?   1 :  2;

	assert(!(paletteX % 16) && ((paletteX + numColors) <= 1024));

	sendVRAMData(image, imageX, imageY, width >> widthDivider, height);
	waitForGPUDMADone();
	sendVRAMData(palette, paletteX, paletteY, numColors, 1);
	waitForGPUDMADone();
	GPU_GP0 = gp0_flushCache();

	info->page   = gp0_page(
		imageX /  64,
		imageY / 256,
		GP0_BLEND_SEMITRANS,
		colorDepth
	);
	info->clut   = gp0_clut(paletteX / 16, paletteY);
	info->u      = (uint8_t)  ((imageX %  64) << widthDivider);
	info->v      = (uint8_t)  (imageY  % 256);
	info->width  = (uint16_t) width;
	info->height = (uint16_t) height;
}
