#ifndef SESSIONS__H
#define SESSIONS__H

#include <stddef.h>

#include "datacenter.h"

/**
 * Creates the register FIFO and the max_clients worker threads, and then
 * runs the host loop: reads CONNECT requests and puts them in the buffer.
 *
 * @param dc Configured Data Center.
 * @param register_fifo_path Path of the register FIFO.
 * @param max_clients Number of worker threads (simultaneous sessions).
 *
 * @return 1 on error (in normal use it never returns).
 */
int sessions_run(DataCenter *dc, const char *register_fifo_path, size_t max_clients);

#endif // SESSIONS__H
