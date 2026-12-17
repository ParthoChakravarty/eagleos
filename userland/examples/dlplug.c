/*
 * EagleOS v0.22.0 Runtime Shared Plugin (/mnt/lib/libdlplug.so)
 * Loaded dynamically at runtime by /mnt/bin/dltest via dlopen() / dlsym().
 */
#include <stdint.h>

static int g_plugin_ctor_count = 0;

__attribute__((constructor))
static void dlplug_ctor(void)
{
    g_plugin_ctor_count++;
}

int dlplug_add(int a, int b)
{
    return a + b + (g_plugin_ctor_count == 1 ? 100 : -999);
}

int dlplug_ctor_count(void)
{
    return g_plugin_ctor_count;
}

const char *dlplug_version(void)
{
    return "EagleOS libdlplug.so v0.22.0";
}
