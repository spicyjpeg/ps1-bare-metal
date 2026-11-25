/*
 * ps1-bare-metal - Copyright (C) 2023-2026 spicyjpeg
 * SPDX-License-Identifier: MIT
 */

/*
 * We saw how to initialize the GPU and get basic graphics on screen in the last
 * tutorial. It's now time to add motion to the mix: we're going to draw a
 * square bouncing around the screen, DVD player screensaver style. This may
 * sound simple, but there are a few caveats we'll have to look out for.
 *
 * We need some sort of timer for our animation, synchronized to the display
 * output so that the position of our square is only updated once per frame;
 * moreover, we shouldn't draw to the same frame that is currently being sent to
 * the display (doing so would introduce screen tearing and flicker). We are
 * thus going to keep *two* frames in VRAM, drawing one while while the other is
 * being displayed, then swap them and run our update logic each time the GPU is
 * done sending the previous frame (i.e. during the vertical sync/blanking
 * interval). This will also cap our frame rate to the display's refresh rate
 * (50 or 60 Hz depending on video mode).
 *
 * This is a common practice known as page flipping or double buffering. You can
 * read more about it here if you are not familiar with it:
 *     https://gameprogrammingpatterns.com/double-buffer.html
 *
 * NOTE: from this example onwards, any GPU function introduced in a previous
 * example will be omitted and the respective copy from common/gpu.c will be
 * used instead. To prevent conflicts with gpu.c definitions, some newly
 * introduced (such as waitForVSync() below) or modified (such as setupGPU())
 * functions will have to be suffixed with an underscore.
 */

#include <stdbool.h>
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

	// We cannot directly tell when the GPU is done sending a frame to the
	// display, but we can rely on the vertical sync signal it sends to another
	// peripheral known as the interrupt controller. The interrupt controller
	// may have been previously configured to force the CPU to jump to code
	// outside of our control (typically in the PS1's BIOS kernel) when vsync
	// starts, which would interfere with our code waiting for it. We can
	// prevent that by "masking" (disabling) the vsync interrupt: it will still
	// be tracked but will no longer trigger any handler.
	INTC_MASK &= ~(1 << IRQ_VSYNC);
}

static void waitForVSync_(void) {
	// With the interrupt masked, we can safely reset (acknowledge) its
	// respective flag then wait for it to be set again by the GPU, indicating
	// vertical blanking has started.
	INTC_REG = ~(1 << IRQ_VSYNC);

	while (!(INTC_REG & (1 << IRQ_VSYNC)))
		__asm__ volatile("");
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

	bool secondBuffer = false;

	for (;;) {
		// Determine where to draw the next frame in VRAM. We'll arrange the two
		// framebuffers horizontally, at (0, 0) and (SCREEN_WIDTH, 0)
		// respectively, and alternate between them.
		int bufferX = secondBuffer ? SCREEN_WIDTH : 0;
		int bufferY = 0;

		// Set the scissoring region to match the current buffer and enable
		// dithering.
		waitForGP0Ready();
		GPU_GP0 = gp0_setPage(0, true, false);
		GPU_GP0 = gp0_fbOffset1(bufferX, bufferY);
		GPU_GP0 = gp0_fbOffset2(
			bufferX + SCREEN_WIDTH  - 1,
			bufferY + SCREEN_HEIGHT - 1
		);
		GPU_GP0 = gp0_fbOrigin(bufferX, bufferY);

		// Clear the buffer by filling it with solid gray, then draw the yellow
		// bouncing square using a rectangle command.
		waitForGP0Ready();
		GPU_GP0 = gp0_rgb(64, 64, 64) | gp0_vramFill();
		GPU_GP0 = gp0_xy(bufferX, bufferY);
		GPU_GP0 = gp0_xy(SCREEN_WIDTH, SCREEN_HEIGHT);

		waitForGP0Ready();
		GPU_GP0 = gp0_rgb(255, 255, 0) | gp0_rectangle(false, false, false);
		GPU_GP0 = gp0_xy(x, y);
		GPU_GP0 = gp0_xy(32, 32);

		// Update the square's position and velocity.
		x += velocityX;
		y += velocityY;

		if ((x <= 0) || (x >= (SCREEN_WIDTH - 32)))
			velocityX = -velocityX;
		if ((y <= 0) || (y >= (SCREEN_HEIGHT - 32)))
			velocityY = -velocityY;

		// Wait for the GPU to finish drawing and enter vertical blanking, then
		// start displaying the newly rendered frame and switch to the other
		// buffer for the next main loop iteration.
		waitForGP0Ready();
		waitForVSync_();
		GPU_GP1 = gp1_fbOffset(bufferX, bufferY);

		secondBuffer = !secondBuffer;
	}

	return 0;
}
