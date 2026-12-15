#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "parser.h"
#include "datacenter.h"
#include "constants.h"

#include <fcntl.h>
#include <pthread.h>
#include "threads.h"


int main(int argc, char **argv){

    DataCenter dc;

    if (datacenter_init(&dc) != 0) {
        fprintf(stderr, "Failed to initialize Data Center.\n");
        return 1;
    }

    if (argc != 8) {
        fprintf(stderr, "Usage: %s <servers> <ram> <disk> <cpu> <local_cores> <input_dir> <max_threads>\n", argv[0]);
		datacenter_destroy(&dc);
		return 1;
	}

    size_t servers;
    size_t ram;
    size_t disk;
    double cpu;
    size_t local_cores;
    size_t max_threads;
    char *input_dir = argv[6];

    if (parse_size_t_arg(argv[1], &servers) != 0 ||
		parse_size_t_arg(argv[2], &ram) != 0 ||
		parse_size_t_arg(argv[3], &disk) != 0 ||
		parse_double_arg(argv[4], &cpu) != 0 ||
		parse_size_t_arg(argv[5], &local_cores) != 0 ||
        local_cores == 0 ||
        parse_size_t_arg(argv[7], &max_threads) != 0 ||
        max_threads == 0) {
		fprintf(stderr, "Invalid command line arguments.\n");
		datacenter_destroy(&dc);
		return 1;
	}

    if (!path_exists(input_dir)) {
        fprintf(stderr, "Invalid input directory.\n");
        datacenter_destroy(&dc);
        return 1;
    }

    Resources resources = {
    .ram = ram,
    .disk = disk,
    .cpu = cpu
    };

    if (datacenter_configure(&dc, servers, &resources) != 0) {
        fprintf(stderr, "Failed to configure Data Center.\n");
        datacenter_destroy(&dc);
        return 1;
    }

    char **conf_files = NULL;
    int num_files = listFiles(input_dir, ".conf", &conf_files);

    if (num_files < 0) {
        fprintf(stderr, "Failed to list configuration files.\n");
        datacenter_destroy(&dc);
        return 1;
    }

    dc.local_cores = local_cores;
    dc.max_threads = max_threads;

    int result = 0;

	if (num_files > 0) {
		result = threads_pool_start_and_wait(&dc, conf_files, num_files, max_threads);
	}

    for (int i = 0; i < num_files; i++) {
        free(conf_files[i]);
    }
    free(conf_files);

    datacenter_wait_for_running_vms(&dc);
    datacenter_destroy(&dc);

    return result;
}
