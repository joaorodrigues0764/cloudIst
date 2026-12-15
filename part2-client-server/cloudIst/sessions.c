#include "sessions.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../common/protocol.h"

// Information sent by the client in the CONNECT request
typedef struct {
    char req_path[MAX_PIPE_PATH_LENGTH];
    char resp_path[MAX_PIPE_PATH_LENGTH];
    unsigned int client_id;
    pid_t client_pid;
} ConnectRequest;

// Producer-consumer buffer (host thread -> worker threads)
static ConnectRequest *buffer;
static size_t buffer_size;
static size_t count = 0;
static size_t in = 0;
static size_t out = 0;
static pthread_mutex_t buffer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t not_full = PTHREAD_COND_INITIALIZER;

static DataCenter *dc;

static void buffer_insert(ConnectRequest *req) {
    pthread_mutex_lock(&buffer_lock);
    while (count == buffer_size) {
        pthread_cond_wait(&not_full, &buffer_lock);
    }

    buffer[in] = *req;
    in = (in + 1) % buffer_size;
    count++;

    pthread_cond_signal(&not_empty);
    pthread_mutex_unlock(&buffer_lock);
}

static ConnectRequest buffer_remove(void) {
    pthread_mutex_lock(&buffer_lock);
    while (count == 0) {
        pthread_cond_wait(&not_empty, &buffer_lock);
    }

    ConnectRequest req = buffer[out];
    out = (out + 1) % buffer_size;
    count--;

    pthread_cond_signal(&not_full);
    pthread_mutex_unlock(&buffer_lock);
    return req;
}

// Writes the result byte. Returns 0 on success, 1 if the client is gone.
static int send_result(int resp_fd, int ret) {
    char result = (ret == 0) ? 0 : 1;
    return write_all(resp_fd, &result, sizeof(result)) != 1;
}

static int send_connect_response(int resp_fd) {
    size_t num_servers = 0;
    Resources specs = {0};
    char result = 0;

    if (datacenter_get_specs(dc, &num_servers, &specs) != 0) {
        result = 1;
    }

    if (write_all(resp_fd, &result, sizeof(result)) != 1 ||
        write_all(resp_fd, &num_servers, sizeof(num_servers)) != 1 ||
        write_all(resp_fd, &specs.ram, sizeof(specs.ram)) != 1 ||
        write_all(resp_fd, &specs.disk, sizeof(specs.disk)) != 1 ||
        write_all(resp_fd, &specs.cpu, sizeof(specs.cpu)) != 1) {
        return 1;
    }
    return 0;
}

// DEFINE: [id 40][input_folder 1024][exec_path 1024][ram][disk][cpu]
static int handle_define(int req_fd, int resp_fd) {
    VMType type = {0};

    if (read_all(req_fd, type.id, sizeof(type.id)) != 1 ||
        read_all(req_fd, type.input_folder, sizeof(type.input_folder)) != 1 ||
        read_all(req_fd, type.exec_path, sizeof(type.exec_path)) != 1 ||
        read_all(req_fd, &type.required.ram, sizeof(type.required.ram)) != 1 ||
        read_all(req_fd, &type.required.disk, sizeof(type.required.disk)) != 1 ||
        read_all(req_fd, &type.required.cpu, sizeof(type.required.cpu)) != 1) {
        return 1;
    }

    // Make sure the strings end with '\0'
    type.id[MAX_STRING_SIZE - 1] = '\0';
    type.input_folder[MAX_PATH_SIZE - 1] = '\0';
    type.exec_path[MAX_PATH_SIZE - 1] = '\0';

    int ret = datacenter_define_VM(dc, &type);
    return send_result(resp_fd, ret);
}

// RESERVE: [id 40][items_count] + items_count * [type_id 40][amount][server_id] + [timeout]
static int handle_reserve(int req_fd, int resp_fd, ConnectRequest *client, int *has_reserved) {
    Reservation res = {0};

    if (read_all(req_fd, res.id, sizeof(res.id)) != 1 ||
        read_all(req_fd, &res.items_count, sizeof(res.items_count)) != 1) {
        return 1;
    }

    // The client is correct, so this should never happen
    if (res.items_count > MAX_RESERVATIONS_ITEMS) {
        return 1;
    }

    for (size_t i = 0; i < res.items_count; i++) {
        if (read_all(req_fd, res.items[i].vm_type_id, MAX_STRING_SIZE) != 1 ||
            read_all(req_fd, &res.items[i].amount, sizeof(size_t)) != 1 ||
            read_all(req_fd, &res.items[i].server_id, sizeof(size_t)) != 1) {
            return 1;
        }
        res.items[i].vm_type_id[MAX_STRING_SIZE - 1] = '\0';
    }

    if (read_all(req_fd, &res.timeout_seconds, sizeof(res.timeout_seconds)) != 1) {
        return 1;
    }
    res.id[MAX_STRING_SIZE - 1] = '\0';

    // Only one reservation per session
    if (*has_reserved) {
        return send_result(resp_fd, 1);
    }

    int ret = datacenter_reserve_for_client(dc, &res, client->client_id, client->client_pid);

    // Not enough resources right now: wait and try again (like in part 1),
    // but stop if the client closes the pipe in the meantime.
    while (ret == DC_RESERVE_RETRY) {
        struct pollfd pfd = { .fd = req_fd, .events = 0, .revents = 0 };
        if (poll(&pfd, 1, 200) > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
            return 1;
        }
        ret = datacenter_reserve_for_client(dc, &res, client->client_id, client->client_pid);
    }

    if (ret == DC_RESERVE_OK) {
        *has_reserved = 1;
    }
    return send_result(resp_fd, ret);
}

// RUN: [reservation_id 40]
static int handle_run(int req_fd, int resp_fd, ConnectRequest *client) {
    char id[MAX_STRING_SIZE];

    if (read_all(req_fd, id, sizeof(id)) != 1) {
        return 1;
    }
    id[MAX_STRING_SIZE - 1] = '\0';

    int ret = datacenter_execute_for_client(dc, id, client->client_id);
    return send_result(resp_fd, ret);
}

// LIST response: [result][num_vms] + num_vms * [vm_id 44][type_id 40][client_id][server_id][state]
static int handle_list(int resp_fd) {
    VMListEntry *entries = NULL;
    size_t num_vms = 0;
    char result = 0;

    if (datacenter_snapshot_vms(dc, &entries, &num_vms) != 0) {
        result = 1;
        num_vms = 0;
    }

    int error = 0;
    if (write_all(resp_fd, &result, sizeof(result)) != 1 ||
        write_all(resp_fd, &num_vms, sizeof(num_vms)) != 1) {
        error = 1;
    }

    for (size_t i = 0; i < num_vms && !error; i++) {
        if (write_all(resp_fd, entries[i].vm_id, MAX_VM_ID_STRING) != 1 ||
            write_all(resp_fd, entries[i].vm_type_id, MAX_STRING_SIZE) != 1 ||
            write_all(resp_fd, &entries[i].client_id, sizeof(int)) != 1 ||
            write_all(resp_fd, &entries[i].server_id, sizeof(size_t)) != 1 ||
            write_all(resp_fd, &entries[i].vm_state, sizeof(char)) != 1) {
            error = 1;
        }
    }

    free(entries);
    return error;
}

// Serves one client from the CONNECT until the DISCONNECT (or until the client dies)
static void handle_session(ConnectRequest *client) {
    // O_NONBLOCK: open() does not get stuck if the client died after the CONNECT
    int req_fd = open(client->req_path, O_RDONLY | O_NONBLOCK);
    if (req_fd == -1) {
        perror("open request pipe");
        return;
    }

    // The response pipe only opens when the client opens it too (ENXIO until then).
    // Try again every 100 ms while the client process is still alive.
    struct timespec wait_time = {0, 100000000L};
    int resp_fd;
    while ((resp_fd = open(client->resp_path, O_WRONLY | O_NONBLOCK)) == -1) {
        if (errno != ENXIO || kill(client->client_pid, 0) == -1) {
            close(req_fd);
            return;
        }
        nanosleep(&wait_time, NULL);
    }

    // From now on, read() and write() block as usual
    fcntl(req_fd, F_SETFL, 0);
    fcntl(resp_fd, F_SETFL, 0);

    int has_reserved = 0;
    int connected = (send_connect_response(resp_fd) == 0);

    char op;
    // read_all returns 0 (EOF) when the client closes the pipe
    while (connected && read_all(req_fd, &op, sizeof(op)) == 1) {
        int error = 0;

        switch (op) {
            case DISCONNECT:
                connected = 0;
                break;
            case DEFINE:
                error = handle_define(req_fd, resp_fd);
                break;
            case RESERVE:
                error = handle_reserve(req_fd, resp_fd, client, &has_reserved);
                break;
            case EXE:
                error = handle_run(req_fd, resp_fd, client);
                break;
            case LIST:
                error = handle_list(resp_fd);
                break;
            default:
                error = 1;
                break;
        }

        if (error) {
            connected = 0;
        }
    }

    // Deletes the pending reservation of the client (running VMs keep running)
    datacenter_disconnect_client(dc, client->client_id);
    close(req_fd);
    close(resp_fd);
}

static void *worker_thread(void *arg) {
    (void) arg;

    while (1) {
        ConnectRequest client = buffer_remove();
        handle_session(&client);
    }
    return NULL;
}

int sessions_run(DataCenter *datacenter, const char *register_fifo_path, size_t max_clients) {
    dc = datacenter;

    // If a client dies, write() returns EPIPE instead of killing the server
    signal(SIGPIPE, SIG_IGN);

    if (unlink(register_fifo_path) == -1 && errno != ENOENT) {
        perror("unlink register pipe");
        return 1;
    }

    if (mkfifo(register_fifo_path, 0640) == -1) {
        perror("mkfifo register pipe");
        return 1;
    }

    buffer_size = max_clients;
    buffer = malloc(buffer_size * sizeof(ConnectRequest));
    if (buffer == NULL) {
        perror("malloc");
        unlink(register_fifo_path);
        return 1;
    }

    // All worker threads are created at startup
    for (size_t i = 0; i < max_clients; i++) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, worker_thread, NULL) != 0) {
            fprintf(stderr, "Failed to create worker thread\n");
            free(buffer);
            unlink(register_fifo_path);
            return 1;
        }
        pthread_detach(tid);
    }

    // Host thread: reads CONNECT requests from the register pipe
    while (1) {
        int reg_fd = open(register_fifo_path, O_RDONLY);
        if (reg_fd == -1) {
            perror("open register pipe");
            break;
        }

        // CONNECT: [op][req 40][resp 40][client_id][pid]
        char op;
        while (read_all(reg_fd, &op, sizeof(op)) == 1) {
            ConnectRequest req = {0};

            if (op != CONNECT ||
                read_all(reg_fd, req.req_path, MAX_PIPE_PATH_LENGTH) != 1 ||
                read_all(reg_fd, req.resp_path, MAX_PIPE_PATH_LENGTH) != 1 ||
                read_all(reg_fd, &req.client_id, sizeof(req.client_id)) != 1 ||
                read_all(reg_fd, &req.client_pid, sizeof(req.client_pid)) != 1) {
                break;
            }

            req.req_path[MAX_PIPE_PATH_LENGTH - 1] = '\0';
            req.resp_path[MAX_PIPE_PATH_LENGTH - 1] = '\0';
            buffer_insert(&req);
        }

        // All clients closed the register pipe (EOF): open it again
        close(reg_fd);
    }

    free(buffer);
    unlink(register_fifo_path);
    return 1;
}
