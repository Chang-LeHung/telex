/*
 * GC Statistics C Extension Module
 *
 * High-performance implementation of object statistics collection for Python GC.
 * Uses a pure-C open-addressed hash table keyed directly by PyTypeObject*
 * pointer (with strong references to prevent UAF on custom __sizeof__ mutations)
 * plus exact C-level sizeof fast paths.
 */

#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    int initialized;
    Py_ssize_t gc_head_size;  // Runtime-calibrated PyGC_Head overhead
} GCStatsState;

PyDoc_STRVAR(
    gc_stats_doc,
    "High-performance GC statistics collection module.\n\n"
    "This module provides optimized C implementations for garbage collection\n"
    "statistics calculation, replacing performance-critical Python loops.");

static inline GCStatsState*
get_gc_stats_state(PyObject* module) {
    void* state = PyModule_GetState(module);
    assert(state != NULL);
    return (GCStatsState*)state;
}

// Per-PyTypeObject aggregation slot
typedef struct {
    PyTypeObject* key;      // Strong reference (Py_INCREF); NULL = empty slot
    uint64_t count;
    uint64_t memory;
    Py_ssize_t fixed_size;  // Cached exact sys.getsizeof() for kind==3 types
    // sizeof dispatch kind:
    // 0 = uninitialized
    // 1 = PyTuple_Type (exact C fast path)
    // 2 = PyList_Type (exact C fast path, GIL builds only)
    // 3 = inherits object.__sizeof__ with tp_itemsize == 0 && tp_is_gc == NULL
    // 4 = custom __sizeof__ or variable-size (delegate to sys.getsizeof)
    int8_t sizeof_kind;
} TypeSlot;

static inline uint64_t
hash_type_ptr(PyTypeObject* tp) {
    // Cast to uint64_t BEFORE shifting to avoid UB on 32-bit platforms
    uint64_t x = (uint64_t)(uintptr_t)tp;
    x >>= 4;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

static int
type_table_grow(TypeSlot** table_ptr, size_t* cap_ptr) {
    size_t old_cap = *cap_ptr;
    if (old_cap >= ((size_t)1 << 30)) {
        PyErr_NoMemory();
        return -1;
    }
    size_t new_cap = old_cap * 2;
    size_t new_mask = new_cap - 1;
    TypeSlot* new_tab = (TypeSlot*)calloc(new_cap, sizeof(TypeSlot));
    if (new_tab == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    TypeSlot* old_tab = *table_ptr;
    for (size_t i = 0; i < old_cap; i++) {
        if (old_tab[i].key != NULL) {
            size_t idx = (size_t)(hash_type_ptr(old_tab[i].key) & new_mask);
            while (new_tab[idx].key != NULL) {
                idx = (idx + 1) & new_mask;
            }
            new_tab[idx] = old_tab[i];
        }
    }
    free(old_tab);
    *table_ptr = new_tab;
    *cap_ptr = new_cap;
    return 0;
}

static void
type_table_free(TypeSlot* table, size_t cap) {
    if (table == NULL) {
        return;
    }
    for (size_t i = 0; i < cap; i++) {
        Py_XDECREF(table[i].key);
    }
    free(table);
}

static Py_ssize_t
calibrate_gc_head_size(void) {
    Py_ssize_t gc_head = -1;
    PyObject* sys_mod = PyImport_ImportModule("sys");
    if (sys_mod == NULL) {
        PyErr_Clear();
        return -1;
    }
    PyObject* getsizeof = PyObject_GetAttrString(sys_mod, "getsizeof");
    if (getsizeof != NULL) {
        PyObject* empty_tuple = PyTuple_New(0);
        if (empty_tuple != NULL) {
            PyObject* sz_obj =
                PyObject_CallFunctionObjArgs(getsizeof, empty_tuple, NULL);
            if (sz_obj != NULL) {
                Py_ssize_t reported = PyLong_AsSsize_t(sz_obj);
                if (reported >= 0 && !PyErr_Occurred()) {
                    Py_ssize_t base = PyTuple_Type.tp_basicsize;
                    if (reported >= base) {
                        gc_head = reported - base;
                    }
                }
                Py_DECREF(sz_obj);
            }
            Py_DECREF(empty_tuple);
        }
        Py_DECREF(getsizeof);
    }
    Py_DECREF(sys_mod);
    if (PyErr_Occurred()) {
        PyErr_Clear();
    }
    return gc_head;
}

static inline PyObject*
call_getsizeof(PyObject* getsizeof, PyObject* obj) {
#if PY_VERSION_HEX >= 0x03090000
    return PyObject_CallOneArg(getsizeof, obj);
#else
    return PyObject_CallFunctionObjArgs(getsizeof, obj, NULL);
#endif
}

static PyObject*
gc_stats_calculate_stats(PyObject* self, PyObject* args, PyObject* kwargs) {
    PyObject* objects = NULL;
    int calculate_memory = 0;
    PyObject* type_counter = NULL;
    PyObject* type_memory = NULL;
    PyObject* sys_module = NULL;
    PyObject* getsizeof = NULL;
    PyObject* sizeof_str = NULL;
    PyObject* base_sizeof = NULL;
    PyObject* result = NULL;
    TypeSlot* table = NULL;
    size_t cap = 1024;
    size_t used = 0;
    Py_ssize_t processed_objects = 0;
    unsigned long long total_memory = 0;

    static char* kwlist[] = {"objects", "calculate_memory", NULL};

    if (!PyArg_ParseTupleAndKeywords(
            args, kwargs, "O|p", kwlist, &objects, &calculate_memory)) {
        return NULL;
    }

    if (!PyList_Check(objects)) {
        PyErr_SetString(PyExc_TypeError, "objects must be a list");
        return NULL;
    }

    GCStatsState* state = get_gc_stats_state(self);
    Py_ssize_t gc_head = state ? state->gc_head_size : -1;

    table = (TypeSlot*)calloc(cap, sizeof(TypeSlot));
    if (table == NULL) {
        return PyErr_NoMemory();
    }

    if (calculate_memory) {
        sys_module = PyImport_ImportModule("sys");
        if (sys_module == NULL) {
            goto error;
        }
        getsizeof = PyObject_GetAttrString(sys_module, "getsizeof");
        if (getsizeof == NULL) {
            goto error;
        }
        sizeof_str = PyUnicode_InternFromString("__sizeof__");
        if (sizeof_str == NULL) {
            goto error;
        }
        base_sizeof =
            PyObject_GetAttr((PyObject*)&PyBaseObject_Type, sizeof_str);
        if (base_sizeof == NULL) {
            PyErr_Clear();
        }
    }

    size_t mask = cap - 1;

    // Hot loop: check PyList_GET_SIZE(objects) at TOP of every iteration so
    // custom __sizeof__ shrinking the list can never cause an OOB read.
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(objects); i++) {
        PyObject* obj = PyList_GET_ITEM(objects, i);
        if (obj == NULL) {
            continue;
        }
        processed_objects++;

        PyTypeObject* tp = Py_TYPE(obj);

        if ((used + 1) * 10 >= cap * 7) {
            if (type_table_grow(&table, &cap) < 0) {
                goto error;
            }
            mask = cap - 1;
        }

        size_t idx = (size_t)(hash_type_ptr(tp) & mask);
        while (table[idx].key != NULL && table[idx].key != tp) {
            idx = (idx + 1) & mask;
        }
        if (table[idx].key == NULL) {
            Py_INCREF(tp);  // Hold strong ref to prevent heap-type UAF
            table[idx].key = tp;
            table[idx].count = 1;
            table[idx].memory = 0;
            table[idx].fixed_size = 0;
            table[idx].sizeof_kind = 0;
            used++;
        } else {
            table[idx].count++;
        }

        if (calculate_memory) {
            int8_t kind = table[idx].sizeof_kind;
            Py_ssize_t sz = -1;
            int obj_owned = 0;
            if (kind == 0) {
                if (gc_head < 0) {
                    kind = 4;
                } else if (tp == &PyTuple_Type) {
                    kind = 1;
#if !defined(Py_GIL_DISABLED)
                } else if (tp == &PyList_Type) {
                    kind = 2;
#endif
                } else if (base_sizeof != NULL && tp->tp_itemsize == 0 &&
                           tp->tp_is_gc == NULL) {
                    // Hold strong ref to obj across BOTH the __sizeof__ probe
                    // and any fallback call_getsizeof() so mutating `objects`
                    // inside __getattribute__ cannot free obj before reuse.
                    Py_INCREF(obj);
                    obj_owned = 1;
                    PyObject* attr =
                        PyObject_GetAttr((PyObject*)tp, sizeof_str);
                    if (attr != NULL) {
                        if (attr == base_sizeof) {
                            PyObject* size_obj =
                                call_getsizeof(getsizeof, obj);
                            if (size_obj != NULL) {
                                sz = PyLong_AsSsize_t(size_obj);
                                Py_DECREF(size_obj);
                                if (sz >= 0 && !PyErr_Occurred()) {
                                    table[idx].fixed_size = sz;
                                    kind = 3;
                                } else {
                                    PyErr_Clear();
                                    sz = -1;
                                    kind = 4;
                                }
                            } else {
                                PyErr_Clear();
                                kind = 4;
                            }
                        } else {
                            kind = 4;
                        }
                        Py_DECREF(attr);
                    } else {
                        PyErr_Clear();
                        kind = 4;
                    }
                } else {
                    kind = 4;
                }
                table[idx].sizeof_kind = kind;
            }

            if (sz < 0) {
                if (kind == 1) {
                    sz = tp->tp_basicsize +
                         PyTuple_GET_SIZE(obj) * tp->tp_itemsize + gc_head;
#if !defined(Py_GIL_DISABLED)
                } else if (kind == 2) {
                    Py_ssize_t alloc = ((PyListObject*)obj)->allocated;
                    if (alloc < 0) {
                        alloc = 0;  // Guard against list.sort() temporary -1
                    }
                    sz = (Py_ssize_t)sizeof(PyListObject) +
                         alloc * (Py_ssize_t)sizeof(PyObject*) + gc_head;
#endif
                } else if (kind == 3) {
                    sz = table[idx].fixed_size;
                } else {
                    // Hold strong ref to obj across custom __sizeof__ call
                    if (!obj_owned) {
                        Py_INCREF(obj);
                        obj_owned = 1;
                    }
                    PyObject* size_obj = call_getsizeof(getsizeof, obj);
                    if (size_obj != NULL) {
                        sz = PyLong_AsSsize_t(size_obj);
                        Py_DECREF(size_obj);
                        if (sz == -1 && PyErr_Occurred()) {
                            PyErr_Clear();
                            sz = -1;
                        }
                    } else {
                        PyErr_Clear();
                    }
                }
            }

            if (obj_owned) {
                Py_DECREF(obj);
            }

            if (sz > 0) {
                table[idx].memory += (uint64_t)sz;
                total_memory += (uint64_t)sz;
            }
        }
    }

    Py_XDECREF(base_sizeof);
    Py_XDECREF(sizeof_str);
    Py_XDECREF(getsizeof);
    Py_XDECREF(sys_module);
    base_sizeof = NULL;
    sizeof_str = NULL;
    getsizeof = NULL;
    sys_module = NULL;

    // Materialize result dictionaries (only ~100-1000 unique types!)
    type_counter = PyDict_New();
    if (type_counter == NULL) {
        goto error;
    }

    if (calculate_memory) {
        type_memory = PyDict_New();
        if (type_memory == NULL) {
            goto error;
        }
    }

    for (size_t j = 0; j < cap; j++) {
        if (table[j].key == NULL) {
            continue;
        }
        const char* type_name = table[j].key->tp_name;
        PyObject* py_type_name = PyUnicode_FromString(type_name);
        if (py_type_name == NULL) {
            goto error;
        }

        uint64_t merged_cnt = table[j].count;
        PyObject* existing_cnt = PyDict_GetItem(type_counter, py_type_name);
        if (existing_cnt != NULL) {
            unsigned long long prev = PyLong_AsUnsignedLongLong(existing_cnt);
            if (prev == (unsigned long long)-1 && PyErr_Occurred()) {
                Py_DECREF(py_type_name);
                goto error;
            }
            merged_cnt += (uint64_t)prev;
        }
        PyObject* cnt_obj = PyLong_FromUnsignedLongLong(merged_cnt);
        if (cnt_obj == NULL) {
            Py_DECREF(py_type_name);
            goto error;
        }
        if (PyDict_SetItem(type_counter, py_type_name, cnt_obj) < 0) {
            Py_DECREF(cnt_obj);
            Py_DECREF(py_type_name);
            goto error;
        }
        Py_DECREF(cnt_obj);

        if (calculate_memory) {
            uint64_t merged_mem = table[j].memory;
            PyObject* existing_mem = PyDict_GetItem(type_memory, py_type_name);
            if (existing_mem != NULL) {
                unsigned long long prev_m =
                    PyLong_AsUnsignedLongLong(existing_mem);
                if (prev_m == (unsigned long long)-1 && PyErr_Occurred()) {
                    Py_DECREF(py_type_name);
                    goto error;
                }
                merged_mem += (uint64_t)prev_m;
            }
            PyObject* mem_obj = PyLong_FromUnsignedLongLong(merged_mem);
            if (mem_obj == NULL) {
                Py_DECREF(py_type_name);
                goto error;
            }
            if (PyDict_SetItem(type_memory, py_type_name, mem_obj) < 0) {
                Py_DECREF(mem_obj);
                Py_DECREF(py_type_name);
                goto error;
            }
            Py_DECREF(mem_obj);
        }

        Py_DECREF(py_type_name);
    }

    type_table_free(table, cap);
    table = NULL;

    result = PyDict_New();
    if (result == NULL) {
        goto error;
    }

    if (PyDict_SetItemString(result, "type_counter", type_counter) < 0) {
        goto error;
    }

    PyObject* total_objects_obj = PyLong_FromSsize_t(processed_objects);
    if (total_objects_obj == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(result, "total_objects", total_objects_obj) < 0) {
        Py_DECREF(total_objects_obj);
        goto error;
    }
    Py_DECREF(total_objects_obj);

    if (calculate_memory) {
        if (PyDict_SetItemString(result, "type_memory", type_memory) < 0) {
            goto error;
        }
        PyObject* total_memory_obj = PyLong_FromUnsignedLongLong(total_memory);
        if (total_memory_obj == NULL) {
            goto error;
        }
        if (PyDict_SetItemString(result, "total_memory", total_memory_obj) < 0) {
            Py_DECREF(total_memory_obj);
            goto error;
        }
        Py_DECREF(total_memory_obj);
        Py_DECREF(type_memory);
        type_memory = NULL;
    } else {
        if (PyDict_SetItemString(result, "type_memory", Py_None) < 0) {
            goto error;
        }
        PyObject* zero = PyLong_FromLong(0);
        if (zero == NULL) {
            goto error;
        }
        if (PyDict_SetItemString(result, "total_memory", zero) < 0) {
            Py_DECREF(zero);
            goto error;
        }
        Py_DECREF(zero);
    }

    Py_DECREF(type_counter);
    type_counter = NULL;

    return result;

error:
    type_table_free(table, cap);
    Py_XDECREF(base_sizeof);
    Py_XDECREF(sizeof_str);
    Py_XDECREF(type_counter);
    Py_XDECREF(type_memory);
    Py_XDECREF(sys_module);
    Py_XDECREF(getsizeof);
    Py_XDECREF(result);
    return NULL;
}

PyDoc_STRVAR(
    calculate_stats_doc,
    "calculate_stats(objects, calculate_memory=False)\n"
    "--\n\n"
    "Calculate object statistics efficiently.\n\n"
    "Args:\n"
    "    objects: List of objects to analyze\n"
    "    calculate_memory: Whether to calculate memory usage\n\n"
    "Returns:\n"
    "    Dict with type_counter, type_memory, total_objects, total_memory");

static PyMethodDef gc_stats_methods[] = {
    {"calculate_stats",
     (PyCFunction)(void (*)(void))gc_stats_calculate_stats,
     METH_VARARGS | METH_KEYWORDS,
     calculate_stats_doc},
    {NULL, NULL, 0, NULL}};

static int
gc_stats_exec(PyObject* module) {
    GCStatsState* state = get_gc_stats_state(module);
    if (state == NULL) {
        return -1;
    }

    state->initialized = 1;
    state->gc_head_size = calibrate_gc_head_size();

    if (PyModule_AddStringConstant(module, "__version__", "0.1.0") < 0) {
        return -1;
    }

    return 0;
}

static int
gc_stats_clear(PyObject* module) {
    GCStatsState* state = get_gc_stats_state(module);
    if (state) {
        state->initialized = 0;
    }
    return 0;
}

static int
gc_stats_traverse(PyObject* Py_UNUSED(module),
                  visitproc Py_UNUSED(visit),
                  void* Py_UNUSED(arg)) {
    return 0;
}

static void
gc_stats_free(void* module) {
    gc_stats_clear((PyObject*)module);
}

static PyModuleDef_Slot gc_stats_slots[] = {
    {Py_mod_exec, gc_stats_exec},
    {0, NULL},
};

static struct PyModuleDef gc_stats_module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_gc_stats",
    .m_doc = gc_stats_doc,
    .m_size = sizeof(GCStatsState),
    .m_slots = gc_stats_slots,
    .m_clear = gc_stats_clear,
    .m_free = gc_stats_free,
    .m_methods = gc_stats_methods,
    .m_traverse = gc_stats_traverse,
};

PyMODINIT_FUNC
PyInit__gc_stats(void) {
    return PyModuleDef_Init(&gc_stats_module);
}
