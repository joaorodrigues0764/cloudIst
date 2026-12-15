#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>

#include "api.h"
#include "parser.h"
#include "constants.h"
#include "filesystem.h"

static int req_fd = -1;
static int resp_fd = -1;
static char req_path[MAX_PIPE_PATH_LENGTH] = {0};
static char resp_path[MAX_PIPE_PATH_LENGTH] = {0};

static int valid_pipe_path(const char *path) {
    if (path == NULL) {
        return 0;
    }
    size_t len = strlen(path);
    return len > 0 && len < MAX_PIPE_PATH_LENGTH;
}

// Closes open FDs and deletes the created FIFOs. Safe to call multiple times.
static int cleanup_client_pipes(void) {
    int ret = 0;

    if (req_fd != -1) {
        if (close(req_fd) == -1) {
            perror("close request pipe");
            ret = 1;
        }
        req_fd = -1;
    }

    if (resp_fd != -1) {
        if (close(resp_fd) == -1) {
            perror("close response pipe");
            ret = 1;
        }
        resp_fd = -1;
    }

    if (req_path[0] != '\0') {
        if (unlink(req_path) == -1 && errno != ENOENT) {
            perror("unlink request pipe");
            ret = 1;
        }
        req_path[0] = '\0';
    }

    if (resp_path[0] != '\0') {
        if (unlink(resp_path) == -1 && errno != ENOENT) {
            perror("unlink response pipe");
            ret = 1;
        }
        resp_path[0] = '\0';
    }

    return ret;
}

void pretty_print_cloud_specs(size_t num_servers, size_t ram, size_t disk, double cpus) {
    printf("╔══════════════════════════════════════════╗\n");
    printf("║         CloudIST - Connected!            ║\n");
    printf("╠══════════════════════════════════════════╣\n");
    printf("║                                          ║\n");
    printf("║  Servers       : %-24zu║\n", num_servers);
    printf("║  RAM / Server  : %-24zu║\n", ram);
    printf("║  Disk / Server : %-24zu║\n", disk);
    printf("║  CPUs / Server : %-24.2f║\n", cpus);
    printf("║                                          ║\n");
    printf("╚══════════════════════════════════════════╝\n");
    printf("\n");
}

char *convert_vm_state_to_string(VMState state) {
    switch (state) {
        case VM_STATE_RESERVED:   return "RESERVED";
        case VM_STATE_RUNNING:    return "RUNNING";
        case VM_STATE_TERMINATED: return "TERMINATED";
        default:                  return "UNKNOWN";
    }
}

void print_vm(char * vm_id, char * vm_type_id, size_t server_id, char vm_state) {
    printf("VM ID : %s | VM Type: %s | Server ID: %zu | State: %s\n",
                vm_id,
                vm_type_id,
                server_id,
                convert_vm_state_to_string((VMState) vm_state));
}

int cloudIst_connect(char const* req_pipe_path, char const* resp_pipe_path, char const* server_pipe_path, unsigned int client_id) {
    
    (void) req_pipe_path;
    (void) resp_pipe_path;
    (void) server_pipe_path;
    (void) client_id;

    // Validate Paths
    if (!valid_pipe_path(req_pipe_path) || !valid_pipe_path(resp_pipe_path) || !valid_pipe_path(server_pipe_path)) {
        fprintf(stderr, "Invalid pipe path (must have 1 to %d characters)\n", MAX_PIPE_PATH_LENGTH - 1);
        return 1;
    }

    if (strcmp(req_pipe_path, resp_pipe_path) == 0) {
        fprintf(stderr, "Request and response pipes must be different\n");
        return 1;
    }

    // Create the two client FIFOs
    if (mkfifo(req_pipe_path, 0640) == -1) {
        if (errno == EEXIST) {
            fprintf(stderr, "Pipe %s already exists\n", req_pipe_path);
        } else {
            perror("mkfifo request pipe");
        }
        return 1;
    }

    if (mkfifo(resp_pipe_path, 0640) == -1) {
        if (errno == EEXIST) {
            fprintf(stderr, "Pipe %s already exists\n", resp_pipe_path);
        } else {
            perror("mkfifo response pipe");
        }
        unlink(req_pipe_path);
        return 1;
    }

    // Store the paths for cleanup/disconnect (they are valid and can be used)
    strcpy(req_path, req_pipe_path);
    strcpy(resp_path, resp_pipe_path);

    // CONNECT: [op][req 40][resp 40][client_id][pid], no padding
    char msg[1 + 2 * MAX_PIPE_PATH_LENGTH + sizeof(unsigned int) + sizeof(pid_t)];
    memset(msg, 0, sizeof(msg));
    size_t offset = 0;

    msg[offset] = (char) CONNECT;
    offset += 1;
    memcpy(msg + offset, req_pipe_path, strlen(req_pipe_path));
    offset += MAX_PIPE_PATH_LENGTH;
    memcpy(msg + offset, resp_pipe_path, strlen(resp_pipe_path));
    offset += MAX_PIPE_PATH_LENGTH;
    memcpy(msg + offset, &client_id, sizeof(client_id));
    offset += sizeof(client_id);
    pid_t my_pid = getpid();
    memcpy(msg + offset, &my_pid, sizeof(my_pid));
    offset += sizeof(my_pid);

    int reg_fd = open(server_pipe_path, O_WRONLY);
    if (reg_fd == -1) {
        perror("open register pipe");
        cleanup_client_pipes();
        return 1;
    }

    // A single write to be atomic (< PIPE_BUF)
    ssize_t written = write(reg_fd, msg, offset);
    if (close(reg_fd) == -1) {
        perror("close register pipe");
    }

    if (written != (ssize_t) offset) {
        fprintf(stderr, "Failed to send CONNECT request\n");
        cleanup_client_pipes();
        return 1;
    }

    // Same order as the server, to avoid deadlock
    req_fd = open(req_path, O_WRONLY);
    if (req_fd == -1) {
        perror("open request pipe");
        cleanup_client_pipes();
        return 1;
    }

    resp_fd = open(resp_path, O_RDONLY);
    if (resp_fd == -1) {
        perror("open response pipe");
        cleanup_client_pipes();
        return 1;
    }

    // Response: [result][num_servers][ram][disk][cpus]
    char result = 1;
    size_t num_servers = 0, ram = 0, disk = 0;
    double cpus = 0.0;

    if (read_all(resp_fd, &result, sizeof(result)) != 1 ||
        read_all(resp_fd, &num_servers, sizeof(num_servers)) != 1 ||
        read_all(resp_fd, &ram, sizeof(ram)) != 1 ||
        read_all(resp_fd, &disk, sizeof(disk)) != 1 ||
        read_all(resp_fd, &cpus, sizeof(cpus)) != 1) {
        fprintf(stderr, "Failed to read CONNECT response\n");
        cleanup_client_pipes();
        return 1;
    }

    if (result != 0) {
        fprintf(stderr, "Server refused the connection\n");
        cleanup_client_pipes();
        return 1;
    }

    pretty_print_cloud_specs(num_servers, ram, disk, cpus);
    return 0;
}


int cloudIst_disconnect(void){
    int ret = 0;

    // No response from the server: just send the opcode
    if (req_fd != -1) {
        char op = (char) DISCONNECT;
        if (write_all(req_fd, &op, sizeof(op)) != 1) {
            fprintf(stderr, "Failed to send DISCONNECT request\n");
            ret = 1;
        }
    } else {
        ret = 1;
    }

    if (cleanup_client_pipes() != 0) {
        ret = 1;
    }

    return ret;
}

int cloudIst_define(VMType vm_type) {
    if (req_fd == -1 || resp_fd == -1) {
        fprintf(stderr, "Not connected\n");
        return 1;
    }

    // Absolute paths: the server has a different working directory
    char input_folder[MAX_PATH_SIZE] = {0};
    char exec_path[MAX_PATH_SIZE] = {0};
    if (absolute_path(vm_type.input_folder, input_folder, sizeof(input_folder)) != 0) {
        strncpy(input_folder, vm_type.input_folder, sizeof(input_folder) - 1);
    }

    if (absolute_path(vm_type.exec_path, exec_path, sizeof(exec_path)) != 0) {
        strncpy(exec_path, vm_type.exec_path, sizeof(exec_path) - 1);
    }

    // DEFINE: [op][id 40][input 1024][exec 1024][ram][disk][cpu]
    char msg[1 + MAX_STRING_SIZE + 2 * MAX_PATH_SIZE + 2 * sizeof(size_t) + sizeof(double)];
    memset(msg, 0, sizeof(msg));
    size_t offset = 0;

    msg[offset] = (char) DEFINE;
    offset += 1;
    memcpy(msg + offset, vm_type.id, strnlen(vm_type.id, MAX_STRING_SIZE - 1));
    offset += MAX_STRING_SIZE;
    memcpy(msg + offset, input_folder, strlen(input_folder));
    offset += MAX_PATH_SIZE;
    memcpy(msg + offset, exec_path, strlen(exec_path));
    offset += MAX_PATH_SIZE;
    memcpy(msg + offset, &vm_type.required.ram, sizeof(size_t));
    offset += sizeof(size_t);
    memcpy(msg + offset, &vm_type.required.disk, sizeof(size_t));
    offset += sizeof(size_t);
    memcpy(msg + offset, &vm_type.required.cpu, sizeof(double));
    offset += sizeof(double);

    if (write_all(req_fd, msg, offset) != 1) {
        fprintf(stderr, "Failed to send DEFINE request\n");
        return 1;
    }

    char result = 1;
    if (read_all(resp_fd, &result, sizeof(result)) != 1) {
        fprintf(stderr, "Failed to read DEFINE response\n");
        return 1;
    }

    return result != 0;
}

int cloudIst_reserve(Reservation reservation) {
    char op = (char) RESERVE;
    char id[MAX_STRING_SIZE] = {0};
    strncpy(id, reservation.id, MAX_STRING_SIZE - 1);

    // Send the request field by field
    if (write_all(req_fd, &op, sizeof(op)) != 1 ||
        write_all(req_fd, id, sizeof(id)) != 1 ||
        write_all(req_fd, &reservation.items_count, sizeof(size_t)) != 1) {
        
        fprintf(stderr, "Failed to send RESERVE request\n");
        return 1;
    }

    for (size_t i = 0; i < reservation.items_count; i++) {
        char type_id[MAX_STRING_SIZE] = {0};
        strncpy(type_id, reservation.items[i].vm_type_id, MAX_STRING_SIZE - 1);

        if (write_all(req_fd, type_id, sizeof(type_id)) != 1 ||
            write_all(req_fd, &reservation.items[i].amount, sizeof(size_t)) != 1 ||
            write_all(req_fd, &reservation.items[i].server_id, sizeof(size_t)) != 1) {

            fprintf(stderr, "Failed to send RESERVE request\n");
            return 1;
        }
    }

    if (write_all(req_fd, &reservation.timeout_seconds, sizeof(unsigned int)) != 1) {
        fprintf(stderr, "Failed to send RESERVE request\n");
        return 1;
    }

    // The server only answers when the reservation is done (or failed)
    char result = 1;
    if (read_all(resp_fd, &result, sizeof(result)) != 1) {
        fprintf(stderr, "Failed to read RESERVE response\n");
        return 1;
    }

    return result != 0;
}

int cloudIst_run(char *reservation_id) {
    char op = (char) EXE;
    char id[MAX_STRING_SIZE] = {0};
    strncpy(id, reservation_id, MAX_STRING_SIZE - 1);

    if (write_all(req_fd, &op, sizeof(op)) != 1 ||
        write_all(req_fd, id, sizeof(id)) != 1) {
        
        fprintf(stderr, "Failed to send RUN request\n");
        return 1;
    }

    char result = 1;
    if (read_all(resp_fd, &result, sizeof(result)) != 1) {
        fprintf(stderr, "Failed to read RUN response\n");
        return 1;
    }

    return result != 0;
}

int cloudIst_list_vms() {
    if (req_fd == -1 || resp_fd == -1) {
        fprintf(stderr, "Not connected\n");
        return 1;
    }

    char op = (char) LIST;
    if (write_all(req_fd, &op, sizeof(op)) != 1) {
        fprintf(stderr, "Failed to send LIST request\n");
        return 1;
    }

    // Response: [result][num_vms] + num_vms * [vm_id 44][type_id 40][client_id][server_id][state]
    char result = 1;
    size_t num_vms = 0;
    if (read_all(resp_fd, &result, sizeof(result)) != 1 ||
        read_all(resp_fd, &num_vms, sizeof(num_vms)) != 1) {
        fprintf(stderr, "Failed to read LIST response\n");
        return 1;
    }

    for (size_t i = 0; i < num_vms; i++) {
        char vm_id[MAX_VM_ID_STRING];
        char vm_type_id[MAX_STRING_SIZE];
        int client_id;
        size_t server_id;
        char vm_state;

        if (read_all(resp_fd, vm_id, sizeof(vm_id)) != 1 ||
            read_all(resp_fd, vm_type_id, sizeof(vm_type_id)) != 1 ||
            read_all(resp_fd, &client_id, sizeof(client_id)) != 1 ||
            read_all(resp_fd, &server_id, sizeof(server_id)) != 1 ||
            read_all(resp_fd, &vm_state, sizeof(vm_state)) != 1) {
            fprintf(stderr, "Failed to read LIST entry\n");
            return 1;
        }

        // Ensure string termination
        vm_id[sizeof(vm_id) - 1] = '\0';
        vm_type_id[sizeof(vm_type_id) - 1] = '\0';

        if (result == 0)
            print_vm(vm_id, vm_type_id, server_id, vm_state);
    }

    return result != 0;
}


int send_command(ParsedCommand *cmd) {

    switch (cmd->type) {
        case CMD_DEFINE:
            if (cloudIst_define(cmd->data.vmtype)) {
                fprintf(stderr, "Error defining VM type %s\n", cmd->data.vmtype.id);
            } else {
                fprintf(stdout, "Defined VM %s\n", cmd->data.vmtype.id);
            }
            break;

        case CMD_RESERVE:
            if (cloudIst_reserve(cmd->data.reservation)) {
                fprintf(stderr, "Error making reservation %s\n", cmd->data.reservation.id);
            } else {
                fprintf(stdout, "Reserved %s\n", cmd->data.reservation.id);
            }
            break;

        case CMD_EXECUTE:
            if (cloudIst_run(cmd->data.id)) {
                fprintf(stderr, "Failed to execute reservation %s.\n", cmd->data.id);
            } else {
                printf("Running reservation %s\n", cmd->data.id);
            }
            break;

        case CMD_LIST:
            if (cloudIst_list_vms()) {
                fprintf(stderr, "Failed to list VMs.\n");
            }
            break;

        case CMD_WAIT:
            if (cmd->data.delay > 0) {
                printf("Waiting...\n");
                struct timespec delay = {
                    .tv_sec = (time_t)(cmd->data.delay / 1000U),
                    .tv_nsec = (long)(cmd->data.delay % 1000U) * 1000000L
                };
                nanosleep(&delay, NULL);
            }
            break;
            
        case CMD_EMPTY:
            break;

        case CMD_HELP: 
            break;

        case CMD_INVALID:
            return 1;

        case EOC:
            return 1;

    }

    return 0;
}