/*
 * ps1-bare-metal - Copyright (C) 2023-2026 spicyjpeg
 * SPDX-License-Identifier: MIT
 */

/*
 * In the previous two examples we saw how to control the GPU and draw graphics
 * by writing commands directly to the GP0 and GP1 registers. While this
 * approach is simple and easy to understand, it also limits performance: the
 * CPU always has to wait for the GPU to drain the GP0 queue before being able
 * to send it a new command (otherwise the GPU may miss it) and the GPU can in
 * turn only process commands while the CPU is actively feeding it, remaining
 * idle otherwise.
 *
 * To get around this limitation, the GPU (along with most of the PS1's other
 * peripherals) can instead be given access to main RAM and pointed at a buffer,
 * which it'll read into its GP0 queue automatically. This is accomplished
 * through a middleman peripheral known as the direct memory access (DMA)
 * controller, which resides alongside the CPU and can temporarily "borrow" RAM
 * access from it. We're going to see how to allocate a double-buffered command
 * area, populate it with GP0 commands and use DMA to feed it to the GPU
 * asynchronously without ever stalling on a command.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "common/gpu.h"
#include "ps1/gpucmd.h"
#include "ps1/registers.h"

static void setupGPU_(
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

	// Make sure GPU-related DMA channels are enabled and reset them. The OTC
	// channel is not used here, but will be introduced in later examples
	// showing how to use ordering tables.
	DMAC_PCR          |= 0
		| DMAC_PCR_CH_ENABLE(DMA_GPU)
		| DMAC_PCR_CH_ENABLE(DMA_OTC);
	DMAC_CHCR(DMA_GPU) = 0;
	DMAC_CHCR(DMA_OTC) = 0;
}

static void waitForGPUDMADone_(void) {
	// Wait for the GPU's DMA channel to finish any pending transfer, then wait
	// for the GPU itself to flush the last chunk.
	while (DMAC_CHCR(DMA_GPU) & DMAC_CHCR_ENABLE)
		__asm__ volatile("");
	while (!(GPU_STAT & GPU_STAT_WFEP))
		__asm__ volatile("");
}

static void sendGPULinkedList_(const void *data) {
	waitForGPUDMADone_();

	// Make sure the pointer is aligned to 32 bits (4 bytes). The DMA engine is
	// not capable of reading unaligned data.
	assert(!((uintptr_t) data % 4));

	// Tell the GPU to fetch GP0 commands from DMA whenever available.
	GPU_GP1 = gp1_dmaRequestMode(GP1_DREQ_GP0_WRITE);

	// Give DMA a pointer to the beginning of the data and tell it to send it in
	// "linked list" mode. The DMA unit will start running in the background and
	// parsing a chain of "packets", each consisting of a 32-bit header followed
	// by zero or more 32-bit GP0 command words.
	DMAC_MADR(DMA_GPU) = (uintptr_t) data;
	DMAC_CHCR(DMA_GPU) = 0
		| DMAC_CHCR_DIR_WRITE
		| DMAC_CHCR_MODE_LIST
		| DMAC_CHCR_ENABLE;
}

// Set up a bump allocator structure for our packets: a fixed-size buffer to
// write them into sequentially, plus a pointer to the first free word in the
// buffer. We'll make the allocation area double-buffered so that we can prepare
// a frame's packets while DMA is busy streaming the last frame's to the GPU.
#define DMA_CHUNK_SIZE           16
#define GPU_CHAIN_BUFFER_SIZE_ 4096

typedef struct {
	uint32_t buffers[2][GPU_CHAIN_BUFFER_SIZE_];
	uint32_t *currentBuffer, *nextPacket;
} GP0Allocator_;

static inline void initGP0Allocator_(GP0Allocator_ *alloc) {
	alloc->currentBuffer = alloc->buffers[0];
	alloc->nextPacket    = alloc->buffers[0];
}

static uint32_t *allocateGP0Packet_(GP0Allocator_ *alloc, size_t numCommands) {
	// Ensure no more than 16 command words are sent to the GPU at once, as they
	// would overrun the GP0 FIFO.
	assert(numCommands <= DMA_CHUNK_SIZE);

	// Grab the current pointer to the next packet and increment it to allocate
	// a new packet. We have to allocate an extra word for the packet's header,
	// which will contain the number of GP0 commands the packet holds as well as
	// a pointer to the next packet (or a "terminator" value to signal the end
	// of the transfer).
	uint32_t *ptr      = alloc->nextPacket;
	alloc->nextPacket += numCommands + 1;

	// Write the header and set its next packet pointer to the address of the
	// word that will be allocated by the next call.
	*ptr = gp0_tag(numCommands, alloc->nextPacket);

	// Make sure we haven't yet run out of space for future packets or a linked
	// list terminator, then return a pointer to the packet's first GP0 command.
	assert(alloc->nextPacket < &(alloc->currentBuffer)[GPU_CHAIN_BUFFER_SIZE_]);

	return &ptr[1];
}

static void submitGP0Chain_(GP0Allocator_ *alloc) {
	// Append an empty terminator packet to the current buffer's linked list and
	// start the DMA transfer.
	*(alloc->nextPacket) = gp0_endTag(0);
	sendGPULinkedList_(alloc->currentBuffer);

	// Switch to the other buffer for the next chain and reset the allocation
	// pointer.
	alloc->currentBuffer = (alloc->currentBuffer == alloc->buffers[0])
		? alloc->buffers[1]
		: alloc->buffers[0];
	alloc->nextPacket    = alloc->currentBuffer;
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
	setupGPU_(
		getCurrentVideoMode(),
		SCREEN_HRES,
		SCREEN_VRES,
		SCREEN_WIDTH,
		SCREEN_HEIGHT
	);

	int x = 0, velocityX = 1;
	int y = 0, velocityY = 1;

	// Place the allocator structure among the executable's globals rather than
	// on the call stack by declaring it as static. This is recommended as the
	// buffers are relatively large (32 KB in this case, or potentially more if
	// GPU_CHAIN_BUFFER_SIZE_ is increased).
	static GP0Allocator_ alloc;
	bool                 secondBuffer = false;

	initGP0Allocator_(&alloc);

	for (;;) {
		// Our buffer swapping logic must be adjusted to take into account that
		// each frame now goes through three stages: the main loop preparing it,
		// DMA sending its packets to the GPU and finally the GPU displaying it.
		// We thus need to know where both the "back" buffer (the one our DMA
		// chain will render to, which also happens to be the currently
		// displayed one) and the "middle" one (the one the GPU is currently
		// drawing to) are in VRAM.
		int backBufferX = secondBuffer ? SCREEN_WIDTH : 0;
		int backBufferY = 0;
		int midBufferX  = secondBuffer ? 0 : SCREEN_WIDTH;
		int midBufferY  = 0;

		// Create a new DMA packet for each set of GP0 commands we're sending.
		uint32_t *ptr;

		ptr    = allocateGP0Packet_(&alloc, 4);
		ptr[0] = gp0_setPage(0, true, false);
		ptr[1] = gp0_fbOffset1(backBufferX, backBufferY);
		ptr[2] = gp0_fbOffset2(
			backBufferX + SCREEN_WIDTH  - 1,
			backBufferY + SCREEN_HEIGHT - 1
		);
		ptr[3] = gp0_fbOrigin(backBufferX, backBufferY);

		ptr    = allocateGP0Packet_(&alloc, 3);
		ptr[0] = gp0_rgb(64, 64, 64) | gp0_vramFill();
		ptr[1] = gp0_xy(backBufferX, backBufferY);
		ptr[2] = gp0_xy(SCREEN_WIDTH, SCREEN_HEIGHT);

		ptr    = allocateGP0Packet_(&alloc, 3);
		ptr[0] = gp0_rgb(255, 255, 0) | gp0_rectangle(false, false, false);
		ptr[1] = gp0_xy(x, y);
		ptr[2] = gp0_xy(32, 32);

		x += velocityX;
		y += velocityY;

		if ((x <= 0) || (x >= (SCREEN_WIDTH - 32)))
			velocityX = -velocityX;
		if ((y <= 0) || (y >= (SCREEN_HEIGHT - 32)))
			velocityY = -velocityY;

		waitForGPUDMADone_();
		waitForVSync();

		// Display the frame the GPU rendered in the background from the last
		// chain we submitted, then submit the current one.
		GPU_GP1 = gp1_fbOffset(midBufferX, midBufferY);

		submitGP0Chain_(&alloc);
		secondBuffer = !secondBuffer;
	}

	return 0;
}
