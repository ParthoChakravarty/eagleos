/*
 * EagleOS v0.9.0-9.2 shared library test ($ORIGIN RPATH).
 */
#include <stdio.h>

static int demo_ctor_ran = 0;

__attribute__((constructor))
static void demo_init(void)
{
    demo_ctor_ran = 1;
}

int eagle_demo_compute(int a, int b)
{
    return (a * 10) + b + (demo_ctor_ran ? 2 : 0);
}

const char *eagle_demo_banner(void)
{
    return demo_ctor_ran ? "libdemo.so ($ORIGIN RPATH + .init_array OK)"
                         : "libdemo.so (ctor missing!)";
}
