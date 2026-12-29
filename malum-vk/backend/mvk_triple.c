/* The word 'triple': WindowServer draws up to two pictures ahead of the screen instead of one. It may then take longer
 * than a refresh for a picture without missing every other one; each picture is shown a refresh later.
 *
 * CoreAnimation has a debug option for it. The options' numbers change between builds of macOS, their names do not. */
#include "mvk.h"
#include <dlfcn.h>
#include <os/log.h>

static int option(void) {
    const char *(*name)(unsigned) =
        (const char *(*)(unsigned))dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName");
    for (unsigned i = 0; name && i < 1024; i++) {
        const char *n = name(i);
        if (!n) break;
        if (!strcmp(n, "CA_FORCE_TRIPLE_BUFFERED_LATENCY")) return (int)i;
    }
    return -1;
}
bool mvk_triple_set(bool on) {
    void (*set)(unsigned, bool) = (void (*)(unsigned, bool))dlsym(RTLD_DEFAULT, "CASetDebugOption");
    const int i = option();
    if (!set || i < 0) return false;
    set((unsigned)i, on);
    return true;
}
void mvk_triple_look(void) {
    static bool is; /* presents come one at a time */
    const bool on = mvk_switched("triple");
    if (on == is) return;
    is = on;
    os_log(OS_LOG_DEFAULT, "[malum:vk] three pictures at a time: %{public}s",
           !mvk_triple_set(on) ? "CoreAnimation has no such option" : on ? "on" : "off");
}
