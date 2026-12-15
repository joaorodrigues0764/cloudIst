#include "datacenter_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <pthread.h>
#include <math.h>

/* Caller must hold dc->lock. */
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
 * Caller must hold dc->lock.
 * 
 * @param dc Pointer to Data Center.
 * @param reservation_id Id of the reservation being checked.
 * 
 * @return 1 if the reservation exists.
 * @return 0 if the reservation does not exist.
 */	
static int reservation_exists(DataCenter *dc, const char* reservation_id, unsigned int client_id){
	for(size_t i = 0; i < dc->num_reservations; i++){
		if(dc->reservations[i].owner_client_id == client_id &&
           	strncmp(reservation_id, dc->reservations[i].id, MAX_STRING_SIZE) == 0){
			return 1;
		}
	}
	return 0;
}

/* Caller must hold dc->lock. */
static int reservation_validate_locked(DataCenter *dc, Reservation *reservation) {

	if (dc == NULL || reservation == NULL || reservation->items_count == 0 || reservation->items_count > MAX_RESERVATIONS_ITEMS) {
    	return 1;
	}

	if (dc->servers == NULL || dc->num_servers == 0) {
    	return 1;
	}

	Resources total_resourcers[dc->num_servers];
	size_t count_hosted_vms[dc->num_servers];
	memset(total_resourcers, 0, sizeof(total_resourcers));
	memset(count_hosted_vms, 0, sizeof(count_hosted_vms));

	for(size_t i = 0; i < dc->num_servers; i++) {
		Server *server = &dc->servers[i];
		total_resourcers[i] = server->total;
		count_hosted_vms[i] = 0;
	}

	size_t total_vms = 0;
	for (size_t i = 0; i < reservation->items_count; i++) {
		size_t amount = reservation->items[i].amount;

    	if (amount == 0 || amount > MAX_RESERVATION_VMS - total_vms) {
			fprintf(stderr, "Reservation exceeds VM limit or has zero VMs.\n");
			return 1;
    	}

		total_vms += amount;

		ReservationItem *item = &reservation->items[i];
		VMType *vm_type = VMType_exists(dc, item->vm_type_id);
		

		if(vm_type == NULL){
			fprintf(stderr, "VM of type %s does not exist\n", item->vm_type_id);
			return 1;
		}

		if (item->server_id == 0 || item->server_id > dc->num_servers) {
			fprintf(stderr, "Invalid server in reservation.\n");
			return 1;
		}

		size_t server_idx = item->server_id-1;

		for (size_t j = 0; j < item->amount; j++) {
			if (!resources_can_fit(total_resourcers[server_idx], vm_type->required)) {
				fprintf(stderr, "Server \"%zu\" does not have enough total resources.\n", item->server_id);
				return 1;
			}

			resources_sub(&total_resourcers[server_idx], vm_type->required);

			count_hosted_vms[server_idx]++;
		}

		// Attach vm_type to item for later use.
		item->vm_type = vm_type;
	}

	for(size_t i = 0; i < dc->num_servers; i++) {
		if(count_hosted_vms[i] > MAX_HOSTED_VMS) {
			fprintf(stderr, "Reservation exceeds VM limit\n");
			return 1;
		}
	}

	return 0;
}

int reservation_validate(DataCenter *dc, Reservation *reservation) {
    if (dc == NULL || reservation == NULL)
        return 1;

    pthread_mutex_lock(&dc->lock);
    int result = reservation_validate_locked(dc, reservation);
    pthread_mutex_unlock(&dc->lock);

    return result;
}

/* Caller must hold dc->lock. */
static int reservation_apply(DataCenter *dc, Reservation *reservation){
	VM ** new_vms;
	size_t vm_count = 0;
	for (size_t i = 0; i < reservation->items_count; i++) {
		vm_count += reservation->items[i].amount;
	}

	new_vms = calloc(vm_count, sizeof(VM *));

	if (new_vms == NULL){
    	return 1;
	}

	for (size_t i = 0; i < vm_count; i++) {
		new_vms[i] = calloc(1, sizeof(VM));
		if (new_vms[i] == NULL) { 
			for (size_t j = 0; j < i; j++){
        		free(new_vms[j]);
			}

			free(new_vms);
			fprintf(stderr, "Failed to allocate VM.\n");
			return 1;
		}
	}

	vm_count = 0;

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		Server *server = &dc->servers[item->server_id - 1];

		for (size_t j = 0; j < item->amount; j++) {
			VM *new_vm = new_vms[vm_count++];

			snprintf(new_vm->id,
                MAX_VM_ID_STRING,
                "%.*s_%zu",
                (int)(MAX_VM_ID_STRING - 22), // 22 = "_<index>" + null terminator
                reservation->id,
                reservation->num_vms + 1
            );

			new_vm->type = item->vm_type;
			new_vm->server = server;
			new_vm->state = VM_STATE_RESERVED;
			new_vm->client_id = (int)reservation->owner_client_id;

			resources_sub(&server->available, item->vm_type->required);

			server->hosted_vms[server->num_hosted_vms++] = new_vm;
			reservation->vms[reservation->num_vms++] = new_vm;
		}
	}

	reservation->state = RES_STATE_PENDING;

	free(new_vms);

	return 0;
}

/* Caller must hold dc->lock. */
static int reservation_try_apply_locked(DataCenter *dc, Reservation *reservation) {
	Resources available_resourcers[dc->num_servers];
	size_t saved_num_hosted_vms[dc->num_servers];
	memset(available_resourcers, 0, sizeof(available_resourcers));
	memset(saved_num_hosted_vms, 0, sizeof(saved_num_hosted_vms));

	if (reservation_exists(dc, reservation->id, reservation->owner_client_id)) {
		fprintf(stderr, "Reservation with id %s already exists.\n", reservation->id);
		return DC_RESERVE_ERROR;
	}

	if (dc->num_reservations >= MAX_RESERVATIONS) {
		return DC_RESERVE_RETRY;
	}

	for(size_t i = 0; i < dc->num_servers; i++) {
		Server *server = &dc->servers[i];

		available_resourcers[i] = server->available;
		saved_num_hosted_vms[i] = server->num_hosted_vms;
	}

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		VMType *vm_type = item->vm_type;
		size_t server_idx = item->server_id-1;

		if (item->amount > MAX_HOSTED_VMS - saved_num_hosted_vms[server_idx]){
			return DC_RESERVE_RETRY;
	  	}

		for (size_t j = 0; j < item->amount; j++) {
			if (!resources_can_fit(available_resourcers[server_idx], vm_type->required)) {
				return DC_RESERVE_RETRY;
			}

			resources_sub(&available_resourcers[server_idx], vm_type->required);
			saved_num_hosted_vms[server_idx]++;
		}
	}

    if (reservation_apply(dc, reservation) != 0)
        return DC_RESERVE_ERROR;

    dc->reservations[dc->num_reservations++] = *reservation;
    return DC_RESERVE_OK;
}

int reservation_try_apply(DataCenter *dc, Reservation *reservation){
    if (dc == NULL || reservation == NULL) {
        return DC_RESERVE_ERROR;
    }

	pthread_mutex_lock(&dc->lock);

	int result = reservation_validate_locked(dc, reservation);

	if (result == 0) {
		result = reservation_try_apply_locked(dc, reservation);
	}
	else {
		result = DC_RESERVE_ERROR;
	}

	pthread_mutex_unlock(&dc->lock);
	return result;
}

/* Caller must hold dc->lock. */
Reservation *find_pending_reservation(DataCenter *dc, unsigned int client_id, const char *reservation_id) {
	Reservation *res = NULL;

	for (size_t i = 0; i < dc->num_reservations; i++) {
		if (strcmp(dc->reservations[i].id, reservation_id) == 0 && dc->reservations[i].owner_client_id == client_id) {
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

/* Caller must hold dc->lock. */
void release_vm(Reservation *reservation, size_t vm_index) {
	VM *vm = reservation->vms[vm_index];
	if (vm == NULL)
		return;

	Server *server = vm->server;
	for (size_t i = 0; i < server->num_hosted_vms; i++) {
		if (server->hosted_vms[i] == vm) {
			resources_add(&server->available, vm->type->required);
			memmove(&server->hosted_vms[i], &server->hosted_vms[i + 1],
			        (server->num_hosted_vms - i - 1) * sizeof(VM *));
			server->num_hosted_vms--;
			server->hosted_vms[server->num_hosted_vms] = NULL;
			break;
		}
	}

	reservation->vms[vm_index] = NULL;
	free(vm);
}


/* Caller holds dc->lock. Returns true if the reservation was removed. */
static bool reservation_try_finalize(DataCenter *dc, Reservation *reservation) {
    if (reservation->state == RES_STATE_PENDING ||
        reservation->running_vms != 0) {
        return false;
    }

    if (reservation->timeout_stage >= 2 &&
        !reservation->timeout_notification_resolved) {
        return false;
    }

    for (size_t i = 0; i < reservation->num_vms; i++) {
        if (reservation->vms[i] != NULL) {
            return false;
        }
    }

    reservation_destroy(dc, reservation);
    return true;
}

/* Caller must hold dc->lock. */
void cleanup_finished_vms(DataCenter *dc) {
    size_t i = 0;

    while (i < dc->num_reservations) {
        Reservation *reservation = &dc->reservations[i];

        for (size_t j = 0; j < reservation->num_vms; j++) {
            VM *vm = reservation->vms[j];

            if (vm == NULL || vm->state != VM_STATE_RUNNING || vm->pid != 0) {
                continue;
            }

            // A reaped child with no group is ready to be freed.
            if (vm->pgid > 1 && (kill(-vm->pgid, 0) != -1 || errno != ESRCH)) {
                continue;
            }

            char vm_dir[MAX_PATH_SIZE];
            int written = snprintf(vm_dir, sizeof(vm_dir), "%s/%u/%s/%s",
                                   CLOUDIST_ROOT, reservation->owner_client_id,
                                   reservation->id, vm->id);

            if (written > 0 && (size_t)written < sizeof(vm_dir)) {
                remove_dir_recursive(vm_dir);
            }

            release_vm(reservation, j);
        }

        if (!reservation_try_finalize(dc, reservation)) {
            i++;
        }
    }
}

/* Caller must hold dc->lock. */
void vm_destroy(DataCenter *dc, pid_t term_vm) {

	if (dc == NULL || term_vm <= 0){
		return;
	}

	for(size_t i = 0; i < dc->num_reservations; i++) {
		Reservation *reservation = &dc->reservations[i];

		for(size_t k = 0; k < reservation->num_vms; k++) {
			VM *vm = reservation->vms[k];

			if(vm == NULL || vm->pid != term_vm){
				continue;
			}
			vm->pid = 0;
			reservation->running_vms--;

			return;
		}
	}
}

/* Caller must hold dc->lock. */
void reservation_destroy(DataCenter *dc, Reservation *reservation) {
	if(reservation->running_vms != 0)
		return;

	// Find the reservation inside the Data Center reservation list.
	size_t idx;
	for (idx = 0; idx < dc->num_reservations; idx++) {
			if (&dc->reservations[idx] == reservation)
				break;
	}

	// Reservation not found (should never happen).
	if (idx == dc->num_reservations)
		return;

	char res_dir[MAX_PATH_SIZE];
	int written = snprintf(res_dir, sizeof(res_dir), "%s/%u/%s",
	                       CLOUDIST_ROOT, reservation->owner_client_id, reservation->id);

	if (written > 0 && (size_t)written < sizeof(res_dir))
		rmdir(res_dir);

	// Remove the reservation by shifting the remaining ones.
	memmove(&dc->reservations[idx],
					&dc->reservations[idx + 1],
					(dc->num_reservations - idx - 1) * sizeof(Reservation));

	dc->num_reservations--;
}

// Creates a directory, ignoring the case where it already exists.
static int make_dir(const char *path) {
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "Failed to create directory %s.\n", path);
		return 1;
	}

	return 0;
}

int vm_prepare_directory(unsigned int client_id, const char *reservation_id, VM *vm, char *vm_dir, size_t size) {
	char client_dir[MAX_PATH_SIZE];
	char res_dir[MAX_PATH_SIZE];
	char input_folder[MAX_PATH_SIZE];

	int client_written = snprintf(client_dir, sizeof(client_dir),
                              "%s/%u", CLOUDIST_ROOT, client_id);

	int res_written = snprintf(res_dir, sizeof(res_dir), "%s/%s",
	                            client_dir, reservation_id);

	int vm_written = snprintf(vm_dir, size, "%s/%s",
	                          res_dir, vm->id);

	if (client_written < 0 || (size_t)client_written >= sizeof(client_dir) ||
		    res_written < 0 || (size_t)res_written >= sizeof(res_dir) ||
		    vm_written < 0 || (size_t)vm_written >= size) {
		fprintf(stderr, "VM directory path too long.\n");
		return 1;
	}

	if (absolute_path(vm->type->input_folder, input_folder, MAX_PATH_SIZE) != 0) {
		fprintf(stderr, "Failure to retrieve input folder's absolute path\n");
		return 1;
	}

	// copy_dir_recursive only creates the last component, so the three parents
	// have to exist first.
	if (make_dir(CLOUDIST_ROOT) != 0 || make_dir(client_dir) != 0 || make_dir(res_dir) != 0)
		return 1;

	// Replicates the whole input tree into the VM's own folder.
	if (copy_dir_recursive(input_folder, vm_dir) != 0) {
		fprintf(stderr, "Failed to replicate inputs for VM %s.\n", vm->id);
		remove_dir_recursive(vm_dir);
		return 1;
	}

	return 0;
}

void spawn_vm_child(VM *vm, const char *vm_dir, const char *exec_path) {
	// RAM
	struct rlimit mem_limit;
	rlim_t ram_bytes = (rlim_t)vm->type->required.ram * 1024 * 1024 * 1024;
	mem_limit.rlim_cur = ram_bytes;
	mem_limit.rlim_max = ram_bytes;
	
	if (setrlimit(RLIMIT_AS, &mem_limit) != 0) {
		const char message[] = "Failed to set RAM limit.\n";
		write(STDERR_FILENO, message, sizeof(message) - 1);
		_exit(1);
	}

	if (chdir(vm_dir) != 0) {
		const char message[] = "Failure to change directory to VM folder.\n";
		write(STDERR_FILENO, message, sizeof(message) - 1);
        _exit(1);
    }

	int null_fd = open("/dev/null", O_WRONLY);
	if(null_fd == -1) {
		const char message[] = "Failure to open /dev/null.\n";
		write(STDERR_FILENO, message, sizeof(message) - 1);
		_exit(1);
	}

	close(STDOUT_FILENO);
	if(dup2(null_fd, STDOUT_FILENO) == -1) {
		const char message[] = "Failure to redirect child stdout to /dev/null.\n";
		write(STDERR_FILENO, message, sizeof(message) - 1);
		_exit(1);
	}
	close(null_fd);

	// the VM runs the executable directly, without cpulimit
	execl(exec_path, exec_path, (char *) NULL);
	// failed to exec
	const char message[] = "Failed to execute VM.\n";
	write(STDERR_FILENO, message, sizeof(message) - 1);
	_exit(1);
}

/* Caller must hold dc->lock. */
int spawn_all_vms(DataCenter *dc, Reservation *res) {
	(void) dc; // only used to compute the cpulimit percentage
	for (size_t i = 0; i < res->num_vms; i++) {
		VM *vm = res->vms[i];

		char vm_dir[MAX_PATH_SIZE];

		if (vm_prepare_directory(res->owner_client_id, res->id, vm, vm_dir, sizeof(vm_dir)) != 0) {
				fprintf(stderr, "Failed to prepare directory for VM %s.\n", vm->id);
				return 1;
		}

		char exec_path[MAX_PATH_SIZE];
		if (absolute_path(vm->type->exec_path, exec_path, sizeof(exec_path)) != 0) {
			fprintf(stderr, "Failure to retrieve executable's absolute path\n");
			remove_dir_recursive(vm_dir);
			return 1;
		}

		pid_t pid = fork();
		if (pid < 0) {
				fprintf(stderr, "Failed to fork for VM %s.\n", vm->id);
				remove_dir_recursive(vm_dir);
				return 1;
		} else if (pid == 0) {
				if (setpgid(0, 0) == -1) {
					const char message[] = "Failed to create VM process group.\n";
					write(STDERR_FILENO, message, sizeof(message) - 1);
					_exit(1);
				}
				spawn_vm_child(vm, vm_dir, exec_path); // does not return
		} else {
				vm->pid = pid;
				vm->state = VM_STATE_RUNNING;
				res->running_vms++;

				if (setpgid(pid, pid) != 0 && getpgid(pid) != pid) {
					fprintf(stderr, "Failed to confirm process group for VM %s.\n", vm->id);
					return 1;
				}
				vm->pgid = pid;
		}
	}

	return 0;
}

void wait_for_all_vms(DataCenter *dc, Reservation *reservation) {
	size_t num_vms = reservation->num_vms;
	size_t running_vms = reservation->running_vms;
	for (size_t i = 0; i < num_vms && running_vms > 0; i++) {
		VM *vm = reservation->vms[i];
		if (vm == NULL || vm->state != VM_STATE_RUNNING || vm->pid == 0)
			continue;

		pid_t vm_pid = vm->pid;
		int status;
		pid_t result;
		do {
			result = waitpid(vm_pid, &status, 0);
		} while (result == -1 && errno == EINTR);

		if (result == -1) {
			perror("waitpid failed");
			continue;
		}

		pthread_mutex_lock(&dc->lock);
		vm_destroy(dc, vm_pid);
		pthread_mutex_unlock(&dc->lock);
		running_vms--;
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
			case RES_STATE_RUNNING:  return "RUNNING";
			case RES_STATE_FINISHED: return "FINISHED";
			default:                 return "UNKNOWN";
    }
}
