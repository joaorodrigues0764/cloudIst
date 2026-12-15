#ifndef DATACENTER_UTILS__H
#define DATACENTER_UTILS__H

#include "datacenter.h"

/**
 * Checks if a VMType with the given id exists.
 * 
 * @param dc Pointer to Data Center.
 * @param type_id Id of VM type being checked.
 * 
 * @return Pointer to VMType if it exists.
 * @return NULL if VMType does not exist.
 */
VMType *VMType_exists(DataCenter *dc, const char* type_id);

/**
 * Validates request limits, VM types, server IDs and total server capacity.
 * Takes dc->lock and resolves each item's vm_type pointer on success.
 * Does not allocate VMs or debit resources; current availability is checked
 * by reservation_try_apply instead.
 *
 * @param dc Initialized Data Center.
 * @param reservation Request whose items are validated and resolved.
 * @return 0 on success, 1 for an invalid or impossible request.
 */
int reservation_validate(DataCenter *dc, Reservation *reservation);

/**
 * Validates and attempts allocation once under a single dc->lock.
 * Resolves item pointers, checks ownership-based duplicates and current
 * capacity, then allocates VMs and stores the reservation on success.
 * Does not wait for resources. The request must have zero internal counters
 * and initialized ownership metadata; use datacenter_reserve_for_client
 * to build it safely from a decoded client request.
 *
 * @return DC_RESERVE_OK, DC_RESERVE_ERROR or DC_RESERVE_RETRY.
 */
int reservation_try_apply(DataCenter *dc, Reservation *reservation);

/**
 * Looks up a reservation by owner and id and checks that it is pending.
 * Caller must hold dc->lock.
 *
 * @param dc Pointer to a Data Center.
 * @param client_id Id of the client owning the reservation.
 * @param reservation_id ID of the reservation to look up.
 *
 * @return Pointer to the Reservation if found and RES_STATE_PENDING.
 * @return NULL if not found or not in RES_STATE_PENDING (error is printed).
 */
Reservation *find_pending_reservation(DataCenter *dc, unsigned int client_id,
                                      const char *reservation_id);

/**
 * Removes the VM from both arrays, returns its resources and frees it.
 * The caller must hold dc->lock and ensure that the VM can be released.
 * An empty slot has no effect.
 *
 * @param reservation Reservation containing the VM.
 * @param vm_index Index within reservation->vms.
 */
void release_vm(Reservation *reservation, size_t vm_index);

/**
 * Releases VMs whose direct child was reaped and whose process group is gone.
 * The caller must hold dc->lock. Reservation records are kept for finalization.
 */
void cleanup_finished_vms(DataCenter *dc);

/**
 * Marks the child as reaped under dc->lock, held by the caller.
 * cleanup_finished_vms releases the VM when its process group is gone.
 *
 * @param dc Initialized Data Center containing the VM.
 * @param term_vm Positive PID returned by waitpid.
 */
void vm_destroy(DataCenter *dc, pid_t term_vm);

/**
 * Removes a reservation record if running_vms is zero and attempts to remove
 * its empty directory. Does not free its VM objects. Compacts reservations[],
 * so pointers into that array may refer to a different record afterwards.
 * Caller must hold dc->lock and release the VM objects/references first.
 *
 * @param dc Data Center containing the reservation.
 * @param reservation Pointer to a record in dc->reservations.
 */
void reservation_destroy(DataCenter *dc, Reservation *reservation);

/**
 * Builds /tmp/CloudIST/<client_id>/<reservation_id>/<vm_id>, creates the
 * client and reservation directories as needed, and recursively copies the
 * VM type's input directory into the VM directory.
 *
 * Runs in the parent, before fork(), so that each VM gets its own private
 * copy of the inputs even when several VMs share the same VM type.
 * The client namespace separates equal reservation IDs from different clients.
 *
 * @param client_id Id of the client owning the reservation.
 * @param reservation_id Id of the reservation owning the VM.
 * @param vm Pointer to the VM whose directory is being prepared.
 * @param vm_dir Buffer that receives the resulting directory path.
 * @param size Size of the vm_dir buffer, in bytes.
 *
 * @return 0 on success.
 * @return 1 on error, including paths that do not fit in the buffers.
 */
int vm_prepare_directory(unsigned int client_id, const char *reservation_id,
                         VM *vm, char *vm_dir, size_t size);

/**
 * Runs only in the child after fork(): applies the RAM address-space limit,
 * changes to vm_dir, redirects stdout to /dev/null and executes the workload
 * directly (without cpulimit). Uses strings prepared in the parent before fork().
 * Never returns: exec replaces the process or _exit(1) terminates it.
 *
 * @param vm VM providing RAM requirements and the ID used in diagnostics.
 * @param vm_dir VM directory prepared in the parent.
 * @param exec_path Absolute workload executable path resolved in the parent.
 */
void spawn_vm_child(VM *vm, const char *vm_dir, const char *exec_path);

/**
 * Forks one child per VM in the reservation, calling spawn_vm_child()
 * in each child and recording the pid/state in the parent.
 * Prepares directories and the workload path before fork().
 * Caller holds dc->lock and initializes running_vms to zero; each successful
 * fork increments it. On failure, already launched VMs remain tracked.
 *
 * @param dc Configured Data Center (no longer used without cpulimit).
 * @param res Pointer to the Reservation whose VMs should be spawned.
 *
 * @return 0 on success.
 * @return 1 on preparation, fork or process group failure.
 */
int spawn_all_vms(DataCenter *dc, Reservation *res);

/**
 * Waits for the reservation's remaining direct children during shutdown.
 * Uses vm_destroy() to record each collected child.
 *
 * @param dc Pointer to the Data Center containing the reservation.
 * @param res Pointer to the Reservation whose VMs should be waited on.
 */
void wait_for_all_vms(DataCenter *dc, Reservation *res);

/**
 * Converts a VM state to a human-readable string. Used by datacenter_list().
 *
 * @param state The VMState to convert.
 *
 * @return Static, human-readable string describing the state.
 */
const char *vm_state_to_string(VMState state);

/**
 * Converts a reservation state to a human-readable string. Used by
 * datacenter_list().
 *
 * @param state The ReservationState to convert.
 *
 * @return Static, human-readable string describing the state.
 */
const char *res_state_to_string(ReservationState state);

#endif // DATACENTER_UTILS__H
