#ifndef DATACENTER__H
#define DATACENTER__H

#include <stdio.h>
#include <sys/types.h>
#include <pthread.h>

#include "resources.h"
#include "../common/constants.h"
#include "../common/filesystem.h"
#include "../common/common.h"
#include "../common/protocol.h"


typedef struct DataCenter {
    Server *servers;                 // List of Servers.
    size_t num_servers;              // Number of Servers.

    pthread_mutex_t lock;     // Protects shared DataCenter state, including running.

    VMType vm_types[MAX_VM_TYPES];
    size_t num_vm_types;

    Reservation reservations[MAX_RESERVATIONS];
    size_t num_reservations;

    int running;                 
    pthread_t waiter_tid;
    pthread_cond_t waiter_cond;
    int waiter_check_requested;
    pthread_t monitor_tid;

    size_t local_cores;
} DataCenter;

typedef enum {
    DC_RESERVE_OK = 0,
    DC_RESERVE_ERROR = 1,
    DC_RESERVE_RETRY = 2
} DCReserveResult;

/**
 * Thread-safe printf: prints to stdout while holding the print lock
 * and flushes stdout before returning.
 *
 * Must not be called by a child process after fork().
 *
 * @param format printf-style format string.
 */
void datacenter_printf(const char *format, ...)
    __attribute__((format(printf, 1, 2)));

/**
 * Initializes a Data Center.
 *
 * @param dc DataCenter being initialized.
 * 
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_init(DataCenter *dc);

/**
 * Stops the VM waiter, waits for running VMs to finish, and frees the
 * Data Center's allocated resources.
 *
 * @param dc Successfully initialized Data Center being destroyed.
 */
void datacenter_destroy(DataCenter *dc);

/**
 * Configures an initialized Data Center once, without reading .conf files.
 *
 * @param dc Pointer to Datacenter being configured.
 * @param num_servers Number of physical servers to allocate.
 * @param resources_per_server Common resource capacity of each server.
 * @param local_cores Number of local machine cores selected for CloudIST.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_configure(DataCenter *dc, size_t num_servers, const Resources *resources_per_server, size_t local_cores);

/**
 * Defines a VM for the Data Center
 *
 * @param dc Pointer to a Data Center.
 * @param type Pointer to VM type.
 * 
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_define_VM(DataCenter *dc, struct VMType *type);

/**
 * Validates and retries while capacity is unavailable.
 * Client sessions should use datacenter_reserve_for_client for a single attempt.
 *
 * @param dc Pointer to a Data Center.
 * @param reservation Pointer to a Reservation.
 * 
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_reserve(DataCenter *dc, Reservation *reservation);

/**
 * Lists the current state of the Data Center.
 *
 * @param dc Pointer to a Data Center.
 * 
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_list(DataCenter *dc);

/**
 * Executes a pending reservation with owner ID zero.
 *
 * @param dc Pointer to a Data Center.
 * @param reservation_id ID of the reservation to execute.
 * 
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_execute(DataCenter *dc, const char *reservation_id);

/**
 * Executes a delay command.
 * 
 * @param delay_ms Delay in ms.
 */
void datacenter_wait(unsigned int delay_ms);


/**
 * Gets the Data Center specifications.
 *
 * @param dc Pointer to the Data Center.
 * @param num_servers Receives the number of servers.
 * @param resources_per_server Receives the resources of each server.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_get_specs(DataCenter *dc, size_t *num_servers, Resources *resources_per_server);


/**
 * Builds a server-owned reservation from decoded request fields and attempts
 * allocation once. Ignores incoming pointers, counters and execution state.
 * Stores ownership, PID and timeout; never waits for resource availability.
 *
 * @param dc Initialized and configured Data Center.
 * @param request Request containing ID, items and timeout_seconds.
 * @param client_id Trusted session ID; must fit in VM.client_id (int).
 * @param client_pid Positive PID supplied by the session for future notification.
 * @return DC_RESERVE_OK on allocation, DC_RESERVE_ERROR for a permanent error,
 *         DC_RESERVE_RETRY if current capacity is temporarily unavailable.
 */
int datacenter_reserve_for_client(DataCenter *dc, Reservation *request, unsigned int client_id, pid_t client_pid);

/**
 * Launches only the caller's pending reservation, under dc->lock, and records
 * its monotonic start time. Rejects unknown, foreign or already started records.
 * If launch fails before any fork succeeds, the reservation remains pending.
 * A partial launch keeps started VMs running and releases unlaunched VMs;
 * the reservation becomes running and cannot be executed again.
 *
 * @param dc Initialized Data Center.
 * @param reservation_id Null-terminated reservation ID.
 * @param client_id Owner of the reservation to execute.
 * @return 0 if all VMs were launched, 1 on error, including partial launch.
 */
int datacenter_execute_for_client(DataCenter *dc, const char *reservation_id, unsigned int client_id);

/**
 * Copies all allocated VMs under dc->lock, in server and hosted-array order.
 * The caller owns *entries and must free it after use. An empty snapshot
 * returns NULL and count zero. vm_state contains the numeric VMState value.
 * Returns 0 on success, 1 on error; outputs are NULL/zero on error when supplied.
 */
int datacenter_snapshot_vms(DataCenter *dc, VMListEntry **entries, size_t *count);

/**
 * Marks the client's reservations disconnected under dc->lock and cancels
 * pending reservations, releasing their VMs and returning resources.
 * Running reservations and global VM types are preserved. Repeated calls
 * are safe; a null Data Center has no effect.
 *
 * @param dc Initialized Data Center.
 * @param client_id Client whose reservations are being disconnected.
 */
void datacenter_disconnect_client(DataCenter *dc, unsigned int client_id);

#endif // DATACENTER__H
