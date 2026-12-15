#include "datacenter.h"
#include "datacenter_utils.h"

#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <unistd.h>

#include "../common/protocol.h"


static pthread_mutex_t print_lock = PTHREAD_MUTEX_INITIALIZER;

void datacenter_printf(const char *format, ...) {
  va_list args;

  pthread_mutex_lock(&print_lock);

  va_start(args, format);
  vprintf(format, args);
  va_end(args);

  fflush(stdout);

  pthread_mutex_unlock(&print_lock);
}

void * datacenter_vm_wait_thread(void *arg) {
  DataCenter *dc = (DataCenter *) arg;
  struct timespec interval = {0, 100000000L};

  while (1) {
    // Keep the child PID valid while RUN can still use it.
    pthread_mutex_lock(&dc->lock);
    if (!dc->running) {
      pthread_mutex_unlock(&dc->lock);
      break;
    }

    int wstatus = 0;
    pid_t term_pid = waitpid(-1, &wstatus, WNOHANG);

    if (term_pid > 0) {
        vm_destroy(dc, term_pid);
        pthread_mutex_unlock(&dc->lock);
        continue;
    }
    if (term_pid == -1 && errno == EINTR) {
        pthread_mutex_unlock(&dc->lock);
        continue;
    }

    if (term_pid == 0 || (term_pid == -1 && errno == ECHILD)) {
        cleanup_finished_vms(dc);
        if (dc->waiter_check_requested) {
            dc->waiter_check_requested = 0;
            pthread_cond_signal(&dc->waiter_cond);
        }
        pthread_mutex_unlock(&dc->lock);
        nanosleep(&interval, NULL);
    } else {
        int wait_error = errno;
        pthread_mutex_unlock(&dc->lock);
        errno = wait_error;
        perror("Failed to wait for VM");
        sleep(1);
    }
  }

  // Go backwards through the reservations to wait for all VMs to finish, since
  // removing reservations from the front of the list will shift the remaining reservations down.
  size_t i = dc->num_reservations;
  while (i > 0) {
    i--;
    wait_for_all_vms(dc, &dc->reservations[i]);
  }

  pthread_mutex_lock(&dc->lock);
  cleanup_finished_vms(dc);
  pthread_mutex_unlock(&dc->lock);

  return NULL;
}

static void *datacenter_timeout_thread(void *arg) {
  DataCenter *dc = arg;
  struct timespec interval = {0, 100000000L};

  while (1) {
    pthread_mutex_lock(&dc->lock);
    if (!dc->running) {
      pthread_mutex_unlock(&dc->lock);
      return NULL;
    }

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
      int waiter_checked = 0;
      size_t i = 0;
      while (i < dc->num_reservations) {
        Reservation *res = &dc->reservations[i];
        i++;

        int notify_client = (res->timeout_stage == 3);
        if (res->timeout_stage == 2) {
          notify_client = 1;
          for (size_t j = 0; j < res->num_vms; j++) {
            if (res->vms[j] != NULL) {
              notify_client = 0;
              break;
            }
          }
        }

        if (!notify_client) {
          struct timespec deadline;
          int signal_to_send;

          if (res->timeout_stage == 1) {
            deadline = res->start_time;
            deadline.tv_sec += (time_t)res->timeout_seconds;
            signal_to_send = SIGTERM;
          }
          else if (res->timeout_stage == 2) {
            deadline = res->term_sent_at;
            deadline.tv_sec += 2;
            signal_to_send = SIGKILL;
          }
          else {
            continue;
          }

          if (now.tv_sec < deadline.tv_sec ||
              (now.tv_sec == deadline.tv_sec && now.tv_nsec < deadline.tv_nsec)) {
            continue;
          }

          if (!waiter_checked) {
            dc->waiter_check_requested = 1;
            while (dc->running && dc->waiter_check_requested) {
              pthread_cond_wait(&dc->waiter_cond, &dc->lock);
            }
            if (!dc->running) {
              break;
            }

            // The waiter may have removed reservations while the lock was released.
            waiter_checked = 1;
            i = 0;
            continue;
          }

          int signal_sent = 0;
          for (size_t j = 0; j < res->num_vms; j++) {
            VM *vm = res->vms[j];

            if (vm == NULL || vm->pgid <= 1) {
              continue;
            }

            if (kill(-vm->pgid, signal_to_send) == 0) {
              signal_sent = 1;
            }
            else if (errno != ESRCH) {
              perror("Failed to send signal");
            }
          }

          if (signal_sent) {
            if (signal_to_send == SIGKILL) {
              res->timeout_stage = 3;
              notify_client = 1;
            }
            else if (clock_gettime(CLOCK_MONOTONIC, &res->term_sent_at) == 0) {
              res->timeout_stage = 2;
            }
          }
        }

        if (notify_client && !res->timeout_notification_resolved) {
          if (res->owner_connected && res->owner_pid > 0) {
            if (kill(res->owner_pid, SIGUSR1) == 0) {
              res->timeout_notification_sent = 1;
            } else {
              perror("Failed to send SIGUSR1");
            }
          }
          res->timeout_notification_resolved = 1;
        }
      }
    }
    pthread_mutex_unlock(&dc->lock);
    nanosleep(&interval, NULL);
  }
}

int datacenter_init(DataCenter *dc) {
  if (dc == NULL)
    return 1;

  dc->local_cores = 0;
  dc->servers = NULL;
  dc->num_servers = 0;
  dc->num_vm_types = 0;
  dc->num_reservations = 0;
  dc->waiter_check_requested = 0;

  int init_error = pthread_mutex_init(&dc->lock, NULL);
  if (init_error != 0) {
    fprintf(stderr, "Failed to initialize Data Center mutex: %s\n",
            strerror(init_error));
    return 1;
  }

  init_error = pthread_cond_init(&dc->waiter_cond, NULL);
  if (init_error != 0) {
    fprintf(stderr, "Failed to initialize VM waiting condition: %s\n",
            strerror(init_error));
    pthread_mutex_destroy(&dc->lock);
    return 1;
  }

  dc->running = 1;
  init_error = pthread_create(&dc->waiter_tid, NULL, datacenter_vm_wait_thread, (void*) dc);
  if (init_error != 0) {
    fprintf(stderr, "Failed to create VM waiting thread: %s\n",
            strerror(init_error));
    pthread_cond_destroy(&dc->waiter_cond);
    pthread_mutex_destroy(&dc->lock);
    return 1;
  }

  init_error = pthread_create(&dc->monitor_tid, NULL, datacenter_timeout_thread, dc);

  if (init_error != 0) {
    pthread_mutex_lock(&dc->lock);
    dc->running = 0;
    pthread_mutex_unlock(&dc->lock);

    pthread_join(dc->waiter_tid, NULL);

    fprintf(stderr, "Failed to create monitor thread: %s\n",
            strerror(init_error));
    pthread_cond_destroy(&dc->waiter_cond);
    pthread_mutex_destroy(&dc->lock);
    return 1;
  }

  return 0;
}

void datacenter_destroy(DataCenter *dc) {
  // Set the stop flag under the lock so the waiter sees it consistently.
  pthread_mutex_lock(&dc->lock);
  dc->running = 0;
  pthread_cond_signal(&dc->waiter_cond);
  pthread_mutex_unlock(&dc->lock);

  pthread_join(dc->waiter_tid, NULL);
  pthread_join(dc->monitor_tid, NULL);

  for (size_t i = 0; i < dc->num_servers; i++) {
    for(size_t j = 0; j < dc->servers[i].num_hosted_vms; j++){
      free(dc->servers[i].hosted_vms[j]);
    }
  }
  free(dc->servers);
  pthread_cond_destroy(&dc->waiter_cond);
  pthread_mutex_destroy(&dc->lock);
}

int datacenter_configure(DataCenter *dc, size_t num_servers, const Resources *resources_per_server, size_t local_cores) {
  if (dc == NULL || resources_per_server == NULL || num_servers == 0 ||
      num_servers > SIZE_MAX / sizeof(Server) || local_cores == 0 ||
      resources_per_server->ram == 0 || resources_per_server->disk == 0 ||
      !isfinite(resources_per_server->cpu) || resources_per_server->cpu <= 0.0) {
    fprintf(stderr, "Invalid configuration values.\n");
    return 1;
  }

  pthread_mutex_lock(&dc->lock);
  if (dc->servers != NULL) {
    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  Server *servers = calloc(num_servers, sizeof(*servers));
  if (servers == NULL) {
    pthread_mutex_unlock(&dc->lock);
    fprintf(stderr, "Failed to allocate memory for servers.\n");
    return 1;
  }

  for (size_t i = 0; i < num_servers; i++) {
    servers[i].id = i + 1;
    servers[i].total = *resources_per_server;
    servers[i].available = *resources_per_server;
  }

  dc->servers = servers;
  dc->num_servers = num_servers;
  dc->local_cores = local_cores;
  pthread_mutex_unlock(&dc->lock);
  return 0;
}

int datacenter_get_specs(DataCenter *dc, size_t *num_servers, Resources *resources_per_server){
  if (dc == NULL || num_servers == NULL || resources_per_server == NULL) { //not yet configurated
        return 1;
    }

    if (pthread_mutex_lock(&dc->lock) != 0) {
        return 1;
    }

    int configured = dc->servers != NULL && dc->num_servers > 0;

    if (configured) {
        *num_servers = dc->num_servers;
        *resources_per_server = dc->servers[0].total;
    }

    pthread_mutex_unlock(&dc->lock);

    return configured ? 0 : 1;
}

int datacenter_define_VM(DataCenter *dc, VMType *type){
    if (dc == NULL || type == NULL || type->id[0] == '\0' ||
        memchr(type->id, '\0', sizeof(type->id)) == NULL ||
        memchr(type->exec_path, '\0', sizeof(type->exec_path)) == NULL ||
        memchr(type->input_folder, '\0', sizeof(type->input_folder)) == NULL ||
        type->required.ram == 0 || type->required.disk == 0 ||
        !isfinite(type->required.cpu) || type->required.cpu <= 0.0) {
        return 1;
    }

    if (!file_exists(type->exec_path)) {
        fprintf(stderr, "Invalid executable path %s.\n", type->exec_path);
        return 1;
    }

    if (!path_exists(type->input_folder)) {
        fprintf(stderr, "Invalid input folder %s.\n", type->input_folder);
        return 1;
    }

    pthread_mutex_lock(&dc->lock);
    if(VMType_exists(dc, type->id) != NULL){
        pthread_mutex_unlock(&dc->lock);
        fprintf(stderr, "VM type with id %s already exists.\n", type->id);
        return 1;
    }

    if(dc->num_vm_types >= MAX_VM_TYPES){
        pthread_mutex_unlock(&dc->lock);
        fprintf(stderr, "Maximum of VM types reached.\n");
        return 1;
    }

    dc->vm_types[dc->num_vm_types++] = *type;

    pthread_mutex_unlock(&dc->lock);

    return 0;
}

int datacenter_reserve(DataCenter *dc, Reservation *reservation) {
    if(reservation_validate(dc, reservation)) {
        return 1;
    }

    while(1) {
        switch(reservation_try_apply(dc, reservation)) {
            case DC_RESERVE_OK: // success
                return 0;

            case DC_RESERVE_ERROR: // failure, don't try again
                return 1;

            case DC_RESERVE_RETRY: // temporary lack of resources

                fprintf(stderr, "No enough current capacity. Waiting...\n");
                // Wait for 1 second before trying again 
                //(could be improved with a condition variable to avoid busy waiting)
                sleep(1); 
                continue;

            default:
                return 1;
        }
    }  
}

int datacenter_reserve_for_client(DataCenter *dc, Reservation *request, unsigned int client_id, pid_t client_pid) {

    if (dc == NULL || request == NULL || client_pid <= 0 || client_id > INT_MAX ||
        request->items_count == 0 || request->items_count > MAX_RESERVATIONS_ITEMS ||
        request->id[0] == '\0' || memchr(request->id, '\0', sizeof(request->id)) == NULL) {
      return DC_RESERVE_ERROR;
    }

    Reservation reservation = {0};
    memcpy(reservation.id, request->id, sizeof(reservation.id));
    reservation.items_count = request->items_count;
    reservation.timeout_seconds = request->timeout_seconds;
    reservation.owner_client_id = client_id;
    reservation.owner_pid = client_pid;
    reservation.owner_connected = 1;

    for (size_t i = 0; i < request->items_count; i++) {
        const ReservationItem *item = &request->items[i];

        if (item->vm_type_id[0] == '\0' || memchr(item->vm_type_id, '\0', sizeof(item->vm_type_id)) == NULL) {
            return DC_RESERVE_ERROR;
        }

        memcpy(reservation.items[i].vm_type_id, item->vm_type_id, sizeof(reservation.items[i].vm_type_id));
        reservation.items[i].amount = item->amount;
        reservation.items[i].server_id = item->server_id;
    }

    return reservation_try_apply(dc, &reservation);
}

void datacenter_disconnect_client(DataCenter *dc, unsigned int client_id) {
    if (dc == NULL){
        return;
    }

    pthread_mutex_lock(&dc->lock);

    for (size_t i = 0; i < dc->num_reservations; i++) {
        if (dc->reservations[i].owner_client_id == client_id)
            dc->reservations[i].owner_connected = 0;
    }

    size_t i = 0;
    while (i < dc->num_reservations) {
        Reservation *reservation = &dc->reservations[i];
        if (reservation->owner_client_id != client_id ||
            reservation->state != RES_STATE_PENDING) {
            i++;
            continue;
        }

        for (size_t j = 0; j < reservation->num_vms; j++) {
            release_vm(reservation, j);
        }

        memmove(&dc->reservations[i], &dc->reservations[i + 1], (dc->num_reservations - i - 1) * sizeof(Reservation));
        dc->num_reservations--;
        memset(&dc->reservations[dc->num_reservations], 0, sizeof(Reservation));
        
    }

    pthread_mutex_unlock(&dc->lock);
}

/* Caller holds dc->lock. The reaper cleans up any children we started. */
static void handle_partial_execution(Reservation *res) {
    res->start_time = (struct timespec){0};
    res->timeout_stage = 0;
    if (res->running_vms == 0) {
        return;
    }

    res->state = RES_STATE_RUNNING;
    for (size_t i = 0; i < res->num_vms; i++) {
        VM *vm = res->vms[i];
        if (vm->pid == 0) {
            release_vm(res, i);
            continue;
        }

        if (vm->pgid == 0) {
            if (kill(vm->pid, SIGKILL) == -1 && errno != ESRCH) {
                perror("Failed to stop VM after RUN error");
            }

            // The child may have created its group just before it was stopped.
            if (getpgid(vm->pid) == vm->pid) {
                vm->pgid = vm->pid;
            }
        }
        if (vm->pgid > 1 && kill(-vm->pgid, SIGKILL) == -1 && errno != ESRCH) {
            perror("Failed to stop VM group after RUN error");
        }
    }
}


int datacenter_execute(DataCenter *dc, const char *reservation_id) {
    return datacenter_execute_for_client(dc, reservation_id, 0);
}

int datacenter_execute_for_client(DataCenter *dc, const char *reservation_id, unsigned int client_id) {
    if (dc == NULL || reservation_id == NULL || reservation_id[0] == '\0' ||
        strnlen(reservation_id, MAX_STRING_SIZE) == MAX_STRING_SIZE) {
        return 1;
    }

    pthread_mutex_lock(&dc->lock);
    Reservation *res = find_pending_reservation(dc, client_id, reservation_id);

    if (!res || res->num_vms == 0) {
        pthread_mutex_unlock(&dc->lock);
        return 1;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &res->start_time) != 0) {
        pthread_mutex_unlock(&dc->lock);
        return 1;
    }
    res->timeout_stage = 1;

    res->running_vms = 0;
    if (spawn_all_vms(dc, res) != 0) {
        handle_partial_execution(res);
        pthread_mutex_unlock(&dc->lock);
        return 1;
    }

    res->state = RES_STATE_RUNNING;

    pthread_mutex_unlock(&dc->lock);

    return 0;
}

int datacenter_snapshot_vms(DataCenter *dc, VMListEntry **entries, size_t *count) {
    if (entries != NULL){
      *entries = NULL;
    }
    if (count != NULL){
      *count = 0;
    }
    if (dc == NULL || entries == NULL || count == NULL){
      return 1;
    }

    if (pthread_mutex_lock(&dc->lock) != 0){
      return 1;
    }

    size_t total = 0;
    for (size_t i = 0; i < dc->num_servers; i++) {
        if (dc->servers[i].num_hosted_vms > SIZE_MAX - total) {
            pthread_mutex_unlock(&dc->lock);
            return 1;
        }
        total += dc->servers[i].num_hosted_vms;
    }

    if (total == 0) {
        pthread_mutex_unlock(&dc->lock);
        return 0;
    }

    if (total > SIZE_MAX / sizeof(VMListEntry)) {
        pthread_mutex_unlock(&dc->lock);
        return 1;
    }

    VMListEntry *snapshot = calloc(total, sizeof(*snapshot));
    if (snapshot == NULL) {
        pthread_mutex_unlock(&dc->lock);
        return 1;
    }

    size_t index = 0;
    for (size_t i = 0; i < dc->num_servers; i++) {
        Server *server = &dc->servers[i];
        for (size_t j = 0; j < server->num_hosted_vms; j++) {
            VM *vm = server->hosted_vms[j];
            VMListEntry *entry = &snapshot[index++];

            memcpy(entry->vm_id, vm->id, sizeof(entry->vm_id));
            entry->vm_id[sizeof(entry->vm_id) - 1] = '\0';

            memcpy(entry->vm_type_id, vm->type->id, sizeof(entry->vm_type_id));
            entry->vm_type_id[sizeof(entry->vm_type_id) - 1] = '\0';
            
            entry->client_id = vm->client_id;
            entry->server_id = server->id;
            entry->vm_state = (char)vm->state;
        }
    }

    pthread_mutex_unlock(&dc->lock);
    *entries = snapshot;
    *count = total;
    return 0;
}

int datacenter_list(DataCenter *dc) {
  pthread_mutex_lock(&dc->lock);

  pthread_mutex_lock(&print_lock);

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
  
  fflush(stdout);
  pthread_mutex_unlock(&print_lock);

  pthread_mutex_unlock(&dc->lock);

  return 0;
}

void datacenter_wait(unsigned int delay_ms){
  struct timespec delay = (struct timespec){delay_ms / 1000, (delay_ms % 1000) * 1000000};
  nanosleep(&delay, NULL);
}
