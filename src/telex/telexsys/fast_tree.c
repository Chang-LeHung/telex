/*
 * Next-generation high-performance stack aggregation store for TeleX.
 *
 * Key safety & performance invariants:
 * - Hot path (fast_store_try_record_fast): 100% pure C, ZERO Python callbacks,
 *   ZERO GIL release, ZERO allocations. Detects OS tid recycling in O(1) via
 *   cached PyLong + PyDict_GetItem identity pointer check on threading._active.
 * - Cold path (fast_store_record_cold): runs ONLY after PyThreadState iteration
 *   completes; holds strong refs across all Python calls and never retains raw
 *   table pointers across callbacks.
 * - LabelTable deduplicates identical (filename, name) pairs across distinct
 *   PyCodeObject*s (e.g. repeated exec() / same-line lambdas) so FastTrie and
 *   direct JSON export never emit duplicate frames or duplicate folded lines.
 * - GC-safe teardown: detaches all tables before Py_XDECREF loops; OOM-safe
 *   clear() allocates fresh tables before swapping.
 * - Zero fixed-size truncation buffers in direct FlameGraph v2 JSON export.
 */

#include "frame_walk.h"
#include "fast_tree.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TELEX_MAX_TABLE_CAP ((size_t)1u << 28)
#define TELEX_MAX_TRIE_CAP  (1u << 28)

// -------- Growable C string buffer --------
typedef struct {
    char* data;
    size_t len;
    size_t cap;
} FastBuf;

static int
fbuf_init(FastBuf* b, size_t init_cap) {
    if (init_cap < 16) {
        init_cap = 16;
    }
    b->data = (char*)malloc(init_cap);
    if (b->data == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    b->len = 0;
    b->cap = init_cap;
    b->data[0] = '\0';
    return 0;
}

static void
fbuf_free(FastBuf* b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static inline void
fbuf_reset(FastBuf* b) {
    b->len = 0;
    if (b->data != NULL) {
        b->data[0] = '\0';
    }
}

static inline int
fbuf_reserve(FastBuf* b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) {
        PyErr_NoMemory();
        return -1;
    }
    size_t needed = b->len + extra + 1;
    if (needed <= b->cap) {
        return 0;
    }
    size_t ncap = b->cap;
    while (ncap < needed) {
        if (ncap > SIZE_MAX / 2) {
            ncap = needed;
            break;
        }
        ncap *= 2;
    }
    char* nd = (char*)realloc(b->data, ncap);
    if (nd == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static inline int
fbuf_append_mem(FastBuf* b, const char* s, size_t n) {
    if (fbuf_reserve(b, n) < 0) {
        return -1;
    }
    if (n > 0) {
        memcpy(b->data + b->len, s, n);
        b->len += n;
    }
    b->data[b->len] = '\0';
    return 0;
}

static inline int
fbuf_append_cstr(FastBuf* b, const char* s) {
    return fbuf_append_mem(b, s, strlen(s));
}

static inline int
fbuf_append_char(FastBuf* b, char c) {
    if (fbuf_reserve(b, 1) < 0) {
        return -1;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
    return 0;
}

static inline int
fbuf_append_u64(FastBuf* b, uint64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v);
    if (n < 0) {
        return -1;
    }
    return fbuf_append_mem(b, tmp, (size_t)n);
}

static inline int
fbuf_append_i32(FastBuf* b, int32_t v) {
    char tmp[24];
    int n = snprintf(tmp, sizeof(tmp), "%d", (int)v);
    if (n < 0) {
        return -1;
    }
    return fbuf_append_mem(b, tmp, (size_t)n);
}

static int
fbuf_append_json_str(FastBuf* b, const char* s) {
    if (s == NULL) {
        return fbuf_append_mem(b, "\"\"", 2);
    }
    if (fbuf_append_char(b, '"') < 0) {
        return -1;
    }
    const unsigned char* p = (const unsigned char*)s;
    const unsigned char* start = p;
    while (*p != '\0') {
        unsigned char c = *p;
        int needs_escape = (c < 0x20 || c == '"' || c == '\\' || c == '<' ||
                            c == '>' || c == '&');
        int is_ls_ps = (c == 0xE2 && p[1] == 0x80 &&
                        (p[2] == 0xA8 || p[2] == 0xA9));
        if (needs_escape || is_ls_ps) {
            if (p > start) {
                if (fbuf_append_mem(b, (const char*)start, (size_t)(p - start)) <
                    0) {
                    return -1;
                }
            }
            if (is_ls_ps) {
                const char* esc = (p[2] == 0xA8) ? "\\u2028" : "\\u2029";
                if (fbuf_append_mem(b, esc, 6) < 0) {
                    return -1;
                }
                p += 3;
                start = p;
                continue;
            }
            const char* esc = NULL;
            char ubuf[7];
            switch (c) {
                case '"':  esc = "\\\""; break;
                case '\\': esc = "\\\\"; break;
                case '\b': esc = "\\b";  break;
                case '\f': esc = "\\f";  break;
                case '\n': esc = "\\n";  break;
                case '\r': esc = "\\r";  break;
                case '\t': esc = "\\t";  break;
                case '<':  esc = "\\u003c"; break;
                case '>':  esc = "\\u003e"; break;
                case '&':  esc = "\\u0026"; break;
                default:
                    snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
                    esc = ubuf;
                    break;
            }
            if (fbuf_append_cstr(b, esc) < 0) {
                return -1;
            }
            p++;
            start = p;
        } else {
            p++;
        }
    }
    if (p > start) {
        if (fbuf_append_mem(b, (const char*)start, (size_t)(p - start)) < 0) {
            return -1;
        }
    }
    return fbuf_append_char(b, '"');
}

// -------- String & Path Helpers --------
static uint64_t
fnv1a_pair(const char* a, const char* b) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char* p = (const unsigned char*)a; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    h ^= 0xFFu;
    h *= 1099511628211ULL;
    for (const unsigned char* p = (const unsigned char*)b; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return telex_mix64(h);
}

static int
path_contains_prefix(const char* filepath, const char* prefix) {
    if (!prefix || prefix[0] == '\0') {
        return 0;
    }
#ifdef _WIN32
    size_t flen = strlen(filepath);
    size_t plen = strlen(prefix);
    if (flen < plen) {
        return 0;
    }
    for (size_t i = 0; i <= flen - plen; i++) {
        if (_strnicmp(filepath + i, prefix, plen) == 0) {
            return 1;
        }
    }
    return 0;
#else
    return strstr(filepath, prefix) != NULL;
#endif
}

// Evaluate compiled regex tuple (immutable PyTuple, strong-referenced across calls).
static int
eval_regex_for_code(PyCodeObject* code, PyObject* regex_tuple) {
    if (regex_tuple == NULL || !PyTuple_Check(regex_tuple)) {
        return 1;
    }
    Py_ssize_t n = PyTuple_GET_SIZE(regex_tuple);
    if (n == 0) {
        return 1;
    }
    Py_INCREF(regex_tuple);
    Py_INCREF(code);
    PyObject* filename = code->co_filename;
#if PY_VERSION_HEX >= 0x030B00F0
    PyObject* name = code->co_qualname;
#else
    PyObject* name = code->co_name;
#endif
    int matched = 0;
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject* pat = PyTuple_GET_ITEM(regex_tuple, i);
        if (pat == NULL) {
            continue;
        }
        Py_INCREF(pat);
        if (name != NULL) {
            PyObject* res = PyObject_CallMethod(pat, "search", "O", name);
            if (res != NULL) {
                matched = (res != Py_None);
                Py_DECREF(res);
                if (matched) {
                    Py_DECREF(pat);
                    break;
                }
            } else {
                PyErr_Clear();
            }
        }
        if (filename != NULL) {
            PyObject* res = PyObject_CallMethod(pat, "search", "O", filename);
            if (res != NULL) {
                matched = (res != Py_None);
                Py_DECREF(res);
                if (matched) {
                    Py_DECREF(pat);
                    break;
                }
            } else {
                PyErr_Clear();
            }
        }
        Py_DECREF(pat);
    }
    Py_DECREF(code);
    Py_DECREF(regex_tuple);
    return matched;
}

// -------- Lifecycle (GC-safe detach + OOM-safe clear) --------
static void
release_store_tables(FastStackStore* s) {
    // Detach ALL Python-ref-bearing tables BEFORE calling Py_XDECREF so that
    // any re-entrant GC traverse triggered by a weakref/__del__ sees NULL.
    CodeEntry* old_code_tab = s->code_tab;
    size_t old_code_cap = s->code_cap;
    s->code_tab = NULL;
    s->code_cap = 0;
    s->code_mask = 0;
    s->code_cnt = 0;

    TidEntry* old_tid_tab = s->tid_tab;
    size_t old_tid_cap = s->tid_cap;
    s->tid_tab = NULL;
    s->tid_cap = 0;
    s->tid_mask = 0;
    s->tid_cnt = 0;

    LabelEntry* old_label_tab = s->label_tab;
    size_t old_label_cap = s->label_cap;
    s->label_tab = NULL;
    s->label_cap = 0;
    s->label_mask = 0;
    s->label_cnt = 0;
    free(s->label_by_id);
    s->label_by_id = NULL;
    s->label_by_id_cap = 0;

    char** old_tnames = s->thread_names;
    size_t old_tnames_cnt = s->thread_names_cnt;
    s->thread_names = NULL;
    s->thread_names_cnt = 0;
    s->thread_names_cap = 0;

    free(s->nodes);
    s->nodes = NULL;
    s->node_cnt = 0;
    s->node_cap = 0;
    free(s->edges);
    s->edges = NULL;
    s->edge_cap = 0;
    s->edge_mask = 0;
    s->edge_cnt = 0;
    free(s->sc_tab);
    s->sc_tab = NULL;
    s->sc_cap = 0;
    s->sc_mask = 0;
    s->sc_cnt = 0;
    free(s->sc_arena);
    s->sc_arena = NULL;
    s->sc_arena_used = 0;
    s->sc_arena_cap = 0;

    // Now safely free C strings and Py_XDECREF detached Python objects
    if (old_label_tab != NULL) {
        for (size_t i = 0; i < old_label_cap; i++) {
            free(old_label_tab[i].filename);
            free(old_label_tab[i].name);
        }
        free(old_label_tab);
    }
    if (old_tnames != NULL) {
        for (size_t i = 0; i < old_tnames_cnt; i++) {
            free(old_tnames[i]);
        }
        free(old_tnames);
    }
    if (old_code_tab != NULL) {
        for (size_t i = 0; i < old_code_cap; i++) {
            Py_XDECREF(old_code_tab[i].code);
        }
        free(old_code_tab);
    }
    if (old_tid_tab != NULL) {
        for (size_t i = 0; i < old_tid_cap; i++) {
            Py_XDECREF(old_tid_tab[i].tid_pylong);
            Py_XDECREF(old_tid_tab[i].thread_weakref);
        }
        free(old_tid_tab);
    }
}

static int
init_store_tables(FastStackStore* s) {
    memset(s, 0, sizeof(*s));

    s->label_cap = 1024;
    s->label_mask = s->label_cap - 1;
    s->label_tab = (LabelEntry*)calloc(s->label_cap, sizeof(LabelEntry));

    s->label_by_id_cap = 1024;
    s->label_by_id =
        (LabelEntry**)calloc(s->label_by_id_cap, sizeof(LabelEntry*));

    s->code_cap = 1024;
    s->code_mask = s->code_cap - 1;
    s->code_tab = (CodeEntry*)calloc(s->code_cap, sizeof(CodeEntry));

    s->tid_cap = 256;
    s->tid_mask = s->tid_cap - 1;
    s->tid_tab = (TidEntry*)calloc(s->tid_cap, sizeof(TidEntry));

    s->thread_names_cap = 64;
    s->thread_names = (char**)calloc(s->thread_names_cap, sizeof(char*));
    if (s->thread_names != NULL) {
        s->thread_names[0] = (char*)malloc(sizeof("MainThread"));
        if (s->thread_names[0] != NULL) {
            memcpy(s->thread_names[0], "MainThread", sizeof("MainThread"));
            s->thread_names_cnt = 1;
        }
    }

    s->node_cap = 4096;
    s->node_cnt = 1;  // node 0 is root
    s->nodes = (TrieNode*)calloc(s->node_cap, sizeof(TrieNode));

    s->edge_cap = 8192;
    s->edge_mask = s->edge_cap - 1;
    s->edges = (EdgeSlot*)calloc(s->edge_cap, sizeof(EdgeSlot));

    s->sc_cap = 4096;
    s->sc_mask = s->sc_cap - 1;
    s->sc_tab = (StackCacheSlot*)calloc(s->sc_cap, sizeof(StackCacheSlot));

    s->sc_arena_cap = 65536;
    s->sc_arena = (uint64_t*)malloc(s->sc_arena_cap * sizeof(uint64_t));

    s->cache_epoch = 1;
    s->regex_epoch = 1;

    if (!s->label_tab || !s->label_by_id || !s->code_tab || !s->tid_tab ||
        !s->thread_names || s->thread_names_cnt != 1 || !s->nodes ||
        !s->edges || !s->sc_tab || !s->sc_arena) {
        release_store_tables(s);
        PyErr_NoMemory();
        return -1;
    }
    return 0;
}

FastStackStore*
fast_store_new(void) {
    FastStackStore* s = (FastStackStore*)calloc(1, sizeof(FastStackStore));
    if (s == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    if (init_store_tables(s) < 0) {
        free(s);
        return NULL;
    }
    return s;
}

void
fast_store_free(FastStackStore* store) {
    if (store == NULL) {
        return;
    }
    release_store_tables(store);
    free(store);
}

int
fast_store_clear(FastStackStore* store) {
    if (store == NULL) {
        return 0;
    }
    // Allocate replacement tables BEFORE releasing existing ones (OOM-safe!)
    FastStackStore fresh;
    if (init_store_tables(&fresh) < 0) {
        return -1;
    }
    // Advance epochs monotonically so no in-flight FastSampleConfig can match
    fresh.cache_epoch = store->cache_epoch + 1;
    if (fresh.cache_epoch == 0) {
        fresh.cache_epoch = 1;
    }
    fresh.regex_epoch = (uint16_t)(store->regex_epoch + 1);
    if (fresh.regex_epoch == 0) {
        fresh.regex_epoch = 1;
    }
    FastStackStore old = *store;
    *store = fresh;
    release_store_tables(&old);
    return 0;
}

int
fast_store_traverse(FastStackStore* store, visitproc visit, void* arg) {
    if (store == NULL) {
        return 0;
    }
    if (store->code_tab != NULL) {
        for (size_t i = 0; i < store->code_cap; i++) {
            Py_VISIT(store->code_tab[i].code);
        }
    }
    if (store->tid_tab != NULL) {
        for (size_t i = 0; i < store->tid_cap; i++) {
            Py_VISIT(store->tid_tab[i].tid_pylong);
            Py_VISIT(store->tid_tab[i].thread_weakref);
        }
    }
    return 0;
}

void
fast_store_invalidate_stack_cache(FastStackStore* store) {
    if (store == NULL || store->sc_tab == NULL) {
        return;
    }
    // Reclaim L2 cache slots and arena completely (rarely called from setters)
    memset(store->sc_tab, 0, store->sc_cap * sizeof(StackCacheSlot));
    store->sc_cnt = 0;
    store->sc_arena_used = 0;
    if (store->tid_tab != NULL) {
        for (size_t i = 0; i < store->tid_cap; i++) {
            store->tid_tab[i].last_epoch = 0;
        }
    }
    store->cache_epoch++;
    if (store->cache_epoch == 0) {
        store->cache_epoch = 1;
    }
}

void
fast_store_invalidate_regex(FastStackStore* store) {
    if (store == NULL) {
        return;
    }
    store->regex_epoch++;
    if (store->regex_epoch == 0) {
        if (store->code_tab != NULL) {
            for (size_t i = 0; i < store->code_cap; i++) {
                store->code_tab[i].regex_epoch = 0;
            }
        }
        store->regex_epoch = 1;
    }
    fast_store_invalidate_stack_cache(store);
}

// -------- LabelTable: Deduplicate (filename, name) -> label_id --------
static int
label_tab_grow(FastStackStore* s) {
    if (s->label_cap >= TELEX_MAX_TABLE_CAP) {
        PyErr_NoMemory();
        return -1;
    }
    size_t ncap = s->label_cap * 2;
    size_t nmask = ncap - 1;
    LabelEntry* nt = (LabelEntry*)calloc(ncap, sizeof(LabelEntry));
    if (nt == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (size_t i = 0; i < s->label_cap; i++) {
        if (s->label_tab[i].label_id != 0) {
            size_t idx = (size_t)(s->label_tab[i].hash & nmask);
            while (nt[idx].label_id != 0) {
                idx = (idx + 1) & nmask;
            }
            nt[idx] = s->label_tab[i];
            s->label_by_id[nt[idx].label_id] = &nt[idx];
        }
    }
    free(s->label_tab);
    s->label_tab = nt;
    s->label_cap = ncap;
    s->label_mask = nmask;
    return 0;
}

static uint32_t
intern_label(FastStackStore* s, const char* filename, const char* name) {
    uint64_t h = fnv1a_pair(filename, name);
    size_t idx = (size_t)(h & s->label_mask);
    while (s->label_tab[idx].label_id != 0) {
        LabelEntry* le = &s->label_tab[idx];
        if (le->hash == h && strcmp(le->filename, filename) == 0 &&
            strcmp(le->name, name) == 0) {
            return le->label_id;
        }
        idx = (idx + 1) & s->label_mask;
    }

    if ((s->label_cnt + 1) * 10 >= s->label_cap * 7) {
        if (label_tab_grow(s) < 0) {
            return 0;
        }
        idx = (size_t)(h & s->label_mask);
        while (s->label_tab[idx].label_id != 0) {
            idx = (idx + 1) & s->label_mask;
        }
    }

    uint32_t new_id = (uint32_t)(s->label_cnt + 1);
    if ((size_t)new_id >= s->label_by_id_cap) {
        if (s->label_by_id_cap >= TELEX_MAX_TABLE_CAP) {
            PyErr_NoMemory();
            return 0;
        }
        size_t ncap = s->label_by_id_cap * 2;
        LabelEntry** nb =
            (LabelEntry**)realloc(s->label_by_id, ncap * sizeof(LabelEntry*));
        if (nb == NULL) {
            PyErr_NoMemory();
            return 0;
        }
        s->label_by_id = nb;
        s->label_by_id_cap = ncap;
    }

    size_t flen = strlen(filename);
    size_t nlen = strlen(name);
    char* fcopy = (char*)malloc(flen + 1);
    char* ncopy = (char*)malloc(nlen + 1);
    if (fcopy == NULL || ncopy == NULL) {
        free(fcopy);
        free(ncopy);
        PyErr_NoMemory();
        return 0;
    }
    memcpy(fcopy, filename, flen + 1);
    memcpy(ncopy, name, nlen + 1);

    LabelEntry* slot = &s->label_tab[idx];
    slot->filename = fcopy;
    slot->name = ncopy;
    slot->hash = h;
    slot->label_id = new_id;
    s->label_by_id[new_id] = slot;
    s->label_cnt = new_id;
    return new_id;
}

// -------- CodeTable Operations (Callback-Safe: never holds ptr across Python) --------
static int
code_tab_grow(FastStackStore* s) {
    if (s->code_cap >= TELEX_MAX_TABLE_CAP) {
        PyErr_NoMemory();
        return -1;
    }
    size_t ncap = s->code_cap * 2;
    size_t nmask = ncap - 1;
    CodeEntry* nt = (CodeEntry*)calloc(ncap, sizeof(CodeEntry));
    if (nt == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (size_t i = 0; i < s->code_cap; i++) {
        if (s->code_tab[i].code != NULL) {
            size_t idx = (size_t)(telex_mix64((uintptr_t)s->code_tab[i].code) &
                                  nmask);
            while (nt[idx].code != NULL) {
                idx = (idx + 1) & nmask;
            }
            nt[idx] = s->code_tab[i];
        }
    }
    free(s->code_tab);
    s->code_tab = nt;
    s->code_cap = ncap;
    s->code_mask = nmask;
    return 0;
}

// Resolve PyCodeObject* -> copies metadata into *out_info (never returns dangling table ptr).
static int
intern_code_copy(FastStackStore* s,
                 const FastSampleConfig* cfg,
                 PyCodeObject* code,
                 CodeEntry* out_info) {
    size_t idx = (size_t)(telex_mix64((uintptr_t)code) & s->code_mask);
    while (s->code_tab[idx].code != NULL) {
        if (s->code_tab[idx].code == code) {
            if (cfg->require_regex &&
                s->code_tab[idx].regex_epoch != cfg->regex_epoch) {
                // Run Python regex BEFORE mutating slot, then re-probe in case
                // table grew or regex_epoch changed during callback!
                int matched = eval_regex_for_code(code, cfg->regex_tuple);
                size_t ridx =
                    (size_t)(telex_mix64((uintptr_t)code) & s->code_mask);
                while (s->code_tab[ridx].code != NULL &&
                       s->code_tab[ridx].code != code) {
                    ridx = (ridx + 1) & s->code_mask;
                }
                if (s->code_tab[ridx].code == code) {
                    if (s->regex_epoch == cfg->regex_epoch) {
                        if (matched) {
                            s->code_tab[ridx].flags |= CODE_FLAG_REGEX_MATCH;
                        } else {
                            s->code_tab[ridx].flags &=
                                (uint16_t)~CODE_FLAG_REGEX_MATCH;
                        }
                        s->code_tab[ridx].regex_epoch = cfg->regex_epoch;
                        *out_info = s->code_tab[ridx];
                    } else {
                        // Config changed before/during callback: do NOT stamp
                        // stale cfg->regex_tuple result into the new epoch!
                        *out_info = s->code_tab[ridx];
                        if (matched) {
                            out_info->flags |= CODE_FLAG_REGEX_MATCH;
                        } else {
                            out_info->flags &=
                                (uint16_t)~CODE_FLAG_REGEX_MATCH;
                        }
                    }
                    return 0;
                }
                // Fall through if store was cleared concurrently
                break;
            }
            *out_info = s->code_tab[idx];
            return 0;
        }
        idx = (idx + 1) & s->code_mask;
    }

    // Evaluate Python regex BEFORE mutating code_tab (zero dangling slot refs!)
    int regex_matched = 0;
    if (cfg->require_regex) {
        regex_matched = eval_regex_for_code(code, cfg->regex_tuple);
    }

    const char* fn =
        code->co_filename ? PyUnicode_AsUTF8(code->co_filename) : NULL;
#if PY_VERSION_HEX >= 0x030B00F0
    PyObject* name_obj = code->co_qualname;
#else
    PyObject* name_obj = code->co_name;
#endif
    const char* nm = name_obj ? PyUnicode_AsUTF8(name_obj) : NULL;
    if (PyErr_Occurred()) {
        PyErr_Clear();
    }
    const char* safe_fn = fn ? fn : "<unknown>";
    const char* safe_nm = nm ? nm : "<unknown>";

    uint32_t label_id = intern_label(s, safe_fn, safe_nm);
    if (label_id == 0) {
        return -1;
    }

    if ((s->code_cnt + 1) * 10 >= s->code_cap * 7) {
        if (code_tab_grow(s) < 0) {
            return -1;
        }
    }

    // Re-probe after regex/label_tab (in case same code was inserted re-entrantly)
    idx = (size_t)(telex_mix64((uintptr_t)code) & s->code_mask);
    while (s->code_tab[idx].code != NULL) {
        if (s->code_tab[idx].code == code) {
            if (cfg->require_regex) {
                if (s->regex_epoch == cfg->regex_epoch) {
                    if (regex_matched) {
                        s->code_tab[idx].flags |= CODE_FLAG_REGEX_MATCH;
                    } else {
                        s->code_tab[idx].flags &=
                            (uint16_t)~CODE_FLAG_REGEX_MATCH;
                    }
                    s->code_tab[idx].regex_epoch = cfg->regex_epoch;
                    *out_info = s->code_tab[idx];
                } else {
                    *out_info = s->code_tab[idx];
                    if (regex_matched) {
                        out_info->flags |= CODE_FLAG_REGEX_MATCH;
                    } else {
                        out_info->flags &= (uint16_t)~CODE_FLAG_REGEX_MATCH;
                    }
                }
            } else {
                *out_info = s->code_tab[idx];
            }
            return 0;
        }
        idx = (idx + 1) & s->code_mask;
    }

    uint16_t flags = 0;
    if (fn != NULL) {
        if (strstr(fn, "site-packages/") != NULL ||
            strstr(fn, "site-packages\\") != NULL ||
            path_contains_prefix(fn, cfg->std_path) ||
            (cfg->std_realpath != NULL &&
             path_contains_prefix(fn, cfg->std_realpath))) {
            flags |= CODE_FLAG_STDLIB_OR_3P;
        }
        if (strstr(fn, "/site-packages/telex") != NULL ||
            strstr(fn, "\\site-packages\\telex") != NULL ||
            strstr(fn, "/bin/telex") != NULL ||
            strstr(fn, "\\bin\\telex") != NULL) {
            flags |= CODE_FLAG_SELF;
        }
        if (strncmp(fn, "<frozen", 7) == 0) {
            flags |= CODE_FLAG_FROZEN;
        }
    }

    // Only persist regex_epoch into code_tab if store->regex_epoch still
    // matches the snapshotted cfg->regex_epoch; otherwise store epoch 0 so
    // the next sample under the new regex config will re-evaluate cleanly.
    uint16_t slot_re_epoch = 0;
    uint16_t slot_flags = flags;
    if (cfg->require_regex && s->regex_epoch == cfg->regex_epoch) {
        slot_re_epoch = cfg->regex_epoch;
        if (regex_matched) {
            slot_flags |= CODE_FLAG_REGEX_MATCH;
        }
    }

    Py_INCREF(code);
    CodeEntry* slot = &s->code_tab[idx];
    slot->code = code;
    slot->label_id = label_id;
    slot->flags = slot_flags;
    slot->regex_epoch = slot_re_epoch;
    slot->firstlineno = code->co_firstlineno;
    s->code_cnt++;

    *out_info = *slot;
    if (cfg->require_regex) {
        if (regex_matched) {
            out_info->flags |= CODE_FLAG_REGEX_MATCH;
        } else {
            out_info->flags &= (uint16_t)~CODE_FLAG_REGEX_MATCH;
        }
    }
    return 0;
}

// -------- TidTable & O(1) Recycled-TID-Safe Thread Resolution --------
static int
tid_tab_grow(FastStackStore* s) {
    if (s->tid_cap >= TELEX_MAX_TABLE_CAP) {
        PyErr_NoMemory();
        return -1;
    }
    size_t ncap = s->tid_cap * 2;
    size_t nmask = ncap - 1;
    TidEntry* nt = (TidEntry*)calloc(ncap, sizeof(TidEntry));
    if (nt == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (size_t i = 0; i < s->tid_cap; i++) {
        if (s->tid_tab[i].occupied) {
            size_t idx =
                (size_t)(telex_mix64((uint64_t)s->tid_tab[i].tid) & nmask);
            while (nt[idx].occupied) {
                idx = (idx + 1) & nmask;
            }
            nt[idx] = s->tid_tab[i];
        }
    }
    free(s->tid_tab);
    s->tid_tab = nt;
    s->tid_cap = ncap;
    s->tid_mask = nmask;
    return 0;
}

static uint32_t
intern_thread_name(FastStackStore* s, const char* name) {
    for (size_t i = 0; i < s->thread_names_cnt; i++) {
        if (strcmp(s->thread_names[i], name) == 0) {
            return (uint32_t)i;
        }
    }
    if (s->thread_names_cnt >= s->thread_names_cap) {
        if (s->thread_names_cap >= TELEX_MAX_TABLE_CAP) {
            PyErr_NoMemory();
            return UINT32_MAX;
        }
        size_t ncap = s->thread_names_cap * 2;
        char** nn = (char**)realloc(s->thread_names, ncap * sizeof(char*));
        if (nn == NULL) {
            PyErr_NoMemory();
            return UINT32_MAX;
        }
        s->thread_names = nn;
        s->thread_names_cap = ncap;
    }
    size_t len = strlen(name);
    char* copy = (char*)malloc(len + 1);
    if (copy == NULL) {
        PyErr_NoMemory();
        return UINT32_MAX;
    }
    memcpy(copy, name, len + 1);
    uint32_t id = (uint32_t)s->thread_names_cnt++;
    s->thread_names[id] = copy;
    return id;
}

// Resolve thread name safely (holding strong ref on thread across PyObject calls).
// Also creates an ABA-proof weakref to the Thread object in *out_weakref (new ref or NULL).
static uint32_t
resolve_thread_name_id(FastStackStore* s,
                       const FastSampleConfig* cfg,
                       unsigned long tid,
                       int is_main_thread,
                       PyObject** out_weakref) {
    *out_weakref = NULL;
    if (is_main_thread) {
        return 0;  // "MainThread"
    }
    PyObject* tid_obj = PyLong_FromUnsignedLong(tid);
    if (tid_obj == NULL) {
        PyErr_Clear();
        return UINT32_MAX;
    }
    PyObject* thread = NULL;  // Strong ref once acquired
    if (cfg->active_dict != NULL && PyDict_Check(cfg->active_dict)) {
        PyObject* borrowed = PyDict_GetItem(cfg->active_dict, tid_obj);
        if (borrowed != NULL) {
            Py_INCREF(borrowed);
            thread = borrowed;
        }
    }
    if (thread == NULL && cfg->limbo_dict != NULL &&
        PyDict_Check(cfg->limbo_dict)) {
        // Snapshot limbo values first so Python calls cannot mutate dict mid-iteration
        PyObject* vals = PyDict_Values(cfg->limbo_dict);
        if (vals != NULL) {
            Py_ssize_t nvals = PyList_GET_SIZE(vals);
            for (Py_ssize_t i = 0; i < nvals; i++) {
                PyObject* v = PyList_GET_ITEM(vals, i);
                Py_INCREF(v);
                PyObject* ident = PyObject_GetAttrString(v, "_ident");
                if (ident != NULL) {
                    int eq = PyObject_RichCompareBool(ident, tid_obj, Py_EQ);
                    Py_DECREF(ident);
                    if (eq == 1) {
                        thread = v;  // Transfer strong ref
                        break;
                    }
                    if (eq < 0) {
                        PyErr_Clear();
                    }
                } else {
                    PyErr_Clear();
                }
                Py_DECREF(v);
            }
            Py_DECREF(vals);
        } else {
            PyErr_Clear();
        }
    }
    Py_DECREF(tid_obj);

    if (thread == NULL) {
        return UINT32_MAX;  // Thread exited concurrently -> skip safely
    }

    PyObject* wr = PyWeakref_NewRef(thread, NULL);
    if (wr == NULL) {
        PyErr_Clear();  // Custom non-weakrefable Thread subclass -> stays NULL (cold path)
    }

    PyObject* name_obj = PyObject_GetAttrString(thread, "_name");
    Py_DECREF(thread);
    if (name_obj == NULL) {
        Py_XDECREF(wr);
        PyErr_Clear();
        return UINT32_MAX;
    }
    const char* name_cstr = PyUnicode_AsUTF8(name_obj);
    uint32_t name_id = UINT32_MAX;
    if (name_cstr != NULL) {
        name_id = intern_thread_name(s, name_cstr);
    } else {
        PyErr_Clear();
    }
    Py_DECREF(name_obj);
    if (name_id == UINT32_MAX) {
        Py_XDECREF(wr);
        return UINT32_MAX;
    }
    *out_weakref = wr;  // Transfer strong ref to caller
    return name_id;
}

static TidEntry*
find_tid_entry(FastStackStore* s, unsigned long tid) {
    size_t idx = (size_t)(telex_mix64((uint64_t)tid) & s->tid_mask);
    while (s->tid_tab[idx].occupied) {
        if (s->tid_tab[idx].tid == tid) {
            return &s->tid_tab[idx];
        }
        idx = (idx + 1) & s->tid_mask;
    }
    return NULL;
}

// Create or refresh TidEntry on the cold path (safe to invoke Python).
static int
ensure_tid_entry_cold(FastStackStore* s,
                      const FastSampleConfig* cfg,
                      unsigned long tid,
                      int is_main_thread,
                      uint32_t* out_name_id,
                      int* out_skipped) {
    *out_skipped = 0;
    PyObject* new_wr = NULL;
    uint32_t name_id =
        resolve_thread_name_id(s, cfg, tid, is_main_thread, &new_wr);
    if (name_id == UINT32_MAX) {
        Py_XDECREF(new_wr);
        if (PyErr_Occurred()) {
            return -1;
        }
        *out_skipped = 1;
        return 0;
    }

    TidEntry* existing = find_tid_entry(s, tid);
    if (existing != NULL) {
        if (existing->name_id != name_id ||
            existing->thread_weakref != new_wr) {
            existing->name_id = name_id;
            Py_XSETREF(existing->thread_weakref, new_wr);
            existing->last_epoch = 0;  // Invalidate stale L1 on recycled tid
        } else {
            Py_XDECREF(new_wr);
        }
        *out_name_id = name_id;
        return 0;
    }

    if ((s->tid_cnt + 1) * 10 >= s->tid_cap * 7) {
        if (tid_tab_grow(s) < 0) {
            Py_XDECREF(new_wr);
            return -1;
        }
    }

    PyObject* tid_pylong = PyLong_FromUnsignedLong(tid);
    if (tid_pylong == NULL) {
        Py_XDECREF(new_wr);
        return -1;
    }

    size_t idx = (size_t)(telex_mix64((uint64_t)tid) & s->tid_mask);
    while (s->tid_tab[idx].occupied) {
        if (s->tid_tab[idx].tid == tid) {
            Py_DECREF(tid_pylong);
            s->tid_tab[idx].name_id = name_id;
            Py_XSETREF(s->tid_tab[idx].thread_weakref, new_wr);
            s->tid_tab[idx].last_epoch = 0;
            *out_name_id = name_id;
            return 0;
        }
        idx = (idx + 1) & s->tid_mask;
    }

    TidEntry* e = &s->tid_tab[idx];
    e->tid = tid;
    e->occupied = 1;
    e->name_id = name_id;
    e->tid_pylong = tid_pylong;
    e->thread_weakref = new_wr;  // Ownership transferred
    e->last_epoch = 0;
    s->tid_cnt++;
    *out_name_id = name_id;
    return 0;
}

// -------- FastTrie Operations --------
static int
edge_tab_grow(FastStackStore* s) {
    if (s->edge_cap >= TELEX_MAX_TRIE_CAP) {
        PyErr_NoMemory();
        return -1;
    }
    uint32_t ncap = s->edge_cap * 2;
    uint32_t nmask = ncap - 1;
    EdgeSlot* nt = (EdgeSlot*)calloc(ncap, sizeof(EdgeSlot));
    if (nt == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (uint32_t i = 0; i < s->edge_cap; i++) {
        if (s->edges[i].child != 0) {
            uint64_t h = telex_mix64(
                s->edges[i].frame_key ^
                ((uint64_t)s->edges[i].parent * 0x9e3779b97f4a7c15ULL));
            uint32_t idx = (uint32_t)(h & nmask);
            while (nt[idx].child != 0) {
                idx = (idx + 1) & nmask;
            }
            nt[idx] = s->edges[i];
        }
    }
    free(s->edges);
    s->edges = nt;
    s->edge_cap = ncap;
    s->edge_mask = nmask;
    return 0;
}

static uint32_t
trie_step(FastStackStore* s, uint32_t parent, uint64_t key) {
    uint64_t h = telex_mix64(key ^ ((uint64_t)parent * 0x9e3779b97f4a7c15ULL));
    uint32_t idx = (uint32_t)(h & s->edge_mask);
    while (1) {
        EdgeSlot* e = &s->edges[idx];
        if (e->child == 0) {
            if ((s->edge_cnt + 1) * 10 >= s->edge_cap * 7) {
                if (edge_tab_grow(s) < 0) {
                    return 0;
                }
                idx = (uint32_t)(h & s->edge_mask);
                while (s->edges[idx].child != 0) {
                    idx = (idx + 1) & s->edge_mask;
                }
                e = &s->edges[idx];
            }
            if (s->node_cnt >= s->node_cap) {
                if (s->node_cap >= TELEX_MAX_TRIE_CAP) {
                    PyErr_NoMemory();
                    return 0;
                }
                uint32_t ncap = s->node_cap * 2;
                TrieNode* nn =
                    (TrieNode*)realloc(s->nodes, ncap * sizeof(TrieNode));
                if (nn == NULL) {
                    PyErr_NoMemory();
                    return 0;
                }
                s->nodes = nn;
                s->node_cap = ncap;
            }
            uint32_t nid = s->node_cnt++;
            TrieNode* node = &s->nodes[nid];
            node->frame_key = key;
            node->parent = parent;
            node->first_child = 0;
            node->next_sibling = 0;
            node->cnt = 0;
            node->acc_cnt = 0;
            e->parent = parent;
            e->frame_key = key;
            e->child = nid;
            s->edge_cnt++;
            return nid;
        }
        if (e->parent == parent && e->frame_key == key) {
            return e->child;
        }
        idx = (idx + 1) & s->edge_mask;
    }
}

// -------- L2 Complete-Stack Cache --------
static int
sc_tab_grow(FastStackStore* s) {
    if (s->sc_cap >= TELEX_MAX_TABLE_CAP) {
        PyErr_NoMemory();
        return -1;
    }
    size_t ncap = s->sc_cap * 2;
    size_t nmask = ncap - 1;
    StackCacheSlot* nt = (StackCacheSlot*)calloc(ncap, sizeof(StackCacheSlot));
    if (nt == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    size_t live = 0;
    for (size_t i = 0; i < s->sc_cap; i++) {
        if (s->sc_tab[i].hash != 0 && s->sc_tab[i].epoch == s->cache_epoch) {
            size_t idx = (size_t)(s->sc_tab[i].hash & nmask);
            while (nt[idx].hash != 0) {
                idx = (idx + 1) & nmask;
            }
            nt[idx] = s->sc_tab[i];
            live++;
        }
    }
    free(s->sc_tab);
    s->sc_tab = nt;
    s->sc_cap = ncap;
    s->sc_mask = nmask;
    s->sc_cnt = live;
    return 0;
}

static inline uint64_t
make_sc_hash(uint64_t stack_hash, uint32_t name_id) {
    return telex_mix64(stack_hash ^
                       ((uint64_t)name_id * 0x9e3779b97f4a7c15ULL)) |
           1ULL;
}

// -------- Pure-C Fast Path (ZERO Python callbacks, ZERO GIL release!) --------
int
fast_store_try_record_fast(FastStackStore* store,
                           const FastSampleConfig* cfg,
                           unsigned long tid,
                           int is_main_thread,
                           const uint64_t* raw_words,
                           int depth,
                           uint64_t stack_hash) {
    if (store == NULL || store->nodes == NULL || depth <= 0) {
        return 1;  // Nothing to record
    }

    TidEntry* tentry = find_tid_entry(store, tid);
    if (tentry == NULL) {
        return 0;  // Cold miss: new thread
    }

    if (is_main_thread) {
        if (tentry->name_id != 0) {
            return 0;  // Main thread name mismatch -> cold refresh
        }
    } else {
        // O(1) ABA-proof check for OS tid recycling / Thread object replacement
        if (cfg->active_dict == NULL || tentry->tid_pylong == NULL ||
            tentry->thread_weakref == NULL) {
            return 0;
        }
        PyObject* cur_th = PyDict_GetItem(cfg->active_dict, tentry->tid_pylong);
        if (cur_th == NULL) {
            return 0;
        }
#if PY_VERSION_HEX >= 0x030D0000
        PyObject* wr_target = NULL;
        int wr_rc = PyWeakref_GetRef(tentry->thread_weakref, &wr_target);
        if (wr_rc <= 0) {
            if (wr_rc < 0) {
                PyErr_Clear();
            }
            return 0;  // Thread died (weakref cleared) -> cold refresh
        }
        int same_thread = (wr_target == cur_th);
        Py_DECREF(wr_target);
        if (!same_thread) {
            return 0;
        }
#else
        if (PyWeakref_GET_OBJECT(tentry->thread_weakref) != cur_th) {
            return 0;  // Thread died or replaced (ABA-immune!) -> cold refresh
        }
#endif
    }

    int raw_len = cfg->tree_mode ? (2 * depth) : depth;
    uint32_t name_id = tentry->name_id;
    uint64_t hash = make_sc_hash(stack_hash, name_id);

    // L1 Per-Thread Last-Stack Check
    if (tentry->last_epoch == store->cache_epoch &&
        tentry->last_hash == hash && tentry->last_len == (uint16_t)raw_len &&
        memcmp(store->sc_arena + tentry->last_off,
               raw_words,
               (size_t)raw_len * sizeof(uint64_t)) == 0) {
        if (tentry->last_leaf != 0) {
            store->nodes[tentry->last_leaf].cnt++;
        }
        return 1;
    }

    // L2 Global Complete-Stack Cache (keyed by name_id + raw_words)
    size_t idx = (size_t)(hash & store->sc_mask);
    while (1) {
        StackCacheSlot* slot = &store->sc_tab[idx];
        if (slot->hash == 0) {
            return 0;  // Cache miss -> defer to cold path
        }
        if (slot->epoch == store->cache_epoch && slot->hash == hash &&
            slot->name_id == name_id && slot->len == (uint16_t)raw_len &&
            memcmp(store->sc_arena + slot->arena_off,
                   raw_words,
                   (size_t)raw_len * sizeof(uint64_t)) == 0) {
            if (slot->leaf_id != 0) {
                store->nodes[slot->leaf_id].cnt++;
            }
            // Refresh L1
            tentry->last_hash = hash;
            tentry->last_off = slot->arena_off;
            tentry->last_leaf = slot->leaf_id;
            tentry->last_len = slot->len;
            tentry->last_epoch = store->cache_epoch;
            return 1;
        }
        idx = (idx + 1) & store->sc_mask;
    }
}

// -------- Cold Path (runs AFTER PyThreadState traversal completes) --------
int
fast_store_record_cold(FastStackStore* store,
                       const FastSampleConfig* cfg,
                       unsigned long tid,
                       int is_main_thread,
                       const uint64_t* raw_words,
                       int depth,
                       int pos_is_instroff,
                       uint64_t stack_hash) {
    if (store == NULL || store->nodes == NULL || depth <= 0) {
        return 0;
    }

    uint32_t name_id = 0;
    int skipped = 0;
    if (ensure_tid_entry_cold(
            store, cfg, tid, is_main_thread, &name_id, &skipped) < 0) {
        return -1;
    }
    if (skipped) {
        return 0;
    }

    int raw_len = cfg->tree_mode ? (2 * depth) : depth;
    uint64_t hash = make_sc_hash(stack_hash, name_id);

    // Re-check L2 cache only if store->cache_epoch still matches cfg->cache_epoch
    // (snapshotted in build_sample_config() across the whole sample & cold_q).
    if (store->cache_epoch == cfg->cache_epoch) {
        size_t check_idx = (size_t)(hash & store->sc_mask);
        while (store->sc_tab[check_idx].hash != 0) {
            StackCacheSlot* slot = &store->sc_tab[check_idx];
            if (slot->epoch == cfg->cache_epoch && slot->hash == hash &&
                slot->name_id == name_id && slot->len == (uint16_t)raw_len &&
                memcmp(store->sc_arena + slot->arena_off,
                       raw_words,
                       (size_t)raw_len * sizeof(uint64_t)) == 0) {
                if (slot->leaf_id != 0) {
                    store->nodes[slot->leaf_id].cnt++;
                }
                TidEntry* te = find_tid_entry(store, tid);
                if (te != NULL) {
                    te->last_hash = hash;
                    te->last_off = slot->arena_off;
                    te->last_leaf = slot->leaf_id;
                    te->last_len = slot->len;
                    te->last_epoch = cfg->cache_epoch;
                }
                return 0;
            }
            check_idx = (check_idx + 1) & store->sc_mask;
        }
    }

    // Intern all code objects bottom-to-top and build Trie path
    uint32_t tnode =
        trie_step(store, 0, FRAME_KEY_THREAD_BIT | (uint64_t)name_id);
    if (tnode == 0) {
        return -1;
    }
    uint32_t cur = tnode;
    int kept = 0;

    for (int i = depth - 1; i >= 0; i--) {
        PyCodeObject* code;
        uint32_t pos_val = 0;
        if (cfg->tree_mode) {
            code = (PyCodeObject*)(uintptr_t)raw_words[2 * i];
            pos_val = (uint32_t)raw_words[2 * i + 1];
        } else {
            code = (PyCodeObject*)(uintptr_t)raw_words[i];
        }
        CodeEntry info;
        if (intern_code_copy(store, cfg, code, &info) < 0) {
            return -1;
        }
        if ((info.flags & cfg->skip_mask) != 0) {
            continue;
        }
        if (cfg->require_regex && !(info.flags & CODE_FLAG_REGEX_MATCH)) {
            continue;
        }
        int lineno = info.firstlineno;
        if (cfg->tree_mode) {
            lineno = pos_is_instroff ? telex_instroff_to_lineno(code, pos_val)
                                     : (int)pos_val;
        }
        uint64_t fkey = ((uint64_t)info.label_id << 32) |
                        (uint32_t)(lineno >= 0 ? lineno : 0);
        cur = trie_step(store, cur, fkey);
        if (cur == 0) {
            return -1;
        }
        kept++;
    }

    uint32_t leaf_id = (kept > 0) ? cur : 0;
    if (leaf_id != 0) {
        store->nodes[leaf_id].cnt++;
    }

    // Populate L2 StackCache and L1 TidEntry ONLY if config epoch is unchanged
    // since build_sample_config() and within memory safety caps.
    if (store->cache_epoch == cfg->cache_epoch &&
        store->sc_cnt < TELEX_MAX_CACHED_STACKS &&
        store->sc_arena_used + (size_t)raw_len <= TELEX_MAX_SC_ARENA_WORDS) {
        if ((store->sc_cnt + 1) * 10 >= store->sc_cap * 7) {
            if (sc_tab_grow(store) < 0) {
                PyErr_Clear();
                return 0;
            }
        }
        if (store->sc_arena_used + (size_t)raw_len > store->sc_arena_cap) {
            size_t ncap = store->sc_arena_cap * 2;
            while (ncap < store->sc_arena_used + (size_t)raw_len) {
                ncap *= 2;
            }
            if (ncap > TELEX_MAX_SC_ARENA_WORDS) {
                ncap = TELEX_MAX_SC_ARENA_WORDS;
            }
            uint64_t* na = (uint64_t*)realloc(
                store->sc_arena, ncap * sizeof(uint64_t));
            if (na == NULL) {
                return 0;
            }
            store->sc_arena = na;
            store->sc_arena_cap = ncap;
        }
        uint32_t off = (uint32_t)store->sc_arena_used;
        memcpy(store->sc_arena + off,
               raw_words,
               (size_t)raw_len * sizeof(uint64_t));
        store->sc_arena_used += (size_t)raw_len;

        size_t idx = (size_t)(hash & store->sc_mask);
        while (store->sc_tab[idx].hash != 0 &&
               store->sc_tab[idx].epoch == store->cache_epoch) {
            idx = (idx + 1) & store->sc_mask;
        }
        int was_empty = (store->sc_tab[idx].hash == 0);
        store->sc_tab[idx].hash = hash;
        store->sc_tab[idx].name_id = name_id;
        store->sc_tab[idx].arena_off = off;
        store->sc_tab[idx].leaf_id = leaf_id;
        store->sc_tab[idx].len = (uint16_t)raw_len;
        store->sc_tab[idx].epoch = store->cache_epoch;
        if (was_empty) {
            store->sc_cnt++;
        }

        // Re-fetch TidEntry safely (never held across Python callbacks)
        TidEntry* te = find_tid_entry(store, tid);
        if (te != NULL) {
            te->last_hash = hash;
            te->last_off = off;
            te->last_leaf = leaf_id;
            te->last_len = (uint16_t)raw_len;
            te->last_epoch = store->cache_epoch;
        }
    }

    return 0;
}

// -------- Export Helpers: Reverse-Linear Aggregation & Adjacency Build --------
static void
prepare_trie_for_export(FastStackStore* s) {
    uint32_t n = s->node_cnt;
    for (uint32_t i = 0; i < n; i++) {
        s->nodes[i].acc_cnt = s->nodes[i].cnt;
        s->nodes[i].first_child = 0;
        s->nodes[i].next_sibling = 0;
    }
    for (uint32_t i = n - 1; i > 0; i--) {
        uint32_t p = s->nodes[i].parent;
        s->nodes[p].acc_cnt += s->nodes[i].acc_cnt;
        s->nodes[i].next_sibling = s->nodes[p].first_child;
        s->nodes[p].first_child = i;
    }
}

static int
append_node_label(FastBuf* b, FastStackStore* s, uint64_t frame_key) {
    if (frame_key & FRAME_KEY_THREAD_BIT) {
        uint32_t name_id = (uint32_t)(frame_key & 0xFFFFFFFFULL);
        const char* tname = (name_id < s->thread_names_cnt)
                                ? s->thread_names[name_id]
                                : "Thread";
        return fbuf_append_cstr(b, tname);
    }
    uint32_t label_id = (uint32_t)(frame_key >> 32);
    uint32_t lineno = (uint32_t)(frame_key & 0xFFFFFFFFULL);
    LabelEntry* le = (label_id > 0 && label_id <= s->label_cnt)
                         ? s->label_by_id[label_id]
                         : NULL;
    if (le == NULL) {
        return fbuf_append_cstr(b, "<unknown>:<unknown>:0");
    }
    if (fbuf_append_cstr(b, le->filename) < 0) return -1;
    if (fbuf_append_char(b, ':') < 0) return -1;
    if (fbuf_append_cstr(b, le->name) < 0) return -1;
    if (fbuf_append_char(b, ':') < 0) return -1;
    return fbuf_append_i32(b, (int32_t)lineno);
}

char*
fast_store_dumps(FastStackStore* store) {
    FastBuf out;
    if (fbuf_init(&out, 4096) < 0) {
        return NULL;
    }
    if (store == NULL || store->nodes == NULL || store->node_cnt <= 1) {
        return out.data;
    }

    prepare_trie_for_export(store);
    if (store->nodes[0].acc_cnt == 0) {
        return out.data;
    }

    typedef struct {
        uint32_t nid;
        uint32_t next_child;
        size_t prefix_len;
        int emitted_self;
    } DfsFrame;

    size_t stack_cap = 256;
    DfsFrame* stack = (DfsFrame*)malloc(stack_cap * sizeof(DfsFrame));
    FastBuf path;
    if (stack == NULL || fbuf_init(&path, 1024) < 0) {
        free(stack);
        fbuf_free(&out);
        if (!PyErr_Occurred()) {
            PyErr_NoMemory();
        }
        return NULL;
    }

    size_t sp = 0;
    stack[sp].nid = 0;
    stack[sp].next_child = store->nodes[0].first_child;
    stack[sp].prefix_len = 0;
    stack[sp].emitted_self = 1;
    sp++;
    int first_line = 1;

    while (sp > 0) {
        DfsFrame* top = &stack[sp - 1];
        uint32_t child = top->next_child;
        if (child != 0) {
            top->next_child = store->nodes[child].next_sibling;
            if (store->nodes[child].acc_cnt == 0) {
                continue;
            }
            size_t saved_len = path.len;
            if (path.len > 0) {
                if (fbuf_append_char(&path, ';') < 0) {
                    goto error;
                }
            }
            if (append_node_label(&path, store, store->nodes[child].frame_key) <
                0) {
                goto error;
            }
            if (sp >= stack_cap) {
                stack_cap *= 2;
                DfsFrame* ns =
                    (DfsFrame*)realloc(stack, stack_cap * sizeof(DfsFrame));
                if (ns == NULL) {
                    PyErr_NoMemory();
                    goto error;
                }
                stack = ns;
            }
            stack[sp].nid = child;
            stack[sp].next_child = store->nodes[child].first_child;
            stack[sp].prefix_len = saved_len;
            stack[sp].emitted_self = 0;
            sp++;
        } else {
            uint32_t nid = top->nid;
            if (!top->emitted_self && store->nodes[nid].cnt > 0 &&
                path.len > 0) {
                if (!first_line) {
                    if (fbuf_append_char(&out, '\n') < 0) {
                        goto error;
                    }
                }
                first_line = 0;
                if (fbuf_append_mem(&out, path.data, path.len) < 0) {
                    goto error;
                }
                if (fbuf_append_char(&out, ' ') < 0) {
                    goto error;
                }
                if (fbuf_append_u64(&out, store->nodes[nid].cnt) < 0) {
                    goto error;
                }
            }
            path.len = top->prefix_len;
            path.data[path.len] = '\0';
            sp--;
        }
    }

    free(stack);
    fbuf_free(&path);
    return out.data;

error:
    free(stack);
    fbuf_free(&path);
    fbuf_free(&out);
    return NULL;
}

int
fast_store_dump_file(FastStackStore* store, PyObject* filename_obj) {
    char* text = fast_store_dumps(store);
    if (text == NULL) {
        return -1;
    }
    FILE* fp = NULL;
#ifdef _WIN32
    wchar_t* wpath = PyUnicode_AsWideCharString(filename_obj, NULL);
    if (wpath == NULL) {
        free(text);
        return -1;
    }
    fp = _wfopen(wpath, L"wb");
    if (fp == NULL) {
        int saved_errno = errno;
        PyMem_Free(wpath);
        free(text);
        errno = saved_errno;
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, filename_obj);
        return -1;
    }
    PyMem_Free(wpath);
#else
    PyObject* fs_bytes = NULL;
    if (!PyUnicode_FSConverter(filename_obj, &fs_bytes)) {
        free(text);
        return -1;
    }
    const char* path = PyBytes_AS_STRING(fs_bytes);
    fp = fopen(path, "wb");
    if (fp == NULL) {
        int saved_errno = errno;
        Py_DECREF(fs_bytes);
        free(text);
        errno = saved_errno;
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, filename_obj);
        return -1;
    }
    Py_DECREF(fs_bytes);
#endif
    size_t len = strlen(text);
    if (len > 0 && fwrite(text, 1, len, fp) != len) {
        int saved_errno = errno;
        fclose(fp);
        free(text);
        errno = saved_errno;
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, filename_obj);
        return -1;
    }
    if (fclose(fp) != 0) {
        int saved_errno = errno;
        free(text);
        errno = saved_errno;
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, filename_obj);
        return -1;
    }
    free(text);
    return 0;
}

// -------- Direct C-to-FlameGraph v2 JSON Export (Zero Fixed-Size Truncation!) --------
static int
ascii_icontains(const char* hay, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    for (const char* p = hay; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) ==
                   tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static int
ascii_istartswith(const char* s, const char* prefix) {
    while (*prefix != '\0') {
        if (*s == '\0' ||
            tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) {
            return 0;
        }
        s++;
        prefix++;
    }
    return 1;
}

// Normalize path into dst: replace '\' with '/', optionally strip trailing '/'.
static int
normalize_path_buf(const char* src, int strip_trailing, FastBuf* dst) {
    fbuf_reset(dst);
    if (src == NULL || src[0] == '\0') {
        return 0;
    }
    size_t len = strlen(src);
    if (fbuf_reserve(dst, len) < 0) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        dst->data[i] = (src[i] == '\\') ? '/' : src[i];
    }
    dst->len = len;
    if (strip_trailing) {
        while (dst->len > 0 && dst->data[dst->len - 1] == '/') {
            dst->len--;
        }
    }
    dst->data[dst->len] = '\0';
    return 0;
}

// Separator-boundary directory prefix match on already-normalized '/' paths.
static int
norm_path_has_dir_prefix(const char* norm_path,
                         const char* norm_prefix,
                         size_t plen) {
    if (plen == 0) {
        return 0;
    }
#ifdef _WIN32
    if (!ascii_istartswith(norm_path, norm_prefix)) {
        return 0;
    }
#else
    if (strncmp(norm_path, norm_prefix, plen) != 0) {
        return 0;
    }
#endif
    return (norm_path[plen] == '/' || norm_path[plen] == '\0');
}

static const char*
classify_norm_path(const char* norm,
                   size_t norm_len,
                   const FastBuf* norm_telex_dir,
                   const FastBuf* norm_site,
                   const FastBuf* norm_work,
                   const FastBuf* norm_pkg) {
    if (norm_len == 0) {
        return "runtime";
    }
    if (ascii_icontains(norm, "<frozen") ||
        ascii_icontains(norm, "importlib._bootstrap")) {
        return "frozen";
    }
    if (strcmp(norm, "<string>") == 0 || strcmp(norm, "<telex-cell>") == 0 ||
        strcmp(norm, "<stdin>") == 0 || strcmp(norm, "<module>") == 0) {
        return "user";
    }
    if (norm[0] == '<' && norm_len > 1 && norm[norm_len - 1] == '>') {
        return "runtime";
    }
    if ((norm_telex_dir->len > 0 &&
         ascii_istartswith(norm, norm_telex_dir->data) &&
         norm[norm_telex_dir->len] == '/') ||
        ascii_icontains(norm, "/site-packages/telex/") ||
        ascii_icontains(norm, "/dist-packages/telex/") ||
        ascii_istartswith(norm, "telex/") ||
        ascii_istartswith(norm, "src/telex/") ||
        ascii_icontains(norm, "/src/telex/")) {
        return "telex";
    }
    if (ascii_icontains(norm, "site-packages") ||
        ascii_icontains(norm, "dist-packages")) {
        return "third_party";
    }
    if (norm_path_has_dir_prefix(norm, norm_site->data, norm_site->len)) {
        return "third_party";
    }
    if (ascii_icontains(norm, "/lib/python") ||
        ascii_icontains(norm, "/lib64/python") ||
        ascii_icontains(norm, "cpython-")) {
        return "stdlib";
    }
    // Case-insensitive match for (?:^|/)python3.\d+/
    for (const char* p = norm; *p != '\0'; p++) {
        if ((p == norm || p[-1] == '/') && ascii_istartswith(p, "python3.") &&
            isdigit((unsigned char)p[8])) {
            const char* q = p + 8;
            while (isdigit((unsigned char)*q)) q++;
            if (*q == '/') {
                return "stdlib";
            }
        }
    }
    // Prioritize work_dir (user project) before package_path (stdlib)
    if (norm_path_has_dir_prefix(norm, norm_work->data, norm_work->len)) {
        return "user";
    }
    if (norm_path_has_dir_prefix(norm, norm_pkg->data, norm_pkg->len)) {
        return "stdlib";
    }
    return "user";
}

static const char*
strip_dir_prefix_raw(const char* item, const char* prefix, size_t plen) {
    if (plen == 0) {
        return item;
    }
    if (strncmp(item, prefix, plen) == 0 &&
        (item[plen] == '/' || item[plen] == '\\')) {
        return item + plen + 1;
    }
    return item;
}

static size_t
trimmed_prefix_len(const char* p) {
    if (p == NULL) return 0;
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == '/' || p[len - 1] == '\\')) {
        len--;
    }
    return len;
}

static int
build_short_loc_buf(const char* file_path, int32_t line, FastBuf* dst) {
    fbuf_reset(dst);
    if (!file_path || file_path[0] == '\0') {
        return 0;
    }
    size_t len = strlen(file_path);
    while (len > 0 &&
           (file_path[len - 1] == '/' || file_path[len - 1] == '\\')) {
        len--;
    }
    size_t end2 = len;
    size_t start2 = end2;
    while (start2 > 0 && file_path[start2 - 1] != '/' &&
           file_path[start2 - 1] != '\\') {
        start2--;
    }
    size_t end1 = start2;
    while (end1 > 0 &&
           (file_path[end1 - 1] == '/' || file_path[end1 - 1] == '\\')) {
        end1--;
    }
    size_t start1 = end1;
    while (start1 > 0 && file_path[start1 - 1] != '/' &&
           file_path[start1 - 1] != '\\') {
        start1--;
    }

    if (end1 > start1 && end2 > start2) {
        if (fbuf_append_mem(dst, file_path + start1, end1 - start1) < 0)
            return -1;
        if (fbuf_append_char(dst, '/') < 0) return -1;
        if (fbuf_append_mem(dst, file_path + start2, end2 - start2) < 0)
            return -1;
    } else if (end2 > start2) {
        if (fbuf_append_mem(dst, file_path + start2, end2 - start2) < 0)
            return -1;
    } else {
        if (fbuf_append_cstr(dst, file_path) < 0) return -1;
    }
    if (fbuf_append_char(dst, ':') < 0) return -1;
    return fbuf_append_i32(dst, line);
}

typedef struct {
    uint64_t key;
    uint32_t fid;
} JsonFrameSlot;

static int
json_frame_intern(JsonFrameSlot** tab_p,
                  size_t* cap_p,
                  size_t* cnt_p,
                  uint64_t key,
                  uint32_t* out_fid,
                  int* out_is_new) {
    if ((*cnt_p + 1) * 10 >= (*cap_p) * 7) {
        size_t ocap = *cap_p;
        if (ocap >= TELEX_MAX_TABLE_CAP) {
            PyErr_NoMemory();
            return -1;
        }
        size_t ncap = ocap * 2;
        size_t nmask = ncap - 1;
        JsonFrameSlot* nt =
            (JsonFrameSlot*)calloc(ncap, sizeof(JsonFrameSlot));
        if (nt == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        JsonFrameSlot* ot = *tab_p;
        for (size_t i = 0; i < ocap; i++) {
            if (ot[i].key != 0) {
                size_t idx = (size_t)(telex_mix64(ot[i].key) & nmask);
                while (nt[idx].key != 0) idx = (idx + 1) & nmask;
                nt[idx] = ot[i];
            }
        }
        free(ot);
        *tab_p = nt;
        *cap_p = ncap;
    }
    size_t mask = (*cap_p) - 1;
    size_t idx = (size_t)(telex_mix64(key) & mask);
    JsonFrameSlot* tab = *tab_p;
    while (tab[idx].key != 0) {
        if (tab[idx].key == key) {
            *out_fid = tab[idx].fid;
            *out_is_new = 0;
            return 0;
        }
        idx = (idx + 1) & mask;
    }
    uint32_t fid = (uint32_t)(++(*cnt_p));  // fid 0 reserved for root
    tab[idx].key = key;
    tab[idx].fid = fid;
    *out_fid = fid;
    *out_is_new = 1;
    return 0;
}

static int
append_json_frame_obj(FastBuf* fb,
                      int need_comma,
                      const char* raw,
                      const char* func,
                      const char* file,
                      int has_line,
                      int32_t line,
                      const char* loc,
                      const char* short_loc,
                      const char* cat) {
    if (need_comma && fbuf_append_char(fb, ',') < 0) return -1;
    if (fbuf_append_cstr(fb, "{\"raw\":") < 0) return -1;
    if (fbuf_append_json_str(fb, raw) < 0) return -1;
    if (fbuf_append_cstr(fb, ",\"func\":") < 0) return -1;
    if (fbuf_append_json_str(fb, func) < 0) return -1;
    if (fbuf_append_cstr(fb, ",\"file\":") < 0) return -1;
    if (fbuf_append_json_str(fb, file) < 0) return -1;
    if (fbuf_append_cstr(fb, ",\"line\":") < 0) return -1;
    if (has_line) {
        if (fbuf_append_i32(fb, line) < 0) return -1;
    } else {
        if (fbuf_append_mem(fb, "null", 4) < 0) return -1;
    }
    if (fbuf_append_cstr(fb, ",\"loc\":") < 0) return -1;
    if (fbuf_append_json_str(fb, loc) < 0) return -1;
    if (fbuf_append_cstr(fb, ",\"short_loc\":") < 0) return -1;
    if (fbuf_append_json_str(fb, short_loc) < 0) return -1;
    if (fbuf_append_cstr(fb, ",\"cat\":") < 0) return -1;
    if (fbuf_append_json_str(fb, cat) < 0) return -1;
    return fbuf_append_char(fb, '}');
}

PyObject*
fast_store_dump_flamegraph_json(FastStackStore* store,
                                const char* site_path,
                                const char* work_dir,
                                const char* package_path,
                                const char* telex_pkg_dir,
                                int full_path,
                                const char* pid_prefix) {
    FastBuf frames_buf = {NULL, 0, 0};
    FastBuf tree_buf = {NULL, 0, 0};
    FastBuf out_buf = {NULL, 0, 0};
    FastBuf raw_buf = {NULL, 0, 0};
    FastBuf loc_buf = {NULL, 0, 0};
    FastBuf sloc_buf = {NULL, 0, 0};
    FastBuf norm_file_buf = {NULL, 0, 0};
    FastBuf norm_site = {NULL, 0, 0};
    FastBuf norm_work = {NULL, 0, 0};
    FastBuf norm_pkg = {NULL, 0, 0};
    FastBuf norm_telex = {NULL, 0, 0};
    FastBuf base_dir_buf = {NULL, 0, 0};
    JsonFrameSlot* ftab = NULL;
    typedef struct {
        uint32_t nid;
        uint32_t next_child;
        int depth;
        int child_count;
    } JsonDfs;
    JsonDfs* stack = NULL;

    if (fbuf_init(&frames_buf, 4096) < 0 || fbuf_init(&tree_buf, 4096) < 0 ||
        fbuf_init(&out_buf, 8192) < 0 || fbuf_init(&raw_buf, 256) < 0 ||
        fbuf_init(&loc_buf, 256) < 0 || fbuf_init(&sloc_buf, 128) < 0 ||
        fbuf_init(&norm_file_buf, 256) < 0 || fbuf_init(&norm_site, 128) < 0 ||
        fbuf_init(&norm_work, 128) < 0 || fbuf_init(&norm_pkg, 128) < 0 ||
        fbuf_init(&norm_telex, 128) < 0 || fbuf_init(&base_dir_buf, 128) < 0) {
        goto error;
    }

    if (store == NULL || store->nodes == NULL || store->node_cnt <= 1) {
        if (fbuf_append_cstr(&out_buf, "{\"frames\":[],\"tree\":null}") < 0) {
            goto error;
        }
        PyObject* res = Py_BuildValue(
            "(s#KKKK)", out_buf.data, (Py_ssize_t)out_buf.len, 0ULL, 0ULL, 0ULL, 0ULL);
        goto cleanup_ok_res;
        cleanup_ok_res:
        fbuf_free(&frames_buf); fbuf_free(&tree_buf); fbuf_free(&out_buf);
        fbuf_free(&raw_buf); fbuf_free(&loc_buf); fbuf_free(&sloc_buf);
        fbuf_free(&norm_file_buf); fbuf_free(&norm_site); fbuf_free(&norm_work);
        fbuf_free(&norm_pkg); fbuf_free(&norm_telex); fbuf_free(&base_dir_buf);
        return res;
    }

    prepare_trie_for_export(store);
    uint64_t total_samples = store->nodes[0].acc_cnt;
    if (total_samples == 0) {
        if (fbuf_append_cstr(&out_buf, "{\"frames\":[],\"tree\":null}") < 0) {
            goto error;
        }
        PyObject* res = Py_BuildValue(
            "(s#KKKK)", out_buf.data, (Py_ssize_t)out_buf.len, 0ULL, 0ULL, 0ULL, 0ULL);
        fbuf_free(&frames_buf); fbuf_free(&tree_buf); fbuf_free(&out_buf);
        fbuf_free(&raw_buf); fbuf_free(&loc_buf); fbuf_free(&sloc_buf);
        fbuf_free(&norm_file_buf); fbuf_free(&norm_site); fbuf_free(&norm_work);
        fbuf_free(&norm_pkg); fbuf_free(&norm_telex); fbuf_free(&base_dir_buf);
        return res;
    }

    // Pre-normalize directory prefixes ONCE for cross-platform classification
    if (normalize_path_buf(site_path, 1, &norm_site) < 0 ||
        normalize_path_buf(work_dir, 1, &norm_work) < 0 ||
        normalize_path_buf(package_path, 1, &norm_pkg) < 0 ||
        normalize_path_buf(telex_pkg_dir, 1, &norm_telex) < 0) {
        goto error;
    }

    size_t site_plen = trimmed_prefix_len(site_path);
    size_t work_plen = trimmed_prefix_len(work_dir);
    if (site_plen > 0) {
        size_t pos = site_plen;
        while (pos > 0 && site_path[pos - 1] != '/' &&
               site_path[pos - 1] != '\\') {
            pos--;
        }
        while (pos > 0 &&
               (site_path[pos - 1] == '/' || site_path[pos - 1] == '\\')) {
            pos--;
        }
        if (fbuf_append_mem(&base_dir_buf, site_path, pos) < 0) {
            goto error;
        }
    }

    size_t ftab_cap = 1024;
    size_t ftab_cnt = 0;
    ftab = (JsonFrameSlot*)calloc(ftab_cap, sizeof(JsonFrameSlot));
    if (ftab == NULL) {
        PyErr_NoMemory();
        goto error;
    }

    // Frame 0: root
    if (fbuf_append_char(&frames_buf, '[') < 0) goto error;
    if (append_json_frame_obj(
            &frames_buf, 0, "root", "All", "", 0, 0, "", "", "runtime") < 0) {
        goto error;
    }

    int has_pid = (pid_prefix != NULL && pid_prefix[0] != '\0');
    uint32_t pid_fid = 0;
    if (has_pid) {
        pid_fid = (uint32_t)(++ftab_cnt);
        if (append_json_frame_obj(&frames_buf,
                                  1,
                                  pid_prefix,
                                  pid_prefix,
                                  "",
                                  0,
                                  0,
                                  "",
                                  "",
                                  "process") < 0) {
            goto error;
        }
    }

    if (fbuf_append_cstr(&tree_buf, "[0,") < 0) goto error;
    if (fbuf_append_u64(&tree_buf, total_samples) < 0) goto error;
    if (fbuf_append_cstr(&tree_buf, ",0,[") < 0) goto error;
    if (has_pid) {
        if (fbuf_append_char(&tree_buf, '[') < 0) goto error;
        if (fbuf_append_u64(&tree_buf, pid_fid) < 0) goto error;
        if (fbuf_append_char(&tree_buf, ',') < 0) goto error;
        if (fbuf_append_u64(&tree_buf, total_samples) < 0) goto error;
        if (fbuf_append_cstr(&tree_buf, ",0,[") < 0) goto error;
    }

    size_t stack_cap = 256;
    stack = (JsonDfs*)malloc(stack_cap * sizeof(JsonDfs));
    if (stack == NULL) {
        PyErr_NoMemory();
        goto error;
    }

    uint64_t max_depth = 0;
    uint64_t unique_stacks = 0;
    size_t sp = 0;
    stack[sp].nid = 0;
    stack[sp].next_child = store->nodes[0].first_child;
    stack[sp].depth = has_pid ? 1 : 0;
    stack[sp].child_count = 0;
    sp++;

    while (sp > 0) {
        JsonDfs* top = &stack[sp - 1];
        uint32_t child = top->next_child;
        if (child != 0) {
            top->next_child = store->nodes[child].next_sibling;
            TrieNode* cn = &store->nodes[child];
            if (cn->acc_cnt == 0) {
                continue;
            }
            if (top->child_count > 0) {
                if (fbuf_append_char(&tree_buf, ',') < 0) goto error;
            }
            top->child_count++;

            uint32_t fid = 0;
            int is_new = 0;
            if (json_frame_intern(
                    &ftab, &ftab_cap, &ftab_cnt, cn->frame_key, &fid, &is_new) <
                0) {
                goto error;
            }
            if (is_new) {
                if (cn->frame_key & FRAME_KEY_THREAD_BIT) {
                    uint32_t nid = (uint32_t)(cn->frame_key & 0xFFFFFFFFULL);
                    const char* tname = (nid < store->thread_names_cnt)
                                            ? store->thread_names[nid]
                                            : "Thread";
                    if (append_json_frame_obj(&frames_buf,
                                              1,
                                              tname,
                                              tname,
                                              "",
                                              0,
                                              0,
                                              "",
                                              "",
                                              "thread") < 0) {
                        goto error;
                    }
                } else {
                    uint32_t label_id = (uint32_t)(cn->frame_key >> 32);
                    int32_t lineno = (int32_t)(cn->frame_key & 0xFFFFFFFFULL);
                    LabelEntry* le =
                        (label_id > 0 && label_id <= store->label_cnt)
                            ? store->label_by_id[label_id]
                            : NULL;
                    const char* full_file = le ? le->filename : "<unknown>";
                    const char* func_name = le ? le->name : "<unknown>";

                    if (normalize_path_buf(full_file, 0, &norm_file_buf) < 0) {
                        goto error;
                    }
                    const char* cat = classify_norm_path(norm_file_buf.data,
                                                         norm_file_buf.len,
                                                         &norm_telex,
                                                         &norm_site,
                                                         &norm_work,
                                                         &norm_pkg);

                    const char* disp_file = full_file;
                    if (!full_path) {
                        disp_file = strip_dir_prefix_raw(
                            disp_file, site_path, site_plen);
                        disp_file = strip_dir_prefix_raw(
                            disp_file, work_dir, work_plen);
                        disp_file = strip_dir_prefix_raw(
                            disp_file, base_dir_buf.data, base_dir_buf.len);
                        while (*disp_file == '/' || *disp_file == '\\') {
                            disp_file++;
                        }
                    }

                    // Build arbitrarily long raw, loc, and short_loc with ZERO truncation
                    fbuf_reset(&raw_buf);
                    if (fbuf_append_cstr(&raw_buf, disp_file) < 0 ||
                        fbuf_append_char(&raw_buf, ':') < 0 ||
                        fbuf_append_cstr(&raw_buf, func_name) < 0 ||
                        fbuf_append_char(&raw_buf, ':') < 0 ||
                        fbuf_append_i32(&raw_buf, lineno) < 0) {
                        goto error;
                    }

                    fbuf_reset(&loc_buf);
                    if (fbuf_append_cstr(&loc_buf, disp_file) < 0 ||
                        fbuf_append_char(&loc_buf, ':') < 0 ||
                        fbuf_append_i32(&loc_buf, lineno) < 0) {
                        goto error;
                    }

                    if (build_short_loc_buf(disp_file, lineno, &sloc_buf) < 0) {
                        goto error;
                    }

                    if (append_json_frame_obj(&frames_buf,
                                              1,
                                              raw_buf.data,
                                              func_name,
                                              disp_file,
                                              1,
                                              lineno,
                                              loc_buf.data,
                                              sloc_buf.data,
                                              cat) < 0) {
                        goto error;
                    }
                }
            }

            int child_depth = top->depth + 1;
            if ((uint64_t)child_depth > max_depth) {
                max_depth = (uint64_t)child_depth;
            }
            if (cn->cnt > 0) {
                unique_stacks++;
            }

            if (fbuf_append_char(&tree_buf, '[') < 0) goto error;
            if (fbuf_append_u64(&tree_buf, fid) < 0) goto error;
            if (fbuf_append_char(&tree_buf, ',') < 0) goto error;
            if (fbuf_append_u64(&tree_buf, cn->acc_cnt) < 0) goto error;
            if (fbuf_append_char(&tree_buf, ',') < 0) goto error;
            if (fbuf_append_u64(&tree_buf, cn->cnt) < 0) goto error;

            uint32_t gchild = cn->first_child;
            int has_active_kids = 0;
            while (gchild != 0) {
                if (store->nodes[gchild].acc_cnt > 0) {
                    has_active_kids = 1;
                    break;
                }
                gchild = store->nodes[gchild].next_sibling;
            }

            if (has_active_kids) {
                if (fbuf_append_mem(&tree_buf, ",[", 2) < 0) goto error;
                if (sp >= stack_cap) {
                    stack_cap *= 2;
                    JsonDfs* ns =
                        (JsonDfs*)realloc(stack, stack_cap * sizeof(JsonDfs));
                    if (ns == NULL) {
                        PyErr_NoMemory();
                        goto error;
                    }
                    stack = ns;
                }
                stack[sp].nid = child;
                stack[sp].next_child = cn->first_child;
                stack[sp].depth = child_depth;
                stack[sp].child_count = 0;
                sp++;
            } else {
                if (fbuf_append_char(&tree_buf, ']') < 0) goto error;
            }
        } else {
            if (top->nid != 0) {
                if (fbuf_append_mem(&tree_buf, "]]", 2) < 0) goto error;
            }
            sp--;
        }
    }

    if (has_pid) {
        if (fbuf_append_mem(&tree_buf, "]]", 2) < 0) goto error;
    }
    if (fbuf_append_mem(&tree_buf, "]]", 2) < 0) goto error;
    if (fbuf_append_char(&frames_buf, ']') < 0) goto error;

    if (fbuf_append_cstr(&out_buf, "{\"frames\":") < 0) goto error;
    if (fbuf_append_mem(&out_buf, frames_buf.data, frames_buf.len) < 0) {
        goto error;
    }
    if (fbuf_append_cstr(&out_buf, ",\"tree\":") < 0) goto error;
    if (fbuf_append_mem(&out_buf, tree_buf.data, tree_buf.len) < 0) goto error;
    if (fbuf_append_char(&out_buf, '}') < 0) goto error;

    PyObject* result = Py_BuildValue("(s#KKKK)",
                                     out_buf.data,
                                     (Py_ssize_t)out_buf.len,
                                     (unsigned long long)total_samples,
                                     (unsigned long long)max_depth,
                                     (unsigned long long)unique_stacks,
                                     (unsigned long long)ftab_cnt);

    free(stack);
    free(ftab);
    fbuf_free(&frames_buf); fbuf_free(&tree_buf); fbuf_free(&out_buf);
    fbuf_free(&raw_buf); fbuf_free(&loc_buf); fbuf_free(&sloc_buf);
    fbuf_free(&norm_file_buf); fbuf_free(&norm_site); fbuf_free(&norm_work);
    fbuf_free(&norm_pkg); fbuf_free(&norm_telex); fbuf_free(&base_dir_buf);
    return result;

error:
    free(stack);
    free(ftab);
    fbuf_free(&frames_buf); fbuf_free(&tree_buf); fbuf_free(&out_buf);
    fbuf_free(&raw_buf); fbuf_free(&loc_buf); fbuf_free(&sloc_buf);
    fbuf_free(&norm_file_buf); fbuf_free(&norm_site); fbuf_free(&norm_work);
    fbuf_free(&norm_pkg); fbuf_free(&norm_telex); fbuf_free(&base_dir_buf);
    return NULL;
}
