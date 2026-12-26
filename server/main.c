#include <stdio.h>
#include <string.h>

#ifndef N2T_CLI_VERSION
#define N2T_CLI_VERSION "unknown"
#endif

int n2t_server_main(int argc, char **argv);

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("n2t-server " N2T_CLI_VERSION);
        return 0;
    }
    return n2t_server_main(argc, argv);
}
