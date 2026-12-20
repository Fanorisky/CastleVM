#include <rook/embed.h>
#include <stdio.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: castle_host FILE.rbc\n");
        return 1;
    }
    CvHost host = {0};
    host.instruction_limit = 1000000;
    int result;
    char error[512];
    if (cv_run_file(argv[1], &host, &result, error, sizeof(error))) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    return result;
}
