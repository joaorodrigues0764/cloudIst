#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "parser.h"
#include "datacenter.h"
#include "sessions.h"
#include "../common/constants.h"
#include "../common/filesystem.h"

int main(int argc, char **argv){
    if (argc != 8) {
        fprintf(stderr, "Usage: %s <servers> <ram> <disk> <cpus> <num_cores> <max_clients> <register_fifo>\n", argv[0]);
        return 1;
    }

    size_t servers;
    size_t ram;
    size_t disk;
    double cpu;
    size_t num_cores;
    size_t max_clients;
    char *register_fifo = argv[7];

    if (parse_size_t_arg(argv[1], &servers) != 0 ||
            parse_size_t_arg(argv[2], &ram) != 0 ||
            parse_size_t_arg(argv[3], &disk) != 0 ||
            parse_double_arg(argv[4], &cpu) != 0 ||
            parse_size_t_arg(argv[5], &num_cores) != 0 ||
            parse_size_t_arg(argv[6], &max_clients) != 0 ||
            num_cores == 0 || max_clients == 0) {
        fprintf(stderr, "Invalid command line arguments.\n");
        return 1;
    }

    if (strlen(register_fifo) == 0 || strlen(register_fifo) >= MAX_PIPE_PATH_LENGTH) {
        fprintf(stderr, "Invalid register FIFO name.\n");
        return 1;
    }

    DataCenter dc;
    if (datacenter_init(&dc)) {
        return 1;
    }

    int result = 1;

    Resources resources = {
        .ram = ram,
        .disk = disk,
        .cpu = cpu
    };

    if (datacenter_configure(&dc, servers, &resources, num_cores) != 0) {
        fprintf(stderr, "Failed to configure Data Center.\n");
        goto cleanup;
    }

    // Only returns if something went wrong
    if (sessions_run(&dc, register_fifo, max_clients) == 0) {
        result = 0;
    }

cleanup:
    // Stop the waiter and release Data Center resources on every exit path.
    datacenter_destroy(&dc);
    return result;
}
