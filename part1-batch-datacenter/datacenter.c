#include "datacenter.h"
#include "datacenter_utils.h"

#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <limits.h>


int datacenter_init(DataCenter *dc) {
  dc->local_cores = 0;
  dc->max_threads = 1;
  dc->servers = NULL;
  dc->num_servers = 0;
  dc->num_vm_types = 0;
  dc->num_reservations = 0;
  dc->configured = 0;
  dc->max_threads = 1;

  if (pthread_rwlock_init(&dc->vm_types_lock, NULL) != 0) {
    fprintf(stderr, "Failed to initialize VM types lock.\n");
    return 1;
  }

  if (pthread_mutex_init(&dc->reservations_lock, NULL) != 0) {
    fprintf(stderr, "Failed to initialize reservations lock.\n");
    pthread_rwlock_destroy(&dc->vm_types_lock);
    return 1;
  }

  if (pthread_mutex_init(&dc->reaper_lock, NULL) != 0) {
    fprintf(stderr, "Failed to initialize reaper lock.\n");
    pthread_mutex_destroy(&dc->reservations_lock);
    pthread_rwlock_destroy(&dc->vm_types_lock);
    return 1;
  }

  return 0;
}

void datacenter_destroy(DataCenter *dc) {
  for (size_t i = 0; i < dc->num_servers; i++) {
    Server *server = &dc->servers[i];

    for (size_t j = 0; j < server->num_hosted_vms; j++) {
      free(server->hosted_vms[j]);
    }

    pthread_mutex_destroy(&server->lock);
  }

  free(dc->servers);

  pthread_mutex_destroy(&dc->reaper_lock);
  pthread_mutex_destroy(&dc->reservations_lock);
  pthread_rwlock_destroy(&dc->vm_types_lock);
}

int datacenter_configure(DataCenter *dc, size_t num_servers, Resources *resources){
  if(dc->configured){
    fprintf(stderr, "Data Center is already configured!\n");
    return 1;
  }

  if (num_servers == 0 || resources->ram == 0 || resources->disk == 0 || resources->cpu <= 0.0) {
    fprintf(stderr, "Invalid configuration values.\n");
    return 1;
  }

  dc->servers = malloc(num_servers * sizeof(Server));

  if (dc->servers == NULL) {
    fprintf(stderr, "Failed to allocate memory for servers.\n");
    return 1;
  }

  for (size_t i = 0; i < num_servers; i++) {
    Server *server = &dc->servers[i];

    server->id = i + 1;
    server->total = *resources;
    server->available = *resources;
    server->num_hosted_vms = 0;

    if (pthread_mutex_init(&server->lock, NULL) != 0) {
        fprintf(stderr, "Failed to initialize server lock.\n");

        for (size_t j = 0; j < i; j++) {
          pthread_mutex_destroy(&dc->servers[j].lock);
        }

        free(dc->servers);
        dc->servers = NULL;
        return 1;
    }
  }

  dc->num_servers = num_servers;
  dc->configured = 1;

  return 0;
}

int datacenter_define_VM(DataCenter *dc, VMType *type){
  if (!dc->configured) {
    fprintf(stderr, "Data Center needs to be configured!\n");
    return 1;
  }

  char abs_exec_path[PATH_MAX];

  if (absolute_path(type->exec_path, abs_exec_path, sizeof(abs_exec_path)) != 0 ||
      strlen(abs_exec_path) >= sizeof(type->exec_path)) {
      fprintf(stderr, "Invalid executable path.\n");
      return 1;
  }

  strcpy(type->exec_path, abs_exec_path);

  if (!path_exists(type->input_folder)) {
    fprintf(stderr, "Invalid input folder.\n");
    return 1;
  }

  // Prevents overflow in GB -> bytes conversion.
  rlim_t max_gb = ((rlim_t)-1) >> 30;
  if (type->required.ram > max_gb || type->required.disk > max_gb) {
    fprintf(stderr, "VM resources too large.\n");
    return 1;
  }

  type->ram_bytes  = (rlim_t)type->required.ram  << 30;
  type->disk_bytes = (rlim_t)type->required.disk << 30;

  double total_cpus =
    dc->servers[0].total.cpu * (double)dc->num_servers;

  if (total_cpus <= 0.0) {
    fprintf(stderr, "Invalid total CPU capacity.\n");
    return 1;
  }

  type->cpulimit = 100.0 * type->required.cpu * (double)dc->local_cores / total_cpus;

  pthread_rwlock_wrlock(&dc->vm_types_lock);

  if (VMType_exists(dc, type->id) != NULL) {
    fprintf(stderr, "VM type with id %s already exists.\n", type->id);
    pthread_rwlock_unlock(&dc->vm_types_lock);
    return 1;
  }

  if (dc->num_vm_types >= MAX_VM_TYPES) {
    fprintf(stderr, "Maximum of VM types reached.\n");
    pthread_rwlock_unlock(&dc->vm_types_lock);
    return 1;
  }

  dc->vm_types[dc->num_vm_types] = *type;
  dc->num_vm_types++;

  pthread_rwlock_unlock(&dc->vm_types_lock);

  return 0;
}


int datacenter_reserve(DataCenter *dc, Reservation *reservation) {
    if (!dc->configured) {
        fprintf(stderr, "Data Center needs to be configured!\n");
        return 1;
    }

    /* Check server IDs before locking anything. */
    for (size_t i = 0; i < reservation->items_count; i++) {
      size_t id = reservation->items[i].server_id;

      if (id == 0 || id > dc->num_servers) {
        fprintf(stderr, "Invalid server in reservation.\n");
        return 1;
      }
    }

    /* VM types cannot be changed while reserving. */
    pthread_rwlock_rdlock(&dc->vm_types_lock);

    /* Lock the required servers in increasing ID order. */
    for (size_t i = 0; i < dc->num_servers; i++) {
      for (size_t j = 0; j < reservation->items_count; j++) {
        if (reservation->items[j].server_id == i + 1) {
          pthread_mutex_lock(&dc->servers[i].lock);
          break;
        }
      }
    }

    /* Protect reservation IDs and the reservation table. */
    pthread_mutex_lock(&dc->reservations_lock);


    int result = 1;

    if (reservation_validate(dc, reservation) == 0) {
      if (dc->num_reservations >= MAX_RESERVATIONS) {
        fprintf(stderr, "Max number of reservations reached\n");
      }
      else if (reservation_commit(dc, reservation) == 0) {
        dc->reservations[dc->num_reservations] = *reservation;
        dc->num_reservations++;
        result = 0;
      } else {
        result = 2; /* Internal allocation failure. */
      }
    }

    pthread_mutex_unlock(&dc->reservations_lock);

    /* Unlock the servers in reverse order. */
    for (size_t i = dc->num_servers; i > 0; i--) {
      for (size_t j = 0; j < reservation->items_count; j++) {
        if (reservation->items[j].server_id == i) {
            pthread_mutex_unlock(&dc->servers[i - 1].lock);
            break;
        }
      }
    }

    pthread_rwlock_unlock(&dc->vm_types_lock);

    return result;
}

/*
 * Reaps all child processes that have already terminated.
 * WNOHANG ensures that this function does not block.
 */

void datacenter_reap_finished_vms(DataCenter *dc) {
  pthread_mutex_lock(&dc->reaper_lock);

  for (;;) {
    int status;
    pid_t pid = waitpid(-1, &status, WNOHANG);

    if (pid > 0) {
      /* Lock all servers before changing VM resources. */
      for (size_t i = 0; i < dc->num_servers; i++) {
        pthread_mutex_lock(&dc->servers[i].lock);
      }

      pthread_mutex_lock(&dc->reservations_lock);

      handle_finished_vm(dc, pid, status);

      pthread_mutex_unlock(&dc->reservations_lock);

      for (size_t i = dc->num_servers; i > 0; i--) {
        pthread_mutex_unlock(&dc->servers[i - 1].lock);
      }
    }
    else if (pid == 0 || errno == ECHILD) {
      break;
    }
    else if (errno != EINTR) {
      perror("waitpid");
      break;
    }
  }

  pthread_mutex_unlock(&dc->reaper_lock);
}

/*
 * Waits for running VM processes before the main program exits.
 */
void datacenter_wait_for_running_vms(DataCenter *dc) {
  int status;

  /* Called only after all workers have finished. */
  for (;;) {
    pid_t pid = waitpid(-1, &status, 0);

    if (pid > 0) {
      for (size_t i = 0; i < dc->num_servers; i++) {
        pthread_mutex_lock(&dc->servers[i].lock);
      }

      pthread_mutex_lock(&dc->reservations_lock);

      handle_finished_vm(dc, pid, status);

      pthread_mutex_unlock(&dc->reservations_lock);

      for (size_t i = dc->num_servers; i > 0; i--) {
        pthread_mutex_unlock(&dc->servers[i - 1].lock);
      }
    }
    else if (pid == -1 && errno == EINTR) {
      continue;
    }
    else if (pid == -1 && errno == ECHILD) {
      break;
    }
    else {
      perror("waitpid");
      break;
    }
  }
}

/*
 * Creates a directory if it does not already exist.
 */
static int ensure_directory_exists(const char *path) {
    if (mkdir(path, 0755) == 0) {
      return 0;
    }

    int saved_errno = errno;

    if (saved_errno == EEXIST && path_exists(path)) {
      return 0;
    }

    fprintf(stderr, "Cannot create directory '%s': %s\n", path, strerror(saved_errno));

    return 1;
}

/*
 * Creates the directory structure required by one VM.
 */
static int prepare_vm_directory(
    const Reservation *reservation,
    const VM *vm,
    char *destination,
    size_t destination_size
) {
    if (ensure_directory_exists(CLOUDIST_TMP_BASE) != 0) {
        return 1;
    }

    char reservation_dir[MAX_PATH_SIZE];

    int length = snprintf(
        reservation_dir,
        sizeof(reservation_dir),
        CLOUDIST_TMP_BASE "/%s",
        reservation->id
    );

    if (length < 0 || (size_t)length >= sizeof(reservation_dir)) {
        fprintf(stderr, "Reservation directory path is too long.\n");
        return 1;
    }

    if (ensure_directory_exists(reservation_dir) != 0) {
        return 1;
    }

    length = snprintf(
        destination,
        destination_size,
        "%s/%s",
        reservation_dir,
        vm->id
    );

    if (length < 0 || (size_t)length >= destination_size) {
        fprintf(stderr, "VM directory path is too long.\n");
        return 1;
    }

    return ensure_directory_exists(destination);
}

static Reservation *find_reservation(DataCenter *dc, const char *id) {
    for (size_t i = 0; i < dc->num_reservations; i++) {
        if (strcmp(dc->reservations[i].id, id) == 0) {
            return &dc->reservations[i];
        }
    }

    return NULL;
}

int datacenter_execute(DataCenter *dc, const char *reservation_id) {
  if (!dc->configured) {
    fprintf(stderr, "Data Center needs to be configured!\n");
    return 1;
  }

  Reservation copy;

  /* Mark the reservation as starting. */
  pthread_mutex_lock(&dc->reservations_lock);

  Reservation *res = find_reservation(dc, reservation_id);

  if (res == NULL || res->state != RES_STATE_PENDING) {
    pthread_mutex_unlock(&dc->reservations_lock);
    fprintf(stderr, "Reservation not found or not pending.\n");
    return 1;
  }

  res->state = RES_STATE_STARTING;
  copy = *res;

  pthread_mutex_unlock(&dc->reservations_lock);

  /* Prepare files without holding the Data Center locks. */
  int prepared = 1;

  for (size_t i = 0; i < copy.num_vms; i++) {
    VM *vm = copy.vms[i];
    char destination[MAX_PATH_SIZE];

    if (prepare_vm_directory(&copy, vm, destination, sizeof(destination)) != 0) {
      prepared = 0;
      break;
    }

    if (copy_directory_contents(vm->type->input_folder, destination) != 0) {
      fprintf(stderr, "Failed to copy %s to %s.\n", vm->type->input_folder, destination);
      prepared = 0;
      break;
    }
  }

  if (!prepared) {
    pthread_mutex_lock(&dc->reservations_lock);

    res = find_reservation(dc, reservation_id);
    if (res != NULL && res->state == RES_STATE_STARTING) {
      res->state = RES_STATE_PENDING;
    }

    pthread_mutex_unlock(&dc->reservations_lock);
    return 2; /* Filesystem/I/O failure. */
  }

  /* A child can exit immediately. Do not reap it before its PID is registered. */
  pthread_mutex_lock(&dc->reaper_lock);

  /* Fork and prepare children without holding the server/reservation locks.
   * The STARTING reservation owns these VM pointers until startup ends. */
  pid_t pids[MAX_RESERVATION_VMS] = {0};
  int spawn_result = spawn_all_vms(&copy, pids);

  pthread_mutex_lock(&dc->reservations_lock);
  res = find_reservation(dc, reservation_id);

  if (res != NULL && res->state == RES_STATE_STARTING) {
    if (spawn_result == 0) {
      for (size_t i = 0; i < copy.num_vms; i++) {
        copy.vms[i]->pid = pids[i];
        copy.vms[i]->state = VM_STATE_RUNNING;
      }
      res->state = RES_STATE_RUNNING;
    } else {
      /* spawn_all_vms already stopped/reaped any children it started. */
      res->state = RES_STATE_PENDING;
    }
  }

  pthread_mutex_unlock(&dc->reservations_lock);
  pthread_mutex_unlock(&dc->reaper_lock);

  return spawn_result == 0 ? 0 : 2; /* 2: infrastructure failure. */
}

int datacenter_list(DataCenter *dc) {
  if (!dc->configured) {
    fprintf(stderr, "Data Center needs to be configured!\n");
    return 1;
  }

  pthread_rwlock_rdlock(&dc->vm_types_lock);

  for (size_t i = 0; i < dc->num_servers; i++) {
      pthread_mutex_lock(&dc->servers[i].lock);
  }

  pthread_mutex_lock(&dc->reservations_lock);

  /* Prevent other threads from mixing their output with this listing. */
  flockfile(stdout);

  printf("=================================== DATA CENTER STATUS ===================================\n");
  printf("\n[ PHYSICAL SERVERS ] (%zu total)\n", dc->num_servers);
  printf("------------------------------------------------------------------------------------------\n");

  for (size_t i = 0; i < dc->num_servers; i++) {
    Server *server = &dc->servers[i];

    Resources used = server->total;
    resources_sub(&used, server->available);

    printf(" Server #%zu\n", server->id);
    printf("   ├─ Resources Total     : %6.2f vCPUs | %3zu GB RAM | %3zu GB Disk\n",
            server->total.cpu, server->total.ram, server->total.disk);
    printf("   ├─ Resources Used      : %6.2f vCPUs | %3zu GB RAM | %3zu GB Disk\n",
            used.cpu, used.ram, used.disk);
    printf("   ├─ Resources Available : %6.2f vCPUs | %3zu GB RAM | %3zu GB Disk\n",
            server->available.cpu, server->available.ram, server->available.disk);
    printf("   └─ Hosted VMs (%zu):\n", server->num_hosted_vms);

    if (server->num_hosted_vms == 0) {
      printf("        (None)\n");
    } else {
      for (size_t j = 0; j < server->num_hosted_vms; j++) {
        VM *vm = server->hosted_vms[j];
        const char *prefix = (j == server->num_hosted_vms - 1) ? "└──" : "├──";

        printf("        %s VM ID : %-16s | Type: %-10s | State: %-10s",
                prefix,
                vm->id,
                vm->type ? vm->type->id : "Unknown",
                vm_state_to_string(vm->state));

        if (vm->state == VM_STATE_RUNNING) {
          printf(" | PID: %d", (int)vm->pid);
        }
        printf("\n");
      }
    }
    printf("\n");
  }

  printf("[ DEFINED VM TYPES ] (%zu registered)\n", dc->num_vm_types);
  printf("------------------------------------------------------------------------------------------\n");
  if (dc->num_vm_types == 0) {
    printf(" (None)\n\n");
  } else {
      for (size_t i = 0; i < dc->num_vm_types; i++) {
        VMType vt = dc->vm_types[i];
        printf("  * Type ID: %-12s | Requirements: %.2f vCPU, %zu GB RAM, %zu GB Disk\n",
                vt.id, vt.required.cpu, vt.required.ram, vt.required.disk);
        printf("    ├─ Executable : %s\n", vt.exec_path);
        printf("    └─ Input Dir  : %s\n\n", vt.input_folder);
      }
      printf("\n");
  }

  printf("[ RESERVATIONS ] (%zu total)\n", dc->num_reservations);
  printf("------------------------------------------------------------------------------------------\n");
  if (dc->num_reservations == 0) {
    printf(" (None)\n\n");
  } else {
    for (size_t i = 0; i < dc->num_reservations; i++) {
      Reservation res = dc->reservations[i];
      printf("  * Reservation ID: %-12s | State: %-8s | Total VMs: %zu\n",
              res.id, res_state_to_string(res.state), res.num_vms);

      printf("    ├─ Requested Pairs:\n");
      for (size_t k = 0; k < res.items_count; k++) {
        printf("    │    • %-12s : %zu unit(s)\n", res.items[k].vm_type_id, res.items[k].amount);
      }

      printf("    └─ Allocated VMs:\n");
      if (res.num_vms == 0) {
        printf("         (None)\n");
      } else {
          for (size_t k = 0; k < res.num_vms; k++) {
            VM *vm = res.vms[k];
            const char *prefix = (k == res.num_vms - 1) ? "└──" : "├──";
            printf("         %s ID: %-15s | Host Server: #%zu\n",
                    prefix,
                    vm->id,
                    vm->server->id);
          }
      }
      printf("\n");
    }
  }

  printf("================================================================--------------------------\n\n");

  funlockfile(stdout);

  pthread_mutex_unlock(&dc->reservations_lock);

  for (size_t i = dc->num_servers; i > 0; i--) {
    pthread_mutex_unlock(&dc->servers[i - 1].lock);
  }

  pthread_rwlock_unlock(&dc->vm_types_lock);

  return 0;
}

void datacenter_wait(unsigned int delay_ms){
  struct timespec delay = (struct timespec){delay_ms / 1000, (delay_ms % 1000) * 1000000};
  nanosleep(&delay, NULL);
}