/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// The SPU's source, for tests/state-check.c (see state-check.h)
#define STATE_CHECK_PART
#include "state-check.h"
#include "../src/spu.c"

size_t stateCheckSpu(struct Psx* p, const char* field) {
	size_t within = 0;
	stateCheckField = NULL;
	if (!strcmp(field, "Voices")) stateCheckField = &Voices;
	if (!strcmp(field, "Voices[0].DecodeWritePos")) {
		stateCheckField = &Voices;
		within = offsetof(SPU_Voice, DecodeWritePos);
	}
	if (!strcmp(field, "RvbResPos")) stateCheckField = &RvbResPos;
	size_t at = stateCheckFind(p);
	return at == SIZE_MAX ? at : at + within;
}
