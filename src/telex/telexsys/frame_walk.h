#ifndef TELEX_FRAME_WALK_H
#define TELEX_FRAME_WALK_H

/*
 * Cross-version CPython frame walking layer for TeleX.
 *
 * Isolates all version-specific CPython internal frame access behind a single
 * clean interface. When TELEX_USE_INTERNAL_FRAMES == 1 (CPython 3.11-3.13 with
 * GIL and internal headers available, probed at build time by setup.py), we
 * walk _PyInterpreterFrame chains directly with zero PyFrameObject
 * materialization, zero _PyThread_CurrentFrames() dict allocation, and zero
 * per-frame reference counting on the hot path.
 *
 * CRITICAL SAFETY DESIGN:
 *   - Uses Py_BUILD_CORE_MODULE (NOT raw Py_BUILD_CORE) so Windows MSVC builds
 *     preserve dllimport on CPython APIs and dllexport on PyMODINIT_FUNC.
 *   - Never invokes any Python callback (regex/getattr/comparison) while
 *     traversing PyInterpreterState_ThreadHead -> PyThreadState_Next:
 *       1. Fast-path callback (try_fast_cb) is pure C with zero GIL release.
 *       2. Any cold-miss thread stack is snapshotted (with Py_INCREF on its
 *          PyCodeObject* pointers) into a local cold queue; cold_cb runs ONLY
 *          AFTER the entire PyThreadState traversal has completed.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef TELEX_MAX_STACK_DEPTH
#define TELEX_MAX_STACK_DEPTH 1024
#endif

#ifndef PY_SSIZE_T_CLEAN
#define PY_SSIZE_T_CLEAN
#endif

// Include patchlevel.h first so PY_VERSION_HEX is known before deciding Py_BUILD_CORE_MODULE
#include <patchlevel.h>

// Decide whether internal _PyInterpreterFrame walking is active
#if defined(TELEX_USE_INTERNAL_FRAMES) && TELEX_USE_INTERNAL_FRAMES &&         \
    PY_VERSION_HEX >= 0x030B0000 && PY_VERSION_HEX < 0x030E0000
#ifndef Py_BUILD_CORE_MODULE
#define Py_BUILD_CORE_MODULE
#endif
#include <Python.h>
#if !defined(Py_GIL_DISABLED)
#define TELEX_INTERNAL_FRAMES_ACTIVE 1
#include <internal/pycore_frame.h>
#include <internal/pycore_interp.h>
#include <internal/pycore_pystate.h>
#else
#define TELEX_INTERNAL_FRAMES_ACTIVE 0
#endif
#else
#define TELEX_INTERNAL_FRAMES_ACTIVE 0
#include <Python.h>
#endif

#include "compat.h"

static inline uint64_t
telex_mix64(uint64_t h) {
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    return h ^ (h >> 31);
}

// Pure-C hot-path callback (MUST NOT call into Python or release the GIL).
// Returns: 1 = handled (cache hit), 0 = cold miss (defer to cold_cb), -1 = error.
typedef int (*TelexTryFastCallback)(void* ctx,
                                    unsigned long tid,
                                    int is_main_thread,
                                    const uint64_t* raw_words,
                                    int depth,
                                    uint64_t stack_hash);

// Cold-path callback invoked AFTER PyThreadState traversal completes.
// Returns 0 on success, -1 on error.
typedef int (*TelexColdCallback)(void* ctx,
                                 unsigned long tid,
                                 int is_main_thread,
                                 const uint64_t* raw_words,
                                 int depth,
                                 int pos_is_instroff,
                                 uint64_t stack_hash);

// Deferred cold-miss snapshot (allocated only when at least one thread misses cache)
typedef struct {
    unsigned long tid;
    int is_main_thread;
    int depth;
    int raw_len;
    int pos_is_instroff;
    uint64_t stack_hash;
    uint64_t* raw_words;  // Owned copy; every PyCodeObject* inside is Py_INCREF'd
} TelexColdSample;

typedef struct {
    TelexColdSample* items;
    size_t count;
    size_t cap;
} TelexColdQueue;

static inline int
telex_cold_queue_push(TelexColdQueue* q,
                      unsigned long tid,
                      int is_main_thread,
                      const uint64_t* raw_words,
                      int depth,
                      int tree_mode,
                      int pos_is_instroff,
                      uint64_t stack_hash) {
    int raw_len = tree_mode ? (2 * depth) : depth;
    if (q->count >= q->cap) {
        size_t ncap = (q->cap == 0) ? 16 : (q->cap * 2);
        TelexColdSample* ni =
            (TelexColdSample*)realloc(q->items, ncap * sizeof(TelexColdSample));
        if (ni == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        q->items = ni;
        q->cap = ncap;
    }
    uint64_t* copy = (uint64_t*)malloc((size_t)raw_len * sizeof(uint64_t));
    if (copy == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    memcpy(copy, raw_words, (size_t)raw_len * sizeof(uint64_t));

    // Hold strong refs to all PyCodeObject* in the snapshot so they stay alive
    // if subsequent cold callbacks run Python code / release the GIL.
    int stride = tree_mode ? 2 : 1;
    for (int i = 0; i < depth; i++) {
        PyCodeObject* code = (PyCodeObject*)(uintptr_t)copy[i * stride];
        Py_INCREF(code);
    }

    TelexColdSample* s = &q->items[q->count++];
    s->tid = tid;
    s->is_main_thread = is_main_thread;
    s->depth = depth;
    s->raw_len = raw_len;
    s->pos_is_instroff = pos_is_instroff;
    s->stack_hash = stack_hash;
    s->raw_words = copy;
    return 0;
}

static inline void
telex_cold_queue_free(TelexColdQueue* q, int tree_mode) {
    int stride = tree_mode ? 2 : 1;
    for (size_t i = 0; i < q->count; i++) {
        TelexColdSample* s = &q->items[i];
        if (s->raw_words != NULL) {
            for (int j = 0; j < s->depth; j++) {
                PyCodeObject* code =
                    (PyCodeObject*)(uintptr_t)s->raw_words[j * stride];
                Py_DECREF(code);
            }
            free(s->raw_words);
        }
    }
    free(q->items);
    q->items = NULL;
    q->count = 0;
    q->cap = 0;
}

static inline int
telex_cold_queue_drain(TelexColdQueue* q,
                       int tree_mode,
                       TelexColdCallback cold_cb,
                       void* ctx) {
    int rc = 0;
    for (size_t i = 0; i < q->count; i++) {
        TelexColdSample* s = &q->items[i];
        if (cold_cb(ctx,
                    s->tid,
                    s->is_main_thread,
                    s->raw_words,
                    s->depth,
                    s->pos_is_instroff,
                    s->stack_hash) < 0) {
            rc = -1;
            break;
        }
    }
    telex_cold_queue_free(q, tree_mode);
    return rc;
}

#if TELEX_INTERNAL_FRAMES_ACTIVE

// Walk an internal _PyInterpreterFrame chain into raw_buf (top-to-bottom order).
static inline int
telex_walk_interp_frames(_PyInterpreterFrame* f,
                         int tree_mode,
                         uint64_t* raw_buf,
                         uint64_t* out_hash) {
    int n = 0;
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    if (!tree_mode) {
        while (f != NULL && n < TELEX_MAX_STACK_DEPTH) {
#if PY_VERSION_HEX >= 0x030D0000
            if (f->owner != FRAME_OWNED_BY_CSTACK && f->f_executable != NULL &&
                PyCode_Check(f->f_executable) && !_PyFrame_IsIncomplete(f)) {
                uint64_t ptr = (uint64_t)(uintptr_t)f->f_executable;
                raw_buf[n++] = ptr;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr;
            }
#elif PY_VERSION_HEX >= 0x030C0000
            if (f->owner != FRAME_OWNED_BY_CSTACK && f->f_code != NULL &&
                !_PyFrame_IsIncomplete(f)) {
                uint64_t ptr = (uint64_t)(uintptr_t)f->f_code;
                raw_buf[n++] = ptr;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr;
            }
#else
            if (f->f_code != NULL && !_PyFrame_IsIncomplete(f)) {
                uint64_t ptr = (uint64_t)(uintptr_t)f->f_code;
                raw_buf[n++] = ptr;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr;
            }
#endif
            f = f->previous;
        }
    } else {
        while (f != NULL && n < TELEX_MAX_STACK_DEPTH) {
#if PY_VERSION_HEX >= 0x030D0000
            if (f->owner != FRAME_OWNED_BY_CSTACK && f->f_executable != NULL &&
                PyCode_Check(f->f_executable) && !_PyFrame_IsIncomplete(f)) {
                PyCodeObject* code = (PyCodeObject*)f->f_executable;
                uint64_t ptr = (uint64_t)(uintptr_t)code;
                ptrdiff_t diff = f->instr_ptr - _PyCode_CODE(code);
                uint64_t off = (diff >= 0) ? (uint64_t)diff : 0ULL;
                raw_buf[2 * n] = ptr;
                raw_buf[2 * n + 1] = off;
                n++;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr ^ (off << 48);
            }
#elif PY_VERSION_HEX >= 0x030C0000
            if (f->owner != FRAME_OWNED_BY_CSTACK && f->f_code != NULL &&
                !_PyFrame_IsIncomplete(f)) {
                PyCodeObject* code = f->f_code;
                uint64_t ptr = (uint64_t)(uintptr_t)code;
                ptrdiff_t diff = f->prev_instr - _PyCode_CODE(code);
                uint64_t off = (diff >= 0) ? (uint64_t)diff : 0ULL;
                raw_buf[2 * n] = ptr;
                raw_buf[2 * n + 1] = off;
                n++;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr ^ (off << 48);
            }
#else
            if (f->f_code != NULL && !_PyFrame_IsIncomplete(f)) {
                PyCodeObject* code = f->f_code;
                uint64_t ptr = (uint64_t)(uintptr_t)code;
                ptrdiff_t diff = f->prev_instr - _PyCode_CODE(code);
                uint64_t off = (diff >= 0) ? (uint64_t)diff : 0ULL;
                raw_buf[2 * n] = ptr;
                raw_buf[2 * n + 1] = off;
                n++;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr ^ (off << 48);
            }
#endif
            f = f->previous;
        }
    }
    *out_hash = telex_mix64(h);
    return n;
}

static inline int
telex_walk_all_threads(PyFrameObject* main_frame,
                       unsigned long skip_tid,
                       int tree_mode,
                       TelexTryFastCallback try_fast_cb,
                       TelexColdCallback cold_cb,
                       void* ctx) {
    uint64_t raw_buf[TELEX_MAX_STACK_DEPTH * 2];
    TelexColdQueue cold_q = {NULL, 0, 0};

    // Walk explicit main_frame (AsyncSampler signal handler) first.
    if (main_frame != NULL) {
        _PyInterpreterFrame* mf = main_frame->f_frame;
        if (mf != NULL) {
            uint64_t h = 0;
            int n = telex_walk_interp_frames(mf, tree_mode, raw_buf, &h);
            if (n > 0) {
                int hit = try_fast_cb(ctx, skip_tid, 1, raw_buf, n, h);
                if (hit < 0) {
                    telex_cold_queue_free(&cold_q, tree_mode);
                    return -1;
                }
                if (hit == 0) {
                    if (telex_cold_queue_push(
                            &cold_q, skip_tid, 1, raw_buf, n, tree_mode, 1, h) <
                        0) {
                        telex_cold_queue_free(&cold_q, tree_mode);
                        return -1;
                    }
                }
            }
        }
    }

    // Traverse all PyThreadStates under the uninterrupted GIL (ZERO Python callbacks here!)
    PyInterpreterState* interp = PyInterpreterState_Get();
    for (PyThreadState* ts = PyInterpreterState_ThreadHead(interp); ts != NULL;
         ts = PyThreadState_Next(ts)) {
        unsigned long tid = (unsigned long)ts->thread_id;
        if (tid == skip_tid) {
            continue;
        }
#if PY_VERSION_HEX >= 0x030D0000
        _PyInterpreterFrame* f = ts->current_frame;
#else
        _PyInterpreterFrame* f =
            ts->cframe != NULL ? ts->cframe->current_frame : NULL;
#endif
        if (f == NULL) {
            continue;
        }
        uint64_t h = 0;
        int n = telex_walk_interp_frames(f, tree_mode, raw_buf, &h);
        if (n > 0) {
            int hit = try_fast_cb(ctx, tid, 0, raw_buf, n, h);
            if (hit < 0) {
                telex_cold_queue_free(&cold_q, tree_mode);
                return -1;
            }
            if (hit == 0) {
                if (telex_cold_queue_push(
                        &cold_q, tid, 0, raw_buf, n, tree_mode, 1, h) < 0) {
                    telex_cold_queue_free(&cold_q, tree_mode);
                    return -1;
                }
            }
        }
    }

    // Process any cold misses ONLY AFTER PyThreadState traversal has finished!
    if (cold_q.count > 0) {
        return telex_cold_queue_drain(&cold_q, tree_mode, cold_cb, ctx);
    }
    return 0;
}

#else  // Public C-API fallback (Python 3.8-3.10, 3.14+, free-threaded, etc.)

static inline int
telex_walk_public_frames(PyFrameObject* frame,
                         int tree_mode,
                         uint64_t* raw_buf,
                         uint64_t* out_hash) {
    int n = 0;
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    Py_XINCREF(frame);
    if (!tree_mode) {
        while (frame != NULL && n < TELEX_MAX_STACK_DEPTH) {
            PyCodeObject* code = PyFrame_GetCode(frame);
            if (code != NULL) {
                uint64_t ptr = (uint64_t)(uintptr_t)code;
                raw_buf[n++] = ptr;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr;
                Py_DECREF(code);
            }
            PyFrameObject* prev = PyFrame_GetBack(frame);
            Py_DECREF(frame);
            frame = prev;
        }
    } else {
        while (frame != NULL && n < TELEX_MAX_STACK_DEPTH) {
            PyCodeObject* code = PyFrame_GetCode(frame);
            if (code != NULL) {
                uint64_t ptr = (uint64_t)(uintptr_t)code;
                int ln = PyFrame_GetLineNumber(frame);
                uint64_t lineno = (uint64_t)(ln >= 0 ? (uint32_t)ln : 0u);
                raw_buf[2 * n] = ptr;
                raw_buf[2 * n + 1] = lineno;
                n++;
                h = (h * 0x9e3779b97f4a7c15ULL) ^ ptr ^ (lineno << 48);
                Py_DECREF(code);
            }
            PyFrameObject* prev = PyFrame_GetBack(frame);
            Py_DECREF(frame);
            frame = prev;
        }
    }
    Py_XDECREF(frame);
    *out_hash = telex_mix64(h);
    return n;
}

static inline int
telex_walk_all_threads(PyFrameObject* main_frame,
                       unsigned long skip_tid,
                       int tree_mode,
                       TelexTryFastCallback try_fast_cb,
                       TelexColdCallback cold_cb,
                       void* ctx) {
    uint64_t raw_buf[TELEX_MAX_STACK_DEPTH * 2];
    TelexColdQueue cold_q = {NULL, 0, 0};

    if (main_frame != NULL) {
        uint64_t h = 0;
        int n = telex_walk_public_frames(main_frame, tree_mode, raw_buf, &h);
        if (n > 0) {
            int hit = try_fast_cb(ctx, skip_tid, 1, raw_buf, n, h);
            if (hit < 0) {
                telex_cold_queue_free(&cold_q, tree_mode);
                return -1;
            }
            if (hit == 0) {
                if (telex_cold_queue_push(
                        &cold_q, skip_tid, 1, raw_buf, n, tree_mode, 0, h) <
                    0) {
                    telex_cold_queue_free(&cold_q, tree_mode);
                    return -1;
                }
            }
        }
    }

    PyObject* frames = _PyThread_CurrentFrames();
    if (frames == NULL) {
        telex_cold_queue_free(&cold_q, tree_mode);
        return -1;
    }

    PyObject* key = NULL;
    PyObject* val = NULL;
    Py_ssize_t pos = 0;
    while (PyDict_Next(frames, &pos, &key, &val)) {
        unsigned long tid = PyLong_AsUnsignedLong(key);
        if (tid == (unsigned long)-1 && PyErr_Occurred()) {
            Py_DECREF(frames);
            telex_cold_queue_free(&cold_q, tree_mode);
            return -1;
        }
        if (tid == skip_tid) {
            continue;
        }
        uint64_t h = 0;
        int n = telex_walk_public_frames(
            (PyFrameObject*)val, tree_mode, raw_buf, &h);
        if (n > 0) {
            int hit = try_fast_cb(ctx, tid, 0, raw_buf, n, h);
            if (hit < 0) {
                Py_DECREF(frames);
                telex_cold_queue_free(&cold_q, tree_mode);
                return -1;
            }
            if (hit == 0) {
                if (telex_cold_queue_push(
                        &cold_q, tid, 0, raw_buf, n, tree_mode, 0, h) < 0) {
                    Py_DECREF(frames);
                    telex_cold_queue_free(&cold_q, tree_mode);
                    return -1;
                }
            }
        }
    }

    Py_DECREF(frames);
    if (cold_q.count > 0) {
        return telex_cold_queue_drain(&cold_q, tree_mode, cold_cb, ctx);
    }
    return 0;
}

#endif  // TELEX_INTERNAL_FRAMES_ACTIVE

// Helper to resolve an instruction offset (from internal frames) to line number.
static inline int
telex_instroff_to_lineno(PyCodeObject* code, uint32_t instr_off) {
#if TELEX_INTERNAL_FRAMES_ACTIVE
    return PyCode_Addr2Line(code, (int)(instr_off * sizeof(_Py_CODEUNIT)));
#else
    (void)code;
    return (int)instr_off;
#endif
}

#endif  // TELEX_FRAME_WALK_H
