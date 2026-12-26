/* SPDX-License-Identifier: MIT */
/*
 * AppleMesaBioJ804Xart.h — Portable J804 xART gigalocker record store,
 * multi-OS write guard, and xARM (EP 0x13) request dispatcher.
 *
 * Stage 1 (writes_requested == 0, default): strictly read-only. Never calls
 * arm_writes() or write_block(), while serving all xARM read, protected-data,
 * and OS-UUID requests so SEP boots and Mesa V3 calibrates with zero NVMe writes.
 *
 * Stage 2 (writes_requested == 1): guarded writes. Every pre-existing session
 * record not in Windows' persisted AXGO ownership list (e.g. macOS and Linux
 * anti-replay slots) is strictly immutable. arm_writes() is invoked lazily only
 * after xart_guard approves a write.
 */
#ifndef APPLE_MESA_BIO_J804_XART_H
#define APPLE_MESA_BIO_J804_XART_H

#include "AppleMesaBioJ804Proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MESA_XART_BLOCK_SIZE        0x1000U   /* 4 KiB */
#define MESA_XART_SLOT_SIZE         0x9000U   /* 36 KiB = 9 blocks */
#define MESA_XART_SLOT_BLOCKS       9U
#define MESA_XART_HEADER_SIZE       0x22U
#define MESA_XART_STORE_SIZE        0x600000U /* 6 MiB */
#define MESA_XART_STORE_BLOCKS      1536U
#define MESA_XART_SLOT_COUNT        170U      /* 0x600000 / 0x9000 */
#define MESA_XART_MAX_VALUE         0x8000U   /* 32 KiB */

#define MESA_XART_GUARD_ENTRY_SIZE  32U
#define MESA_XART_GUARD_MAX_OWNED   256U

/*
 * One-record rewrite window (port of Aurora Linux xart_guard.rs). Creating
 * and first designating Windows' identity keybag makes the enclave rewrite one
 * existing kind-4 session record that Windows did not create. Inside a window
 * the guard lets that rewrite through after the record's previous value is
 * saved by io.save_previous(); never a delete, never a root, at most one
 * window per boot and MESA_XART_MAX_SETUP_REWRITES rewrites in all.
 */
#define MESA_XART_WINDOW_NONE           0U
#define MESA_XART_WINDOW_POLICY_CHANGE  1U  /* first designate of an existing bag */
#define MESA_XART_WINDOW_KEYBAG_CREATE  2U  /* CREATE_KEYBAG exchange             */
#define MESA_XART_WINDOW_KEYBAG_SETUP   4U  /* COPY_KEYBAG + first activation     */
#define MESA_XART_POLICY_KIND           4U
#define MESA_XART_MAX_SETUP_REWRITES    3U

typedef struct mesa_xart_key {
    uint8_t kind;      /* 1..2 root (uuid == 0), 3..4 session */
    uint8_t uuid[16];
} mesa_xart_key_t;

typedef enum mesa_xart_guard_verdict {
    MESA_XART_VERDICT_ALLOW = 0,
    MESA_XART_VERDICT_ADOPT = 1,
    MESA_XART_VERDICT_REFUSE = 2
} mesa_xart_guard_verdict_t;

typedef struct mesa_xart_slot {
    uint8_t         used;
    mesa_xart_key_t key;
    uint32_t        len;
    uint32_t        crc;
    uint64_t        revision;
} mesa_xart_slot_t;

/*
 * Block I/O & ownership-list persistence callbacks supplied by either the
 * KMDF J804 backend (via J8XART HVC + registry/file) or host unit tests.
 */
typedef struct mesa_xart_io_ops {
    void *ctx;
    int (*read_block)(void *ctx, uint32_t block_index, uint8_t out_4k[MESA_XART_BLOCK_SIZE]);
    int (*write_block)(void *ctx, uint32_t block_index, const uint8_t in_4k[MESA_XART_BLOCK_SIZE]);
    int (*arm_writes)(void *ctx);
    /* Optional persistence for Windows' AXGO owned-session-key list. */
    int (*load_owned_list)(void *ctx, uint8_t *buf, size_t cap, size_t *out_len);
    int (*append_owned_entry)(void *ctx, const uint8_t entry[MESA_XART_GUARD_ENTRY_SIZE]);
    /* Durably saves an existing record's value before a window rewrite. */
    int (*save_previous)(void *ctx, const mesa_xart_key_t *key,
                         const uint8_t *value, size_t len, uint8_t why);
} mesa_xart_io_ops_t;

typedef struct mesa_xart_guard {
    uint8_t         level;           /* 1: protect foreign sessions; 2: also protect roots */
    int             list_loaded;
    size_t          existed_count;
    mesa_xart_key_t existed[MESA_XART_SLOT_COUNT];
    size_t          owned_count;
    mesa_xart_key_t owned[MESA_XART_GUARD_MAX_OWNED];
    uint32_t        refusals;
    uint32_t        adoptions;
    /* One-record rewrite window (see MESA_XART_WINDOW_*) */
    uint8_t         window;          /* window open now */
    uint8_t         window_started;  /* this boot's window has been opened */
    uint8_t         window_used;
    uint32_t        setup_rewrites;
    size_t          read_count;      /* existing records the enclave read */
    mesa_xart_key_t read_keys[MESA_XART_SLOT_COUNT];
} mesa_xart_guard_t;

typedef struct mesa_xart_store {
    mesa_xart_io_ops_t io;
    uint32_t           block_count;
    int                writes_enabled;
    int                writes_armed;
    uint64_t           max_revision;
    uint32_t           valid_records;
    uint32_t           malformed_records;
    uint32_t           duplicate_records;
    uint8_t            os_uuid[16];
    int                has_os_uuid;
    int                protected_data;
    mesa_xart_guard_t  guard;
    mesa_xart_slot_t   slots[MESA_XART_SLOT_COUNT];
    uint8_t            slot_buf[MESA_XART_SLOT_SIZE];
} mesa_xart_store_t;

typedef struct mesa_xarm_serviced {
    mesa_j804_xarm_reply_t reply;
    size_t                 reply_bytes;
} mesa_xarm_serviced_t;

/* Key & guard helpers */
int  mesa_xart_key_valid(const mesa_xart_key_t *key);
int  mesa_xart_key_equal(const mesa_xart_key_t *a, const mesa_xart_key_t *b);
mesa_xart_guard_verdict_t mesa_xart_guard_decide(uint8_t level,
                                                 const mesa_xart_key_t *key,
                                                 int existed, int owned);
void mesa_xart_guard_encode_entry(const mesa_xart_key_t *key,
                                  uint8_t out[MESA_XART_GUARD_ENTRY_SIZE]);
int  mesa_xart_guard_decode_entry(const uint8_t entry[MESA_XART_GUARD_ENTRY_SIZE],
                                  mesa_xart_key_t *out);

/* Rewrite window: open returns 1 only for this boot's first window. */
int  mesa_xart_guard_window_open(mesa_xart_store_t *store, uint8_t why);
void mesa_xart_guard_window_set(mesa_xart_store_t *store, uint8_t why);
void mesa_xart_guard_window_close(mesa_xart_store_t *store);

/* Store lifecycle & operations */
int mesa_xart_store_open(mesa_xart_store_t *store,
                         const mesa_xart_io_ops_t *io,
                         uint32_t block_count,
                         int writes_requested,
                         uint8_t guard_level,
                         const uint8_t *os_uuid_16);

int mesa_xart_store_read(mesa_xart_store_t *store,
                         const mesa_xart_key_t *key,
                         uint8_t *out, size_t out_cap,
                         int *found_out, size_t *len_out);

int mesa_xart_store_write(mesa_xart_store_t *store,
                          const mesa_xart_key_t *key,
                          const uint8_t *value, size_t value_len);

int mesa_xart_store_delete(mesa_xart_store_t *store,
                           const mesa_xart_key_t *key,
                           int *deleted_out);

/* xARM (EP 0x13) request dispatcher */
int mesa_xarm_is_silent(uint8_t opcode);
int mesa_xarm_needs_buffers(uint8_t opcode);
int mesa_xarm_is_write(uint8_t opcode);

mesa_xarm_serviced_t mesa_xarm_service(mesa_xart_store_t *store,
                                       const mesa_j804_xarm_req_t *req,
                                       const uint8_t *outbound, size_t outbound_len,
                                       uint8_t *inbound, size_t inbound_cap);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_MESA_BIO_J804_XART_H */
