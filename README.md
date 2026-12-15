# CloudIST

A simulated cloud data center written in C for Linux. You define VM types,
reserve VMs on servers, and launch them as real processes. The project uses the
core POSIX building blocks: processes, threads, synchronization, named pipes
and signals.

It was developed in two parts for the **Operating Systems** course (Sistemas
Operativos) at Instituto Superior Técnico, 2026/27. Each part builds on the
previous one.

| Part | Folder | What it is |
|------|--------|------------|
| 1 | [`part1-batch-datacenter/`](part1-batch-datacenter) | Batch simulator: reads `.conf` files and processes them in parallel with a pool of threads |
| 2 | [`part2-client-server/`](part2-client-server) | Client–server system: an autonomous server handles many independent clients over named pipes, with reservation timeouts and signals |

---

## Concepts

The data center has `SERVERS` identical servers, each with a fixed amount of
RAM, disk and CPU. Clients issue simple commands:

| Command | Meaning |
|---------|---------|
| `D <VM_TYPE> <INPUT_DIR> <EXEC_PATH> <RAM> <DISK> <VCPU>` | Define a VM type and the resources it needs |
| `R <RES_ID> [<TIMEOUT>] [<VM_TYPE> <QTY> <SERVER_ID>]+` | Reserve VMs on specific servers (all-or-nothing). `TIMEOUT` exists only in Part 2 |
| `A <RES_ID>` | Start every VM in a reservation |
| `L` | List all hosted VMs and their state |
| `E <MS>` | Wait a number of milliseconds |

Starting a VM creates a working directory, copies the VM type's input files
into it, then `fork`s and `exec`s the VM's executable. The server tracks each
VM's state (`RUNNING`, finished, …) and frees its resources when the process
ends.

---

## Part 1: Batch data center

```
./cloudIST <servers> <ram> <disk> <cpu> <local_cores> <input_dir> <max_threads>
```

- Scans `input_dir` for `.conf` files and runs each file's commands against a
  shared data center.
- Up to `max_threads` worker threads take files from a shared queue.
- Shared state is protected by a mutex, so reservations and resource
  accounting stay consistent while files are processed concurrently.
- VMs run as child processes, limited with `cpulimit`. A reaper thread
  collects them with `waitpid` and updates their state.

```sh
cd part1-batch-datacenter
make
./cloudIST 2 8192 100 4 2 path/to/conf-dir 4   # directory with .conf files
```

The public test scripts in `public-tests/` need `cpulimit` installed.

---

## Part 2: Client–server over named pipes

```
./cloudIST <servers> <ram> <disk> <cpus> <local_cores> <max_clients> <register_fifo>
./client   <client_id> <request_fifo> <response_fifo> <register_fifo> [file.conf]
```

```
 client 1 ─┐                                   ┌─ worker 1 ◄──► client 1 (request/response FIFOs)
 client 2 ─┼─ CONNECT ─► register FIFO ─► host ─► bounded buffer ─┼─ worker 2 ◄──► client 2
 client N ─┘               (producer)            (mutex + cond)   └─ worker M
                                                                        │
                                          shared DataCenter ◄───────────┘
                                          ├─ reaper thread (waitpid)
                                          └─ timeout monitor ─► SIGTERM / SIGKILL VMs, SIGUSR1 to client
```

- **Server.** The main thread is the *host* (producer). It reads `CONNECT`
  requests from a well-known registration FIFO and puts them in a bounded
  producer–consumer buffer. Exactly `max_clients` worker threads are created
  at startup. Each worker serves one client session at a time.
- **Binary protocol.** Requests and replies are serialized field by field over
  each client's private request and response FIFOs. Opcodes are `CONNECT`,
  `DISCONNECT`, `DEFINE`, `RESERVE`, `EXE`, `LIST`.
- **Client.** Reads commands from a `.conf` file or interactively from stdin,
  handles `E` (wait) locally, and calls the client API (`api.c`) for
  everything else.
- **Reservation timeouts.** A reservation's VMs may only run for `TIMEOUT`
  seconds. After that the server sends them `SIGTERM`, then `SIGKILL` 2 seconds
  later if needed, and notifies the owning client with `SIGUSR1`.
- **Robustness.** A client that dies before opening its pipes does not block a
  worker. `SIGPIPE` is handled. Sessions are isolated: a client can only start
  its own reservations.

```sh
cd part2-client-server
make -C cloudIst
make -C client

# terminal 1: start the server (2 servers, 2 concurrent clients)
./cloudIst/cloudIST 2 8192 100 4 2 2 /tmp/cloudist-register

# terminal 2: run a client interactively (type H for help)
./client/client 1 /tmp/c1-req /tmp/c1-resp /tmp/cloudist-register
```

Example session:

```
D web /tmp/vm-inputs /bin/sleep 1024 10 1
R r1 5 web 2 1
A r1
L
```

---

## Building

You need Linux with GCC (C17/C2x) and `make`. The code compiles with
`-Wall -Wextra -Werror` plus additional strict warnings and
`-fsanitize=undefined`.

## Authors

- **Cristiano Suranyi**: [@Cristiano-Suranyi](https://github.com/Cristiano-Suranyi)
- **João Rodrigues**: [@joaorodrigues0764](https://github.com/joaorodrigues0764)

The skeleton code, the problem statement and the public tests were provided by
the course's teaching staff. The implementation was written by the authors.
