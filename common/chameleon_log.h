// SPDX-License-Identifier: GPL-2.0-or-later
/* CHAMELEON_LOG, for every program of Chameleon's in a session. */
#ifndef CHAMELEON_LOG_H
#define CHAMELEON_LOG_H

#include <stdlib.h>
#include <string.h>

/* CHAMELEON_LOG=0: the lines that only tell what goes on aren't printed; what
 * went wrong or was refused always is. A session being recorded (chameleon
 * --debug-log) keeps them all. */
static inline int cham_quiet(void)
{
    const char *log = getenv("CHAMELEON_LOG");
    return log && strcmp(log, "0") == 0 && !getenv("CHAMELEON_DEBUG_LOG");
}

#endif
