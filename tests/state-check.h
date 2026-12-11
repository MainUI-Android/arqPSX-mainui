/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// tests/state-check.c's way to a field's place in a state: state-check-cdrom.c, -spu.c and -mdec.c
// each build their part's source with STATE noting where the field asked for is copied, in place
// of the library's copy of that part.
#ifndef STATE_CHECK_H
#define STATE_CHECK_H

#include "psx.h"

extern const void* stateCheckField;
extern size_t stateCheckFound;

static inline void stateCheckNote(const struct SaveState* s, const void* v) {
	if (v == stateCheckField) stateCheckFound = s->pos;
}

#ifdef STATE_CHECK_PART
#undef STATE
#define STATE(s, v) (stateCheckNote((s), &(v)), stateBytes((s), &(v), sizeof(v)))
// (the part's source includes psx.h again, whose psxCodeWrite is past its include guard)
#define psxCodeWrite stateCheckCodeWrite
#endif

// Where stateCheckField is in p's state (SIZE_MAX: not in it)
size_t stateCheckFind(struct Psx* p);

// A field of the CD-ROM's (SectorPipe_Pos, PendingCommand), the SPU's (Voices, Voices[0].DecodeWritePos,
// RvbResPos) or the MDEC's (QMIndex)
size_t stateCheckCdrom(struct Psx* p, const char* field);
size_t stateCheckSpu(struct Psx* p, const char* field);
size_t stateCheckMdec(struct Psx* p, const char* field);

#endif
