#ifndef COMMON_PROTOCOL__H
#define COMMON_PROTOCOL__H

#include "common.h"

/* Operation codes shared by the client and server. */
typedef enum {
    CONNECT = 1,
    DISCONNECT = 2,
    DEFINE = 3,
    RESERVE = 4,
    EXE = 5,
    LIST = 6,
    NOOP = 7
} Opcode;

/*
 * In-memory representation of one LIST entry.
 * Serialize its fields individually; do not write sizeof(VMListEntry) to a FIFO.
 */
typedef struct {
    char vm_id[MAX_VM_ID_STRING];
    char vm_type_id[MAX_STRING_SIZE];
    int client_id;
    size_t server_id;
    char vm_state;
} VMListEntry;

#endif // COMMON_PROTOCOL__H
