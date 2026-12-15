#define _GNU_SOURCE
#include "datacenter_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>

VMType *VMType_exists(DataCenter *dc, const char* type_id){
	for(size_t i = 0; i < dc->num_vm_types; i++){
		if(strncmp(type_id, dc->vm_types[i].id, MAX_STRING_SIZE) == 0){
			return &dc->vm_types[i];
		}
	}
	return NULL;
}

/**
 * Checks if a reservation with the given id already exists in the Data Center.
 *
 * @param dc Pointer to Data Center.
 * @param reservation_id Id of the reservation being checked.
 *
 * @return 1 if the reservation exists.
 * @return 0 if the reservation does not exist.
 */
static int reservation_exists(DataCenter *dc, const char* reservation_id){
	for(size_t i = 0; i < dc->num_reservations; i++){
		if(strncmp(reservation_id, dc->reservations[i].id, MAX_STRING_SIZE) == 0){
			return 1;
		}
	}
	return 0;
}

int reservation_validate(DataCenter *dc, Reservation *reservation) {
	if(reservation_exists(dc, reservation->id)){
		fprintf(stderr, "Reservation with id %s already exists.\n", reservation->id);
		return 1;
	}

    Resources available[dc->num_servers];
    size_t hosted_count[dc->num_servers];
    size_t vms_count = 0;

    /* Copy resources only from the servers used by this reservation. */
    for (size_t i = 0; i < reservation->items_count; i++) {
        size_t id = reservation->items[i].server_id;

        if (id == 0 || id > dc->num_servers) {
            fprintf(stderr, "Invalid server in reservation.\n");
            return 1;
        }

        available[id - 1] = dc->servers[id - 1].available;
        hosted_count[id - 1] = dc->servers[id - 1].num_hosted_vms;
    }

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];

		if (item->amount == 0) {
			fprintf(stderr, "Reservation item must request at least one VM.\n");
			return 1;
		}

		VMType *vm_type = VMType_exists(dc, item->vm_type_id);

		if(vm_type == NULL){
			fprintf(stderr, "VM of type %s does not exist\n", item->vm_type_id);
			return 1;
		}

		if (item->server_id == 0 || item->server_id > dc->num_servers) {
			fprintf(stderr, "Invalid server in reservation.\n");
			return 1;
		}

		for (size_t j = 0; j < item->amount; j++) {
			if(vms_count >= MAX_RESERVATION_VMS){
				fprintf(stderr, "Reached max of VMS for a reservation.\n");
				return 1;
			}

			if (hosted_count[item->server_id - 1] >= MAX_HOSTED_VMS) {
        fprintf(stderr, "Server \"%zu\" reached the maximum number of hosted VMs.\n",
                item->server_id);
        return 1;
    	}

			if (!resources_can_fit(available[item->server_id-1], vm_type->required)) {
				fprintf(stderr, "Server \"%zu\" does not have enough resources.\n", item->server_id);
				return 1;
			}

			resources_sub(&available[item->server_id-1], vm_type->required);
			hosted_count[item->server_id-1]++;
			vms_count++; // One VM "reserved"
		}

		// Attach vm_type to item for later use.
		item->vm_type = vm_type;
	}

	return 0;
}

/**
 * Rolls back the changes made by a reservation operation.
 *
 * @param reservation Pointer to the reservation being rolled back.
 * @param initial_vms Number of VMs that existed before the operation.
 */
static void reservation_rollback(Reservation *reservation, size_t initial_vms){
	while (reservation->num_vms > initial_vms) {
		VM *vm = reservation->vms[reservation->num_vms - 1];

		Server *server = vm->server;

		// Restore resources
		resources_add(&server->available, vm->type->required);

		// Remove VM from server hosted list
		server->num_hosted_vms--;

		server->hosted_vms[server->num_hosted_vms] = NULL;

		// Remove VM from reservation
		reservation->num_vms--;

		reservation->vms[reservation->num_vms] = NULL;

		free(vm);
	}
}

int reservation_commit(DataCenter *dc, Reservation *reservation){
	// Keep track of how many vms existed before.
	size_t initial_vms = reservation->num_vms;

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		Server *server = &dc->servers[item->server_id - 1];

		for (size_t j = 0; j < item->amount; j++) {
			VM *new_vm = calloc(1, sizeof(VM));
			if (new_vm == NULL) {
				fprintf(stderr, "Failed to allocate VM.\n");
				reservation_rollback(reservation, initial_vms);
				return 1;
			}

			snprintf(new_vm->id,
				MAX_VM_ID_STRING,
				"%s_%zu",
				reservation->id,
				reservation->num_vms + 1
			);

			new_vm->type = item->vm_type;
			new_vm->server = server;
			new_vm->state = VM_STATE_RESERVED;

			resources_sub(&server->available, item->vm_type->required);

			server->hosted_vms[server->num_hosted_vms++] = new_vm;
			reservation->vms[reservation->num_vms++] = new_vm;
		}
	}

	reservation->state = RES_STATE_PENDING;

	return 0;
}

Reservation *find_pending_reservation(DataCenter *dc, const char *reservation_id) {
	Reservation *res = NULL;

	for (size_t i = 0; i < dc->num_reservations; i++) {
		if (strcmp(dc->reservations[i].id, reservation_id) == 0) {
			res = &dc->reservations[i];
			break;
		}
	}

	if (!res) {
		fprintf(stderr, "Reservation ID %s not found.\n", reservation_id);
		return NULL;
	}

	if (res->state != RES_STATE_PENDING) {
		fprintf(stderr, "Reservation ID %s is not in a pending state.\n", reservation_id);
		return NULL;
	}

	return res;
}

void reservation_destroy(DataCenter *dc, Reservation *reservation) {
	// Free every VM belonging to the reservation.
	for (size_t i = 0; i < reservation->num_vms; i++) {
		VM *vm = reservation->vms[i];
		Server *server = vm->server;

		// Return the VM resources back to the hosting server.
		resources_add(&server->available, vm->type->required);

		// Remove the VM from the server's hosted VM list.
		for (size_t j = 0; j < server->num_hosted_vms; j++) {
			if (server->hosted_vms[j] == vm) {
				// Shift the remaining VMs one position to the left.
				memmove(&server->hosted_vms[j],
								&server->hosted_vms[j + 1],
								(server->num_hosted_vms - j - 1) * sizeof(VM *));

				server->num_hosted_vms--;
				break;
			}
		}

		free(vm);
		reservation->vms[i] = NULL;
	}

	reservation->num_vms = 0;

	// Find the reservation inside the Data Center reservation list.
	size_t idx;
	for (idx = 0; idx < dc->num_reservations; idx++) {
			if (&dc->reservations[idx] == reservation)
				break;
	}

	// Reservation not found (should never happen).
	if (idx == dc->num_reservations)
		return;

	// Remove the reservation by shifting the remaining ones.
	memmove(&dc->reservations[idx],
					&dc->reservations[idx + 1],
					(dc->num_reservations - idx - 1) * sizeof(Reservation));

	dc->num_reservations--;
}

/* Find cpulimit before fork(). In the child we must use execve(), not
 * execlp(), because PATH resolution is not async-signal-safe after fork(). */
static int find_cpulimit(char *result, size_t size) {
    const char *path = getenv("PATH");
    if (path == NULL) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }

    const char *start = path;
    for (;;) {
        const char *end = strchr(start, ':');
        size_t len = end != NULL ? (size_t)(end - start) : strlen(start);
        char candidate[PATH_MAX];
        int written;

        if (len == 0) {
            written = snprintf(candidate, sizeof(candidate), "./cpulimit");
        } else {
            written = snprintf(candidate, sizeof(candidate), "%.*s/cpulimit", (int)len, start);
        }

        if (written > 0 && (size_t)written < sizeof(candidate) &&
            access(candidate, X_OK) == 0 &&
            absolute_path(candidate, result, size) == 0) {
            return 0;
        }

        if (end == NULL) {
            break;
        }
        start = end + 1;
    }

    fprintf(stderr, "Could not find cpulimit in PATH.\n");
    return 1;
}

/* These functions run after fork(). Use only async-signal-safe operations:
 * close/read/chdir/execve/write/_exit. The parent sets rlimits with
 * prlimit() while the child waits on a pipe, before it can exec. */
static void child_error(int error_fd) {
    int saved_errno = errno;
    (void)write(error_fd, &saved_errno, sizeof(saved_errno));
    _exit(127);
}

static void spawn_vm_child(const VM *vm, const char *vm_dir,
                           const char *cpulimit_path, const char *limit_str,
                           int ready_fd, int error_fd) {
    char ready;
    ssize_t received;
    do {
        received = read(ready_fd, &ready, 1);
    } while (received == -1 && errno == EINTR);
    if (received != 1 || ready != 'G') {
        _exit(127);
    }
    (void)close(ready_fd);

    if (chdir(vm_dir) == -1) {
        child_error(error_fd);
    }

    char *const args[] = {
        (char *)"cpulimit",
        (char *)"-q",
        (char *)"-f",
        (char *)"-l",
        (char *)limit_str,
        (char *)"--",
        vm->type->exec_path,
        NULL
    };
    extern char **environ;
    execve(cpulimit_path, args, environ);
    child_error(error_fd);
}

/* Stops a process group and waits for its direct child. The child may have
 * already exited, while the workload launched by cpulimit still exists. */
static void stop_vm_pid(pid_t pid) {
    if (kill(-pid, SIGKILL) == -1 && errno != ESRCH) {
        perror("Failed to stop VM process group");
    }
    if (kill(pid, SIGKILL) == -1 && errno != ESRCH) {
        perror("Failed to stop VM process");
    }
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited == -1 && errno == EINTR);
    if (waited == -1 && errno != ECHILD) {
        perror("Failed to wait for stopped VM");
    }
}

static void stop_started_vms(const pid_t *pids, size_t count) {
    for (size_t i = 0; i < count; i++) {
        stop_vm_pid(pids[i]);
    }
}

/* Two pipes synchronize the parent and child:
 * - ready_pipe holds the child until the parent has applied its rlimits;
 * - error_pipe uses FD_CLOEXEC to confirm whether execve succeeded.
 * None of the shared Data Center mutexes is needed during this operation. */
static int spawn_one_vm(const VM *vm, const char *vm_dir,
                        const char *cpulimit_path, const char *limit_str,
                        pid_t *result_pid) {
    int ready_pipe[2];
    int error_pipe[2];
    if (pipe(ready_pipe) == -1) {
        perror("Failed to create VM startup pipe");
        return 1;
    }
    if (pipe(error_pipe) == -1) {
        perror("Failed to create VM error pipe");
        (void)close(ready_pipe[0]);
        (void)close(ready_pipe[1]);
        return 1;
    }
    if (fcntl(error_pipe[1], F_SETFD, FD_CLOEXEC) == -1) {
        perror("Failed to set close-on-exec");
        (void)close(ready_pipe[0]);
        (void)close(ready_pipe[1]);
        (void)close(error_pipe[0]);
        (void)close(error_pipe[1]);
        return 1;
    }

    pid_t pid = fork();
    if (pid == -1) {
        perror("Failed to fork VM");
        (void)close(ready_pipe[0]);
        (void)close(ready_pipe[1]);
        (void)close(error_pipe[0]);
        (void)close(error_pipe[1]);
        return 1;
    }
    if (pid == 0) {
        (void)close(ready_pipe[1]);
        (void)close(error_pipe[0]);
        spawn_vm_child(vm, vm_dir, cpulimit_path, limit_str,
                       ready_pipe[0], error_pipe[1]);
        _exit(127);
    }

    (void)close(ready_pipe[0]);
    (void)close(error_pipe[1]);

    struct rlimit memory_limit = {vm->type->ram_bytes, vm->type->ram_bytes};
    struct rlimit file_limit = {vm->type->disk_bytes, vm->type->disk_bytes};

    int failed = 0;
    if (setpgid(pid, pid) == -1 && errno != EACCES) {
        perror("Failed to create VM process group");
        failed = 1;
    }
    if (!failed && prlimit(pid, RLIMIT_AS, &memory_limit, NULL) == -1) {
        perror("Failed to set VM memory limit");
        failed = 1;
    }
    if (!failed && prlimit(pid, RLIMIT_FSIZE, &file_limit, NULL) == -1) {
        perror("Failed to set VM disk limit");
        failed = 1;
    }
    if (!failed && write(ready_pipe[1], "G", 1) != 1) {
        perror("Failed to start VM process");
        failed = 1;
    }
    (void)close(ready_pipe[1]);

    if (!failed) {
        int child_errno = 0;
        ssize_t received;
        do {
            received = read(error_pipe[0], &child_errno, sizeof(child_errno));
        } while (received == -1 && errno == EINTR);
        if (received != 0) {
            if (received > 0) {
                fprintf(stderr, "Failed to exec VM %s: %s\n", vm->id,
                        strerror(child_errno));
            } else {
                perror("Failed to receive VM startup result");
            }
            failed = 1;
        }
    }
    (void)close(error_pipe[0]);

    if (failed) {
        stop_vm_pid(pid);
        return 1;
    }

    *result_pid = pid;
    return 0;
}

int spawn_all_vms(const Reservation *res, pid_t *pids) {
    char cpulimit_path[PATH_MAX];
    if (find_cpulimit(cpulimit_path, sizeof(cpulimit_path)) != 0) {
        return 1;
    }

    for (size_t i = 0; i < res->num_vms; i++) {
        VM *vm = res->vms[i];
        char vm_dir[MAX_PATH_SIZE];
        int written = snprintf(vm_dir, sizeof(vm_dir),
                               CLOUDIST_TMP_BASE "/%s/%s", res->id, vm->id);
        if (written < 0 || (size_t)written >= sizeof(vm_dir)) {
            fprintf(stderr, "VM directory path is too long.\n");
            stop_started_vms(pids, i);
            return 1;
        }

        double cpu_limit = vm->type->cpulimit;
        if (!isfinite(cpu_limit)) {
            fprintf(stderr, "Invalid VM CPU limit.\n");
            stop_started_vms(pids, i);
            return 1;
        }
        if (cpu_limit < 1.0) {
            cpu_limit = 1.0;
        }

        char limit_str[32];
        written = snprintf(limit_str, sizeof(limit_str), "%.0f", cpu_limit);
        if (written < 0 || (size_t)written >= sizeof(limit_str)) {
            fprintf(stderr, "CPU limit is too large.\n");
            stop_started_vms(pids, i);
            return 1;
        }

        if (spawn_one_vm(vm, vm_dir, cpulimit_path, limit_str, &pids[i]) != 0) {
            stop_started_vms(pids, i);
            return 1;
        }
    }

    return 0;
}

/*
 * Finds the VM associated with a process ID.
 * The corresponding reservation is returned through reservation_out.
 */
static VM *find_vm_by_pid(DataCenter *dc, pid_t pid,Reservation **reservation_out) {
    *reservation_out = NULL;

    for (size_t i = 0; i < dc->num_reservations; i++) {
        Reservation *reservation = &dc->reservations[i];

        for (size_t j = 0; j < reservation->num_vms; j++) {
            VM *vm = reservation->vms[j];

            if (vm->pid == pid && vm->state == VM_STATE_RUNNING) {
                *reservation_out = reservation;
                return vm;
            }
        }
    }

    return NULL;
}

/*
 * Removes a VM from the list of VMs hosted by its server and
 * returns its resources to that server.
 */
static void release_vm_resources(VM *vm) {
    Server *server = vm->server;
    size_t index = server->num_hosted_vms;

    for (size_t i = 0; i < server->num_hosted_vms; i++) {
        if (server->hosted_vms[i] == vm) {
            index = i;
            break;
        }
    }

    if (index == server->num_hosted_vms) {
        fprintf(stderr, "VM %s was not found on its server.\n", vm->id);
        return;
    }

    resources_add(&server->available, vm->type->required);

    if (index + 1 < server->num_hosted_vms) {
        memmove(
            &server->hosted_vms[index],
            &server->hosted_vms[index + 1],
            (server->num_hosted_vms - index - 1) * sizeof(VM *)
        );
    }

    server->num_hosted_vms--;
    server->hosted_vms[server->num_hosted_vms] = NULL;
}

/*
 * Removes a VM from its reservation's VM list.
 */
static void remove_vm_from_reservation(Reservation *reservation, VM *vm) {
    size_t index = reservation->num_vms;

    for (size_t i = 0; i < reservation->num_vms; i++) {
        if (reservation->vms[i] == vm) {
            index = i;
            break;
        }
    }

    if (index == reservation->num_vms) {
        fprintf(stderr, "VM %s was not found in its reservation.\n", vm->id);
        return;
    }

    if (index + 1 < reservation->num_vms) {
        memmove(
            &reservation->vms[index],
            &reservation->vms[index + 1],
            (reservation->num_vms - index - 1) * sizeof(VM *)
        );
    }

    reservation->num_vms--;
    reservation->vms[reservation->num_vms] = NULL;
}

/*
 * Removes a reservation from the Data Center's reservation array.
 * Call this only after all its VMs have been removed.
 */
static void remove_finished_reservation(
    DataCenter *dc,
    Reservation *reservation
) {
    size_t index = dc->num_reservations;

    for (size_t i = 0; i < dc->num_reservations; i++) {
        if (&dc->reservations[i] == reservation) {
            index = i;
            break;
        }
    }

    if (index == dc->num_reservations) {
        return;
    }

    if (index + 1 < dc->num_reservations) {
        memmove(
            &dc->reservations[index],
            &dc->reservations[index + 1],
            (dc->num_reservations - index - 1) * sizeof(Reservation)
        );
    }

    dc->num_reservations--;
    memset(&dc->reservations[dc->num_reservations], 0, sizeof(Reservation));
}

/*
 * Updates the Data Center after a child process has been reaped.
 */
void handle_finished_vm(DataCenter *dc, pid_t pid, int status) {
    Reservation *reservation = NULL;
    VM *vm = find_vm_by_pid(dc, pid, &reservation);

    if (vm == NULL) {
        fprintf(stderr, "Finished process with unknown VM PID %ld.\n", (long)pid);
        return;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        fprintf(stderr, "VM %s exited with status %d.\n", vm->id, WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        fprintf(stderr, "VM %s was terminated by signal %d.\n", vm->id, WTERMSIG(status));
    }

    vm->state = VM_STATE_TERMINATED;

    release_vm_resources(vm);
    remove_vm_from_reservation(reservation, vm);
    free(vm);

    if (reservation->num_vms == 0) {
        remove_finished_reservation(dc, reservation);
    }
}


void wait_for_all_vms(DataCenter *dc,Reservation *res) {

	pid_t pids[MAX_RESERVATION_VMS];
    size_t count = 0;

    for (size_t i = 0; i < res->num_vms; i++) {
		// TODO: IMPLEMENT WAITING FOR VM
        if (res->vms[i]->state == VM_STATE_RUNNING) {
            pids[count++] = res->vms[i]->pid;
        }
    }

	for (size_t i = 0; i < count; i++) {
        int status;
        pid_t waited;

        do {
            waited = waitpid(pids[i], &status, 0);
        } while (waited == -1 && errno == EINTR);

        if (waited == pids[i]) {
            handle_finished_vm(dc, waited, status);
        }
	}
}

const char *vm_state_to_string(VMState state) {
    switch (state) {
        case VM_STATE_RESERVED:   return "RESERVED";
        case VM_STATE_RUNNING:    return "RUNNING";
        case VM_STATE_TERMINATED: return "TERMINATED";
        default:                  return "UNKNOWN";
    }
}

const char *res_state_to_string(ReservationState state) {
    switch (state) {
			case RES_STATE_PENDING:  return "PENDING";
            case RES_STATE_STARTING: return "STARTING";
			case RES_STATE_RUNNING:  return "RUNNING";
			case RES_STATE_FINISHED: return "FINISHED";
			default:                 return "UNKNOWN";
    }
}
