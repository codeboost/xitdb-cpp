/*
 * C ABI for xitdb, an embedded immutable database written in Zig.
 *
 * This is the low level interface exported by src/capi.zig. C++ code should
 * prefer xitdb.hpp, which wraps it in RAII types that mirror the Zig API.
 *
 * Conventions:
 *  - Functions returning `xitdb_result` return 0 on success. Any other value
 *    is an error; its name is available from xitdb_last_error_name().
 *  - Cursors and slots are plain values. They hold no resources and can be
 *    copied freely, but must not outlive their database.
 *  - Databases, readers, writers and iterators are opaque handles that must
 *    be closed by the caller.
 *  - A database handle is not thread safe. To read from several threads,
 *    open the file once per thread (see xitdb_file_options.read_only).
 *
 * Keep the declarations here in sync with src/capi.zig.
 */
#ifndef XITDB_H
#define XITDB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* hashes are fixed at 160 bits, the size of SHA-1 */
#define XITDB_HASH_SIZE 20

typedef int xitdb_result;
#define XITDB_OK 0

typedef struct xitdb_db xitdb_db;
typedef struct xitdb_reader xitdb_reader;
typedef struct xitdb_writer xitdb_writer;
typedef struct xitdb_iter xitdb_iter;

/* the type of value a slot holds. the numbering is part of the file format. */
typedef enum {
    XITDB_TAG_NONE = 0,
    XITDB_TAG_INDEX,
    XITDB_TAG_ARRAY_LIST,
    XITDB_TAG_LINKED_ARRAY_LIST,
    XITDB_TAG_HASH_MAP,
    XITDB_TAG_KV_PAIR,
    XITDB_TAG_BYTES,
    XITDB_TAG_SHORT_BYTES,
    XITDB_TAG_UINT,
    XITDB_TAG_INT,
    XITDB_TAG_FLOAT,
    XITDB_TAG_HASH_SET,
    XITDB_TAG_COUNTED_HASH_MAP,
    XITDB_TAG_COUNTED_HASH_SET,
    XITDB_TAG_SORTED_MAP,
    XITDB_TAG_SORTED_SET,
    XITDB_TAG_SORTED_KV_PAIR /* an entry of a sorted map. it has no hash. */
} xitdb_tag;

/*
 * A tagged 64-bit value. For uint, int and float the value is stored inline
 * in `value`; for everything else `value` is an offset into the database.
 */
typedef struct {
    uint64_t value;
    uint8_t tag;  /* xitdb_tag */
    uint8_t full; /* for bytes: a format tag is stored with the byte array */
} xitdb_slot;

/*
 * A slot, together with the place in the database it was read from. The
 * root cursor's slot is only a snapshot of the root, which goes stale after
 * the next commit; xitdb_cursor_slot() and everything else that reads
 * through the cursor reads the latest root instead.
 */
typedef struct {
    xitdb_db *db;
    xitdb_slot slot;
    uint64_t position;
    uint64_t frozen_at; /* see xitdb_cursor_freeze */
    uint8_t has_position;
    uint8_t writable;
    uint64_t transaction_id; /* zero for root and read-only cursors */
} xitdb_cursor;

typedef struct {
    uint8_t bytes[XITDB_HASH_SIZE];
} xitdb_hash;

typedef enum {
    XITDB_DATA_NONE = 0, /* clears the slot */
    XITDB_DATA_SLOT,     /* `slot`: points at existing data without copying it */
    XITDB_DATA_UINT,     /* `uint_value` */
    XITDB_DATA_INT,      /* `int_value` */
    XITDB_DATA_FLOAT,    /* `float_value` */
    XITDB_DATA_BYTES     /* `bytes`, and `format_tag` if `has_format_tag` */
} xitdb_data_kind;

/* A value to write. Only the fields named by `kind` are read. */
typedef struct {
    int kind; /* xitdb_data_kind */
    xitdb_slot slot;
    uint64_t uint_value;
    int64_t int_value;
    double float_value;
    const uint8_t *bytes;
    size_t bytes_len;
    uint8_t format_tag[2];
    uint8_t has_format_tag;
} xitdb_data;

typedef enum {
    XITDB_PART_ARRAY_LIST_INIT = 0,
    XITDB_PART_ARRAY_LIST_GET,           /* index */
    XITDB_PART_ARRAY_LIST_APPEND,
    XITDB_PART_ARRAY_LIST_SLICE,         /* size */
    XITDB_PART_LINKED_ARRAY_LIST_INIT,
    XITDB_PART_LINKED_ARRAY_LIST_GET,    /* index */
    XITDB_PART_LINKED_ARRAY_LIST_APPEND,
    XITDB_PART_LINKED_ARRAY_LIST_SLICE,  /* offset, size */
    XITDB_PART_LINKED_ARRAY_LIST_CONCAT, /* list */
    XITDB_PART_LINKED_ARRAY_LIST_INSERT, /* index */
    XITDB_PART_LINKED_ARRAY_LIST_REMOVE, /* index */
    XITDB_PART_HASH_MAP_INIT,            /* counted, set */
    XITDB_PART_HASH_MAP_GET,             /* target, hash */
    XITDB_PART_HASH_MAP_REMOVE,          /* hash */
    XITDB_PART_SORTED_MAP_INIT,          /* set */
    XITDB_PART_SORTED_MAP_GET,           /* target, key, key_len */
    XITDB_PART_SORTED_MAP_GET_INDEX,     /* index */
    XITDB_PART_SORTED_MAP_REMOVE,        /* key, key_len */
    XITDB_PART_WRITE,                    /* data */
    XITDB_PART_CTX                       /* callback, userdata */
} xitdb_part_kind;

/* which part of a map entry a *_GET part resolves to */
typedef enum {
    XITDB_TARGET_VALUE = 0,
    XITDB_TARGET_KEY,
    XITDB_TARGET_KV_PAIR
} xitdb_target;

/*
 * Runs in the middle of a write. The cursor points at the value being
 * written, and everything written through it is part of the same
 * transaction. Returning nonzero aborts the write with CallbackFailed.
 *
 * The callback is called from Zig code, so it must not throw a C++
 * exception or longjmp past its caller.
 */
typedef int (*xitdb_callback)(xitdb_cursor *cursor, void *userdata);

/*
 * One step in a path through the database. Only the fields listed beside
 * the part's kind are read, so the rest can be left zeroed. Indexes may be
 * negative to count from the end.
 */
typedef struct {
    int kind;   /* xitdb_part_kind */
    int target; /* xitdb_target */
    int64_t index;
    uint64_t offset;
    uint64_t size;
    uint8_t counted;
    uint8_t set;
    xitdb_hash hash;
    const uint8_t *key;
    size_t key_len;
    xitdb_slot list;
    xitdb_data data;
    xitdb_callback callback;
    void *userdata;
} xitdb_path_part;

/* the most parts a single path can have */
#define XITDB_MAX_PATH_PARTS 16

typedef enum {
    XITDB_LOCK_NONE = 0,
    XITDB_LOCK_SHARED,
    XITDB_LOCK_EXCLUSIVE
} xitdb_lock;

typedef struct {
    uint8_t read_only;        /* open an existing database for reading only */
    uint8_t truncate;         /* discard the file's existing contents */
    uint8_t buffered;         /* buffer writes in memory (much faster) */
    uint8_t fsync;            /* fsync when a transaction completes */
    uint8_t lock;             /* xitdb_lock: advisory lock held while open */
    uint8_t lock_nonblocking; /* fail with WouldBlock instead of waiting */
    char hash_id[4];          /* stored in the header of a new database */
    uint64_t buffer_max_size; /* flush the buffer beyond this. 0 = default */
} xitdb_file_options;

/* the type of the top level data is the tag of the root cursor's slot */
typedef struct {
    uint64_t file_id; /* random, chosen when the database is created */
    char hash_id[4];
    uint16_t hash_size;
    uint16_t version; /* file format version */
} xitdb_header_info;

/* what a replica tells its source, so the source knows which bytes to send */
typedef struct {
    uint64_t committed_size;
    uint64_t checksum; /* of the commit that ends the committed bytes */
} xitdb_replica_state_info;

/*
 * Receives bytes from xitdb_read_committed, in order, in chunks of any
 * size. Returning nonzero stops it with WriteFailed.
 */
typedef int (*xitdb_sink)(const uint8_t *bytes, size_t len, void *userdata);

/*
 * Supplies bytes to xitdb_apply_replicated: copies at most `capacity` bytes
 * into `buffer` and sets `*out_len` to how many. Setting it to 0 means the
 * bytes ran out (EndOfStream). Returning nonzero stops it with ReadFailed.
 */
typedef int (*xitdb_source)(uint8_t *buffer, size_t capacity, size_t *out_len, void *userdata);

/* database */

/* buffered, fsync, exclusive lock, hash id "sha1" */
xitdb_file_options xitdb_file_options_default(void);

/* creates the file if it doesn't exist. `opts` may be NULL for the defaults. */
xitdb_result xitdb_open_file(const char *path, const xitdb_file_options *opts, xitdb_db **out);

/*
 * An in-memory database, optionally starting with the contents of an
 * existing one. The bytes are copied. `hash_id` may be NULL for "sha1".
 */
xitdb_result xitdb_open_memory(const uint8_t *bytes, size_t len, const char (*hash_id)[4], xitdb_db **out);

void xitdb_close(xitdb_db *db);

/*
 * Rebuilds the database into a new file holding only the data reachable
 * from the latest moment. `path` must not be the source database's file.
 * `opts` may be NULL.
 */
xitdb_result xitdb_compact(xitdb_db *db, const char *path, const xitdb_file_options *opts, xitdb_db **out);

void xitdb_root_cursor(xitdb_db *db, xitdb_cursor *out);

/*
 * Makes the data written so far in this transaction immutable, so that
 * writes through any cursor copy it instead of changing it in place.
 * Finish writers first, and get nested write cursors again from the
 * moment's cursor before writing through them. See xitdb_cursor_freeze for
 * a freeze that is limited to one cursor.
 */
xitdb_result xitdb_freeze(xitdb_db *db);

void xitdb_header(xitdb_db *db, xitdb_header_info *out);

/*
 * A pointer for the caller's own use, NULL until it is set. xitdb never
 * reads what it points at, and it isn't stored in the file. The high-level
 * C++ API keeps the Store's codec here.
 */
void xitdb_set_userdata(xitdb_db *db, void *userdata);
void *xitdb_userdata(const xitdb_db *db);

/*
 * The contents of an in-memory database. The pointer is invalidated by the
 * next write.
 */
xitdb_result xitdb_memory_bytes(xitdb_db *db, const uint8_t **out_ptr, size_t *out_len);

/*
 * Replication. Committed bytes never change except for the root header, so
 * a copy of a database (a "replica") is kept up to date by sending it the
 * bytes it doesn't have yet:
 *
 *   on the replica: xitdb_replica_state(replica, &state)
 *   on the source:  xitdb_replication_start(source, &state, &start)
 *                   xitdb_committed_size(source, &end)
 *                   xitdb_read_committed(source, start, end, sink, ...)
 *   on the replica: xitdb_apply_replicated(replica, start, end - start, source, ...)
 *
 * When start is 0, the replica is replaced by a full copy of the source.
 * Only change a replica this way, or the next sync replaces it.
 */
xitdb_result xitdb_replica_state(xitdb_db *db, xitdb_replica_state_info *out);

/* where to start sending to a replica in `state`: its committed size, or 0 to replace it */
xitdb_result xitdb_replication_start(xitdb_db *db, const xitdb_replica_state_info *state, uint64_t *out);

/* the number of bytes that belong to committed transactions */
xitdb_result xitdb_committed_size(xitdb_db *db, uint64_t *out);

/* sends the committed bytes from `start` up to `end` to `sink` */
xitdb_result xitdb_read_committed(xitdb_db *db, uint64_t start, uint64_t end, xitdb_sink sink, void *userdata);

/*
 * Commits `len` bytes from `source`, which must be the bytes that
 * xitdb_read_committed sent. `source` is never asked for more than `len`
 * bytes in total. If it fails part way, the replica stays at its last
 * commit (unless `start` is 0, which empties it until a sync succeeds).
 */
xitdb_result xitdb_apply_replicated(xitdb_db *db, uint64_t start, uint64_t len, xitdb_source source, void *userdata);

/* cursor */

/* Whether a write would begin a top-level transaction on this cursor. */
uint8_t xitdb_cursor_is_idle_root(const xitdb_cursor *cursor);

/* follows `parts` from the cursor. `found` is 0 if nothing is there. */
xitdb_result xitdb_cursor_read_path(const xitdb_cursor *cursor, const xitdb_path_part *parts, size_t len, xitdb_cursor *out, uint8_t *found);

/* follows `parts` from the cursor, creating whatever is missing on the way */
xitdb_result xitdb_cursor_write_path(const xitdb_cursor *cursor, const xitdb_path_part *parts, size_t len, xitdb_cursor *out);

/*
 * Makes writes through this cursor, and through cursors made from it
 * afterward, copy the data written so far in this transaction instead of
 * changing it in place. Call it after pointing the cursor's slot at data
 * that is still referred to elsewhere (cloning it). Other cursors keep
 * writing in place. Updates `cursor`.
 */
xitdb_result xitdb_cursor_freeze(xitdb_cursor *cursor);

/* the slot the cursor points at, rereading the root for a root cursor */
xitdb_result xitdb_cursor_slot(const xitdb_cursor *cursor, xitdb_slot *out);

/* the number of items in a collection, or of bytes in a byte array */
xitdb_result xitdb_cursor_count(const xitdb_cursor *cursor, uint64_t *out);

/* fails with StreamTooLong if the byte array is larger than `capacity` */
xitdb_result xitdb_cursor_read_bytes(const xitdb_cursor *cursor, uint8_t *buffer, size_t capacity, size_t *out_len, uint8_t (*format_tag)[2], uint8_t *has_format_tag);

/* splits the kv_pair cursors yielded when iterating over a map or set */
xitdb_result xitdb_cursor_read_key_value_pair(const xitdb_cursor *cursor, xitdb_cursor *key, xitdb_cursor *value, xitdb_hash *hash);

/* the number of keys in a sorted map or sorted set that are less than `key` */
xitdb_result xitdb_cursor_sorted_rank(const xitdb_cursor *cursor, const uint8_t *key, size_t key_len, uint64_t *out);

/* reader: incremental reads from a byte array */

xitdb_result xitdb_reader_open(const xitdb_cursor *cursor, xitdb_reader **out);
/* reads up to `len` bytes. fewer are read only at the end of the byte array. */
xitdb_result xitdb_reader_read(xitdb_reader *reader, uint8_t *buffer, size_t len, size_t *out_len);
xitdb_result xitdb_reader_seek(xitdb_reader *reader, uint64_t offset);
uint64_t xitdb_reader_size(xitdb_reader *reader);
void xitdb_reader_close(xitdb_reader *reader);

/* writer: incremental writes to a new byte array */

xitdb_result xitdb_writer_open(const xitdb_cursor *cursor, xitdb_writer **out);
xitdb_result xitdb_writer_write(xitdb_writer *writer, const uint8_t *bytes, size_t len);
xitdb_result xitdb_writer_seek(xitdb_writer *writer, uint64_t offset);
/*
 * An unfinished writer aborts its transaction with UnfinishedWriter.
 * Finish once, before the transaction returns. `format_tag` may be NULL. `out`
 * receives the cursor, which now points at the new byte array.
 */
xitdb_result xitdb_writer_finish(xitdb_writer *writer, const uint8_t (*format_tag)[2], xitdb_cursor *out);
void xitdb_writer_close(xitdb_writer *writer);

/* iterator */

xitdb_result xitdb_iter_open(const xitdb_cursor *cursor, xitdb_iter **out);
/* for array lists, linked array lists, sorted maps and sorted sets */
xitdb_result xitdb_iter_open_from_index(const xitdb_cursor *cursor, int64_t index, xitdb_iter **out);
/* for sorted maps and sorted sets: starts at the first key >= `key` */
xitdb_result xitdb_iter_open_from_key(const xitdb_cursor *cursor, const uint8_t *key, size_t key_len, xitdb_iter **out);
/* `found` is 0 once the iterator is exhausted */
xitdb_result xitdb_iter_next(xitdb_iter *iter, xitdb_cursor *out, uint8_t *found);
void xitdb_iter_close(xitdb_iter *iter);

/* misc */

/* xitdb never hashes anything itself. this is provided for convenience. */
void xitdb_sha1(const uint8_t *bytes, size_t len, xitdb_hash *out);

/* the name of the error most recently returned on the calling thread */
const char *xitdb_last_error_name(void);

#ifdef __cplusplus
}
#endif

#endif /* XITDB_H */
