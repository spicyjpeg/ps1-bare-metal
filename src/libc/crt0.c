/*
 * ps1-bare-metal - Copyright (C) 2023-2026 spicyjpeg
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>
#include "ps1/cop0.h"

typedef void (*Function)(void);

/* Linker symbols */

// These are defined by the linker script. Note that these are not variables,
// they are virtual symbols whose location matches their value. The simplest way
// to turn them into pointers is to declare them as arrays.
extern uint8_t _bssStart[], _bssEnd[];
extern uint8_t _appRamEnd[];

extern const Function _initArrayStart[], _initArrayEnd[];
extern const Function _finiArrayStart[], _finiArrayEnd[];

/* Heap API (used by malloc) */

static uintptr_t heapEnd   = (uintptr_t) _bssEnd;
static uintptr_t heapLimit = (uintptr_t) _appRamEnd;

void *sbrk(ptrdiff_t incr) {
	uintptr_t end    = heapEnd;
	uintptr_t newEnd = heapEnd + incr + 7;
	newEnd          -= newEnd % 8;

	if (newEnd >= heapLimit)
		return 0;

	heapEnd = newEnd;
	return (void *) end;
}

/* Program entry point */

int main(int argc, const char **argv);

int _start(int argc, const char **argv) {
	// Set $gp to point to the middle of the .sdata/.sbss sections, ensuring
	// variables placed in those sections can be quickly accessed. See the
	// linker script for more details.
	__asm__ volatile("la $gp, _gp\n");

	// Set $sp to the top of bottom of the stack, since loaders aren't always
	// reliable at setting it for us.
	__asm__ volatile("la $sp, _sp\n");

	// Ensure the GTE is accessible in order for the intrinsics defined in clz.s
	// to work properly even if main() does not initialize it.
	cop0_setReg(COP0_STATUS, cop0_getReg(COP0_STATUS) | COP0_STATUS_CU2);

	// Set all uninitialized variables to zero by clearing the BSS section.
	__builtin_memset(_bssStart, 0, _bssEnd - _bssStart);

	// Invoke all global constructors if any, then main() and finally all global
	// destructors.
	for (const Function *ctor = _initArrayStart; ctor < _initArrayEnd; ctor++)
		(*ctor)();

	int returnValue = main(argc, argv);

	for (const Function *dtor = _finiArrayStart; dtor < _finiArrayEnd; dtor++)
		(*dtor)();

	return returnValue;
}
