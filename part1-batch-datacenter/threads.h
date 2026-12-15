#ifndef THREADS_H
#define THREADS_H

#include <pthread.h>
#include <stddef.h>
#include "datacenter.h"


typedef struct {
    DataCenter *dc;         // Pointer to the DataCenter
    char **files;           // Array with paths to .conf files
    int num_files;          // Total number of files
    int current_index;      // Current file index to be retrieved by a thread
    pthread_mutex_t lock;   // Mutex protecting the queue and fatal_error
    int fatal_error;         // Only infrastructure errors; invalid commands are recoverable.
} WorkQueue;


/**
 * Initializes the Work Queue (WorkQueue). Returns 0 on success.
 */
int work_queue_init(WorkQueue *queue, DataCenter *dc, char **files, int num_files);

/**
 * Destroys the Work Queue and releases its locks.
 */
void work_queue_destroy(WorkQueue *queue);

/**
 * Function executed by each Worker Thread to process .conf files in parallel.
 *
 * @param arg_queue Pointer to the WorkQueue structure.
 * @return NULL upon thread completion.
 */
void *thread_for_each_file(void *arg_queue);

/**
 * Creates and launches the Worker Thread Pool, waiting for all threads to finish processing.
 *
 * @param dc Pointer to the DataCenter.
 * @param conf_files Array with the paths of the .conf files.
 * @param num_files Total number of files.
 * @param max_threads Maximum number of worker threads to create.
 * @return 0 on success, 1 on error.
 */
int threads_pool_start_and_wait(DataCenter *dc, char **conf_files, int num_files, size_t max_threads);

#endif