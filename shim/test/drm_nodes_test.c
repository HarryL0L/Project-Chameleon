/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The card's node numbers (common/chameleon_drm.h): a call made before the
 * launcher's variables can be read (a library's constructor while the
 * program is still starting) must not fix the numbers for the rest of the
 * program. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../common/chameleon_drm.h"

static int failures;

static void check(int ok, const char *what)
{
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

int main(void)
{
    unsetenv("CHAMELEON_DRM_CARD");
    unsetenv("CHAMELEON_DRM_RENDER");
    check(strcmp(CHAM_DRM_PATH, "/dev/dri/card0") == 0 && CHAM_RENDER_MINOR == 128,
          "before the variables: card0 and renderD128");
    setenv("CHAMELEON_DRM_CARD", "2", 1);
    setenv("CHAMELEON_DRM_RENDER", "130", 1);
    check(strcmp(CHAM_DRM_NAME, "card2") == 0 && strcmp(CHAM_RENDER_PATH, "/dev/dri/renderD130") == 0 &&
              CHAM_DRM_MINOR == 2,
          "once they are there: the launcher's card2 and renderD130");
    setenv("CHAMELEON_DRM_CARD", "5", 1);
    check(CHAM_DRM_MINOR == 2, "read once: the numbers stay for the program's life");
    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures != 0;
}
