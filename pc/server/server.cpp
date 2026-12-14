// tlserver.exe: TengilLink PC server.
// M0 stub: prints its version and exits.

#include <stdio.h>

#define TL_VERSION "0.0.0-m0"

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("tlserver %s\n", TL_VERSION);
    return 0;
}
