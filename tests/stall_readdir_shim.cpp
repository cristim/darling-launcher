// SPDX-License-Identifier: GPL-3.0-or-later
// Preloaded by cli_test to stand for a hung filesystem: the first directory read never returns.
// <dirent.h> is not included because large-file builds redirect readdir to readdir64.
#include <unistd.h>

static void *stall() {
    static const char message[] = "stalled\n";
    const auto ignored = ::write(STDERR_FILENO, message, sizeof message - 1); (void)ignored;
    for (;;) ::pause();
}
extern "C" void *readdir(void *) { return stall(); }
extern "C" void *readdir64(void *) { return stall(); }
