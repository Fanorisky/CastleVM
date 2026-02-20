#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "--sleep") == 0) {
        int ms = argc >= 3 ? atoi(argv[2]) : 20;
#ifdef _WIN32
        Sleep((DWORD)ms);
#else
        usleep((useconds_t)ms * 1000);
#endif
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "--fail") == 0) return 1;
    if (argc >= 2) fputs(argv[1], stdout);
    return 0;
}
