/* The PlayStation 2 core: a placeholder. PS2 hardware is not implemented yet
 * (see docs/ps2-plan.md); a PS2 game stops with a clear message. This file
 * and the rest of runtime/ps2/ include host.h only, never psx.h. */
#include "host.h"

static int ps2_boot(const char *disc_path) {
    (void)disc_path;
    host_fatal("PlayStation 2 games are not supported yet.");
    return 0;
}

const Core ps2_core = {
    "PlayStation 2", 294912000u,
    NULL, NULL, NULL, ps2_boot, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL,
};
