/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
// The MDEC's source, for tests/state-check.c (see state-check.h)
#define STATE_CHECK_PART
#include "state-check.h"
#include "../src/mdec.c"

size_t stateCheckMdec(struct Psx* p, const char* field) {
	stateCheckField = !strcmp(field, "QMIndex") ? (const void*) &QMIndex : NULL;
	return stateCheckFind(p);
}
