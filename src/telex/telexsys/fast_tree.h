#ifndef TELEX_FAST_TREE_H
#define TELEX_FAST_TREE_H

#include <Python.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Filter bitmask flags cached per PyCodeObject*
#define CODE_FLAG_STDLIB_OR_3P (1u << 0)
#define CODE_FLAG_SELF         (1u << 1)
#define CODE_FLAG_FROZEN       (1u << 2)
#define CODE_FLAG_REGEX_MATCH  (1u << 3)

// Highest bit of TrieNode.frame_key distinguishes thread root nodes from code frames
#define FRAME_KEY_THREAD_BIT (1ULL << 63)

// Memory safety caps for dynamic code (e.g. eval/exec in tight loops)
#define TELEX_MAX_CACHED_STACKS 65536u
#define TELEX_MAX_SC_ARENA_WORDS (1024u * 1024u)  // 8 MiB max

// Interned (filename, name) pair so distinct PyCodeObjects with identical
// (filename, name, lineno) merge into the same Trie node and FlameGraph frame.
typedef struct {
    char* filename;
    char* name;
    uint64_t hash;
    uint32_t label_id;  // 1..N
} LabelEntry;

typedef struct {
    PyCodeObject* code;  // Strong reference; NULL = empty slot
    uint32_t label_id;   // Interned (filename, name) ID in LabelTable (1..N)
    uint16_t flags;      // CODE_FLAG_*
    uint16_t regex_epoch;
    int32_t firstlineno;
} CodeEntry;

typedef struct {
    unsigned long tid;
    uint8_t occupied;         // Explicit occupancy flag (tid == 0 is valid)
    uint32_t name_id;         // Index into thread_names[]
    PyObject* tid_pylong;     // Strong ref for zero-alloc _active lookup
    PyObject* thread_weakref; // Strong ref to weakref.ref(Thread); ABA-proof!
    // L1 per-thread last-stack cache
    uint64_t last_hash;
    uint32_t last_off;
    uint32_t last_leaf;
    uint16_t last_len;
    uint32_t last_epoch;
} TidEntry;

typedef struct {
    uint64_t frame_key;  // bit63=1: name_id; bit63=0: (label_id<<32 | lineno)
    uint32_t parent;
    uint32_t first_child;
    uint32_t next_sibling;
    uint64_t cnt;
    uint64_t acc_cnt;
} TrieNode;

typedef struct {
    uint32_t parent;
    uint32_t child;  // 0 = empty slot
    uint64_t frame_key;
} EdgeSlot;

typedef struct {
    uint64_t hash;      // Always |= 1 (0 = empty)
    uint32_t name_id;   // Keyed by thread name_id (immune to OS tid recycling!)
    uint32_t arena_off;
    uint32_t leaf_id;   // 0 = filtered-out empty stack (also cached!)
    uint16_t len;
    uint32_t epoch;
} StackCacheSlot;

typedef struct FastStackStore {
    // LabelTable: (filename, name) -> label_id (deduplicates identical code labels)
    LabelEntry* label_tab;
    size_t label_cap;
    size_t label_mask;
    size_t label_cnt;
    LabelEntry** label_by_id;
    size_t label_by_id_cap;

    // CodeTable: PyCodeObject* -> CodeEntry
    CodeEntry* code_tab;
    size_t code_cap;
    size_t code_mask;
    size_t code_cnt;

    // TidTable: tid -> TidEntry + L1 cache
    TidEntry* tid_tab;
    size_t tid_cap;
    size_t tid_mask;
    size_t tid_cnt;
    // Thread name pool: name_id -> heap strdup'd C string (0 = "MainThread")
    char** thread_names;
    size_t thread_names_cnt;
    size_t thread_names_cap;

    // FastTrie: contiguous node arena + open-addressed edge table
    TrieNode* nodes;
    uint32_t node_cnt;
    uint32_t node_cap;
    EdgeSlot* edges;
    uint32_t edge_cap;
    uint32_t edge_mask;
    uint32_t edge_cnt;

    // L2 Complete-Stack Cache
    StackCacheSlot* sc_tab;
    size_t sc_cap;
    size_t sc_mask;
    size_t sc_cnt;
    uint64_t* sc_arena;
    size_t sc_arena_used;
    size_t sc_arena_cap;

    // Configuration epochs
    uint32_t cache_epoch;
    uint16_t regex_epoch;
} FastStackStore;

// Filter/runtime context passed in from SamplerObject
typedef struct FastSampleConfig {
    const char* std_path;
    const char* std_realpath;
    PyObject* regex_tuple;  // Owned PyTuple of compiled regexes (or NULL)
    PyObject* active_dict;  // Owned ref to threading._active dict
    PyObject* limbo_dict;   // Owned ref to threading._limbo dict
    uint32_t skip_mask;     // Bitmask of CODE_FLAG_* to skip
    uint32_t cache_epoch;   // store->cache_epoch snapshotted with this cfg
    uint16_t regex_epoch;   // store->regex_epoch snapshotted with this cfg
    int require_regex;      // 1 if regex_tuple is non-empty
    int tree_mode;
} FastSampleConfig;

FastStackStore*
fast_store_new(void);

void
fast_store_free(FastStackStore* store);

// Reset store cleanly; returns 0 on success, -1 on OOM (leaving store intact).
int
fast_store_clear(FastStackStore* store);

int
fast_store_traverse(FastStackStore* store, visitproc visit, void* arg);

void
fast_store_invalidate_stack_cache(FastStackStore* store);

void
fast_store_invalidate_regex(FastStackStore* store);

// Pure-C fast path (ZERO Python callbacks, ZERO GIL release).
// Returns: 1 = cache hit (recorded), 0 = cold miss (caller must defer to cold path), -1 = error.
int
fast_store_try_record_fast(FastStackStore* store,
                           const FastSampleConfig* cfg,
                           unsigned long tid,
                           int is_main_thread,
                           const uint64_t* raw_words,
                           int depth,
                           uint64_t stack_hash);

// Cold path invoked AFTER PyThreadState traversal finishes (safe to call Python).
// Returns 0 on success, -1 on error.
int
fast_store_record_cold(FastStackStore* store,
                       const FastSampleConfig* cfg,
                       unsigned long tid,
                       int is_main_thread,
                       const uint64_t* raw_words,
                       int depth,
                       int pos_is_instroff,
                       uint64_t stack_hash);

// Serialize the trie to folded stack text (malloc'd NUL-terminated string,
// caller must free()). Format matches legacy tree.cc::Dumps() (no trailing \n).
char*
fast_store_dumps(FastStackStore* store);

// Save folded stack text directly to filename. Returns 0 on success, -1 on error.
int
fast_store_dump_file(FastStackStore* store, PyObject* filename_obj);

// Directly export FlameGraph v2 JSON payload ("frames" + "tree") without any
// intermediate folded-text round-trip.
// Returns a Python tuple: (json_str, total_samples, max_depth, unique_stacks, unique_frames)
PyObject*
fast_store_dump_flamegraph_json(FastStackStore* store,
                                const char* site_path,
                                const char* work_dir,
                                const char* package_path,
                                const char* telex_pkg_dir,
                                int full_path,
                                const char* pid_prefix);

#ifdef __cplusplus
}
#endif

#endif  // TELEX_FAST_TREE_H
