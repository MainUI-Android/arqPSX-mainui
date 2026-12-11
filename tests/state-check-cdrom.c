/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// The CD-ROM's source, for tests/state-check.c (see state-check.h)
#define STATE_CHECK_PART
#include "state-check.h"
#include "../src/cdrom.c"

size_t stateCheckCdrom(struct Psx* p, const char* field) {
	stateCheckField = !strcmp(field, "SectorPipe_Pos") ? (const void*) &SectorPipe_Pos :
	                  !strcmp(field, "PendingCommand") ? (const void*) &PendingCommand : NULL;
	return stateCheckFind(p);
}
