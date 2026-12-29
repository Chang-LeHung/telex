
#include "frame_walk.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sched.h>
#endif

#include "compat.h"
#include "fast_tree.h"
#include "inject.h"
#include "object.h"
#include "telexsys.h"
#include "tupleobject.h"


#define TELEXSYS_VERSION "0.1.0"

// Forward declaration
static Telex_time
unix_micro_time(void);


static PyObject*
Sampler_start(SamplerObject* self, PyObject* Py_UNUSED(ignored)) {

    if (Sample_Enabled(self)) {
        PyErr_Format(PyExc_RuntimeError,
                     "telexsys is already enabled, call disable first");
        return NULL;
    }

    // Set start time
    self->start_time = unix_micro_time();

    PyObject* threading_module = PyImport_ImportModule("threading");

    PyObject* thread_class =
        PyObject_GetAttrString(threading_module, "Thread");
    if (thread_class == NULL) {
        Py_DECREF(threading_module);
        return NULL;
    }

    PyObject* start_thread_func =
        PyObject_GetAttrString((PyObject*)self, "_sampling_routine");
    if (start_thread_func == NULL) {
        Py_DECREF(thread_class);
        Py_DECREF(threading_module);
        return NULL;
    }

    PyObject* kwargs = Py_BuildValue("{s:O}", "target", start_thread_func);
    if (kwargs == NULL) {
        Py_DECREF(thread_class);
        Py_DECREF(start_thread_func);
        Py_DECREF(threading_module);
        return NULL;
    }
    PyObject* thread_obj = PyObject_Call(thread_class, PyTuple_New(0), kwargs);
    Py_DECREF(kwargs);
    Py_DECREF(start_thread_func);
    Py_DECREF(thread_class);
    Py_DECREF(threading_module);

    if (thread_obj == NULL) {
        return NULL;
    }
    self->sampling_thread = thread_obj;  // onwership transferred do not free

    Sample_Enable(self);

    PyObject* result = PyObject_CallMethod(thread_obj, "start", NULL);
    if (result == NULL) {
        return NULL;
    }
    Py_DECREF(result);

    PyObject* tid = PyObject_GetAttrString(thread_obj, "_ident");
    if (tid == NULL) {
        return NULL;
    }

    self->sampling_tid = PyLong_AsUnsignedLong(tid);
    if (PyErr_Occurred()) {
        Py_DECREF(tid);
        return NULL;
    }
    Py_DECREF(tid);

    Py_RETURN_NONE;
}


static PyObject*
Sampler_stop(SamplerObject* self, PyObject* Py_UNUSED(ignored)) {
    if (!(CHECK_FALG(self, ENABLED))) {
        PyErr_SetString(PyExc_RuntimeError, "Sampler not started");
        return NULL;
    }
    Sample_Disable(self);  // signal the sampling routine to stop first

    // Set end time
    self->end_time = unix_micro_time();

    // join the thread
    PyObject* result =
        PyObject_CallMethod(self->sampling_thread, "join", NULL);
    if (result == NULL) {
        return NULL;
    }
    Py_DECREF(result);
    Py_RETURN_NONE;
}

static char*
init_std_realpath(const char* std_path) {
    if (!std_path) {
        return NULL;
    }
    char* resolved = NULL;
    PyObject* os_module = PyImport_ImportModule("os");
    if (os_module) {
        PyObject* path_obj = PyObject_GetAttrString(os_module, "path");
        if (path_obj) {
            PyObject* realpath_fn =
                PyObject_GetAttrString(path_obj, "realpath");
            if (realpath_fn && PyCallable_Check(realpath_fn)) {
                PyObject* result =
                    PyObject_CallFunction(realpath_fn, "s", std_path);
                if (result && PyUnicode_Check(result)) {
                    const char* resolved_str = PyUnicode_AsUTF8(result);
                    if (resolved_str && strcmp(resolved_str, std_path) != 0) {
                        size_t len = strlen(resolved_str);
                        resolved = (char*)malloc(len + 1);
                        if (resolved) {
                            strcpy(resolved, resolved_str);
                        }
                    }
                }
                Py_XDECREF(result);
            }
            Py_XDECREF(realpath_fn);
            Py_DECREF(path_obj);
        }
        Py_DECREF(os_module);
    }
    if (PyErr_Occurred()) {
        PyErr_Clear();
    }
    return resolved;
}

static char*
init_std_path(void) {
    char* std_path = NULL;
    PyObject* sysconfig_module = PyImport_ImportModule("sysconfig");
    if (sysconfig_module) {
        PyObject* get_path =
            PyObject_GetAttrString(sysconfig_module, "get_path");
        if (get_path && PyCallable_Check(get_path)) {
            PyObject* args = PyTuple_New(1);
            PyObject* stdlib_str = PyUnicode_FromString("stdlib");
            if (args && stdlib_str) {
                PyTuple_SetItem(args, 0, stdlib_str);
                PyObject* stdlib_path = PyObject_CallObject(get_path, args);
                if (stdlib_path && PyUnicode_Check(stdlib_path)) {
                    const char* stdlib_path_str =
                        PyUnicode_AsUTF8(stdlib_path);
                    if (stdlib_path_str) {
                        size_t len = strlen(stdlib_path_str);
                        std_path = (char*)malloc(len + 1);
                        if (std_path) {
                            strcpy(std_path, stdlib_path_str);
                        }
                    }
                    Py_DECREF(stdlib_path);
                }
                Py_DECREF(args);
            } else {
                Py_XDECREF(args);
                Py_XDECREF(stdlib_str);
            }
            Py_DECREF(get_path);
        }
        Py_DECREF(sysconfig_module);
    }
    return std_path;
}

static void
init_threading_dicts(SamplerObject* self, PyObject* threading_mod) {
    PyObject* mod = threading_mod;
    int owned = 0;
    if (mod == NULL) {
        mod = PyImport_ImportModule("threading");
        if (mod == NULL) {
            PyErr_Clear();
            return;
        }
        owned = 1;
    }
    PyObject* active = PyObject_GetAttrString(mod, "_active");
    if (active == NULL) {
        PyErr_Clear();
    }
    PyObject* limbo = PyObject_GetAttrString(mod, "_limbo");
    if (limbo == NULL) {
        PyErr_Clear();
    }
    Py_XSETREF(self->active_dict, active);
    Py_XSETREF(self->limbo_dict, limbo);
    if (owned) {
        Py_DECREF(mod);
    }
}

typedef struct {
    SamplerObject* sampler;
    FastSampleConfig cfg;
} SampleWalkCtx;

static inline void
build_sample_config(SamplerObject* self, FastSampleConfig* cfg) {
    uint32_t skip = 0;
    if (FOCUS_MODE_ENABLED(self)) {
        skip |= CODE_FLAG_STDLIB_OR_3P;
    }
    if (IGNORE_SELF_ENABLED(self)) {
        skip |= CODE_FLAG_SELF;
    }
    if (IGNORE_FROZEN_ENABLED(self)) {
        skip |= CODE_FLAG_FROZEN;
    }
    cfg->std_path = self->std_path;
    cfg->std_realpath = self->std_realpath;
    // Hold strong references across sampling so concurrent reconfiguration
    // during cold-path Python callbacks cannot free regex_tuple / dicts (C1).
    cfg->regex_tuple = self->regex_tuple;
    cfg->active_dict = self->active_dict;
    cfg->limbo_dict = self->limbo_dict;
    Py_XINCREF(cfg->regex_tuple);
    Py_XINCREF(cfg->active_dict);
    Py_XINCREF(cfg->limbo_dict);
    cfg->skip_mask = skip;
    cfg->cache_epoch = self->store ? self->store->cache_epoch : 0;
    cfg->regex_epoch = self->store ? self->store->regex_epoch : 0;
    cfg->require_regex = (cfg->regex_tuple != NULL &&
                          PyTuple_GET_SIZE(cfg->regex_tuple) > 0)
                             ? 1
                             : 0;
    cfg->tree_mode = TREE_MODE_ENABLED(self) ? 1 : 0;
}

static inline void
release_sample_config(FastSampleConfig* cfg) {
    Py_CLEAR(cfg->regex_tuple);
    Py_CLEAR(cfg->active_dict);
    Py_CLEAR(cfg->limbo_dict);
}

static int
on_thread_stack_fast(void* vctx,
                     unsigned long tid,
                     int is_main_thread,
                     const uint64_t* raw_words,
                     int depth,
                     uint64_t stack_hash) {
    SampleWalkCtx* wctx = (SampleWalkCtx*)vctx;
    if (!Sample_Enabled(wctx->sampler)) {
        return 1;  // Sampler stopped mid-walk -> skip safely
    }
    return fast_store_try_record_fast(wctx->sampler->store,
                                      &wctx->cfg,
                                      tid,
                                      is_main_thread,
                                      raw_words,
                                      depth,
                                      stack_hash);
}

static int
on_thread_stack_cold(void* vctx,
                     unsigned long tid,
                     int is_main_thread,
                     const uint64_t* raw_words,
                     int depth,
                     int pos_is_instroff,
                     uint64_t stack_hash) {
    SampleWalkCtx* wctx = (SampleWalkCtx*)vctx;
    if (!Sample_Enabled(wctx->sampler)) {
        return 0;  // Sampler stopped mid-walk -> skip safely
    }
    return fast_store_record_cold(wctx->sampler->store,
                                  &wctx->cfg,
                                  tid,
                                  is_main_thread,
                                  raw_words,
                                  depth,
                                  pos_is_instroff,
                                  stack_hash);
}


// microsecond
static Telex_time
unix_micro_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (Telex_time)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static PyObject*
_sampling_routine(SamplerObject* self, PyObject* Py_UNUSED(ignore)) {
    if (self->active_dict == NULL) {
        init_threading_dicts(self, NULL);
    }
    Telex_time sampling_start = unix_micro_time();
    long interval_us = PyLong_AsLong(self->sampling_interval);
    if (interval_us < 0) {
        interval_us = 0;
    }
    struct timespec req;
    req.tv_sec = interval_us / 1000000;
    req.tv_nsec = (interval_us % 1000000) * 1000;

    while (Sample_Enabled(self)) {
        self->sampling_times++;
        Py_BEGIN_ALLOW_THREADS;
        int ret = nanosleep(&req, NULL);
        if (ret != 0) {
            perror("telexsys: nanosleep error");
        }
        Py_END_ALLOW_THREADS;
        if (!Sample_Enabled(self)) {
            break;
        }
        Telex_time sampler_start = unix_micro_time();
        ENABLE_SAMPLING(self);
        SampleWalkCtx wctx;
        wctx.sampler = self;
        build_sample_config(self, &wctx.cfg);
        int walk_rc = telex_walk_all_threads(NULL,
                                             self->sampling_tid,
                                             wctx.cfg.tree_mode,
                                             on_thread_stack_fast,
                                             on_thread_stack_cold,
                                             &wctx);
        release_sample_config(&wctx.cfg);
        DISABLE_SAMPLING(self);
        if (walk_rc < 0) {
            return NULL;
        }
        Telex_time sampler_end = unix_micro_time();
        self->acc_sampling_time += sampler_end - sampler_start;
        if (CHECK_FALG(self, VERBOSE)) {
            printf("Telexsys Debug Info: sampling cnt: %ld, interval: %ld, "
                   "overhead time: %llu us\n",
                   self->sampling_times,
                   PyLong_AsLong(self->sampling_interval),
                   sampler_end - sampler_start);
        }
    }
    Telex_time sampling_end = unix_micro_time();
    self->life_time = sampling_end - sampling_start;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(_sampling_routine_doc,
             "The sampling routine that is run in a separate thread.");


static PyObject*
Sampler_clear_tree(SamplerObject* self, PyObject* Py_UNUSED(ignore)) {
    if (SAMPLING_ENABLED(self)) {
        PyErr_SetString(PyExc_RuntimeError,
                        "Cannot clear sampler while actively sampling");
        return NULL;
    }
    if (self->store) {
        if (fast_store_clear(self->store) < 0) {
            return NULL;
        }
    }
    self->acc_sampling_time = 0;
    self->sampling_times = 0;
    Py_RETURN_NONE;
}

static PyObject*
Sampler_save(SamplerObject* self, PyObject* const* args, Py_ssize_t nargs) {
    if (nargs != 1) {
        PyErr_SetString(PyExc_TypeError, "save() takes exactly one argument");
        return NULL;
    }
    PyObject* filename = args[0];
    if (!PyUnicode_Check(filename)) {
        PyErr_SetString(PyExc_TypeError, "filename must be a string");
        return NULL;
    }
    if (fast_store_dump_file(self->store, filename) < 0) {
        return NULL;
    }
    Py_RETURN_NONE;
}


static PyObject*
Sampler_dumps(SamplerObject* self, PyObject* Py_UNUSED(ignore)) {
    char* buf = fast_store_dumps(self->store);
    if (buf == NULL) {
        return NULL;
    }
    PyObject* result = PyUnicode_FromString(buf);
    free(buf);
    return result;
}

static PyObject*
Sampler_dump_flamegraph_payload(SamplerObject* self,
                                PyObject* args,
                                PyObject* kwargs) {
    const char* site_path = "";
    const char* work_dir = "";
    const char* package_path = "";
    const char* telex_pkg_dir = "";
    int full_path = 0;
    const char* pid_prefix = "";
    static char* kwlist[] = {"site_path",
                             "work_dir",
                             "package_path",
                             "telex_pkg_dir",
                             "full_path",
                             "pid_prefix",
                             NULL};
    if (!PyArg_ParseTupleAndKeywords(args,
                                     kwargs,
                                     "|ssssps",
                                     kwlist,
                                     &site_path,
                                     &work_dir,
                                     &package_path,
                                     &telex_pkg_dir,
                                     &full_path,
                                     &pid_prefix)) {
        return NULL;
    }
    return fast_store_dump_flamegraph_json(self->store,
                                           site_path,
                                           work_dir,
                                           package_path,
                                           telex_pkg_dir,
                                           full_path,
                                           pid_prefix);
}

static PyObject*
Sampler_get_enabled(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (CHECK_FALG(self, ENABLED)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyObject*
Sampler_join(SamplerObject* self, PyObject* Py_UNUSED(ignore)) {
    PyObject* thread = self->sampling_thread;
    PyObject* res = PyObject_CallMethod(thread, "join", NULL);
    return res;
}


static PyMethodDef Sampler_methods[] = {
    {
        "start",
        (PyCFunction)Sampler_start,
        METH_NOARGS,
        "Start the sampler",
    },
    {
        "stop",
        (PyCFunction)Sampler_stop,
        METH_NOARGS,
        "Stop the sampler",
    },
    {
        "clear",
        (PyCFunction)Sampler_clear_tree,
        METH_NOARGS,
        "Clear the stack tree",
    },
    {
        "_sampling_routine",
        (PyCFunction)_sampling_routine,
        METH_NOARGS,
        _sampling_routine_doc,
    },
    {
        "save",
        _PyCFunction_CAST(Sampler_save),
        METH_FASTCALL,
        "Save the stack tree to a file",
    },
    {
        "dumps",
        (PyCFunction)Sampler_dumps,
        METH_NOARGS,
        "Dumps the stack tree to a string",
    },
    {
        "dump_flamegraph_payload",
        (PyCFunction)(void (*)(void))Sampler_dump_flamegraph_payload,
        METH_VARARGS | METH_KEYWORDS,
        "Directly serialize the stack tree into compact FlameGraph v2 JSON payload",
    },
    {
        "enabled",
        (PyCFunction)Sampler_get_enabled,
        METH_NOARGS,
        "Get the sampling interval",
    },
    {
        "join_sampling_thread",
        (PyCFunction)Sampler_join,
        METH_NOARGS,
        "Join the sampling thread",
    },
    {NULL, NULL, 0, NULL},
};


static PyObject*
Sampler_get_sampling_interval(SamplerObject* self, void* Py_UNUSED(closure)) {
    return Py_NewRef(self->sampling_interval);
}


static int
Sampler_set_sampling_interval(SamplerObject* self,
                              PyObject* value,
                              void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete sampling_interval attribute");
        return -1;
    }
    if (!PyLong_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "sampling_interval must be an integer");
        return -1;
    }

    long interval = PyLong_AsLong(value);
    if (interval == -1 && PyErr_Occurred()) {
        return -1;
    }
    if (interval < 0) {
        PyErr_SetString(PyExc_ValueError,
                        "sampling_interval must be non-negative");
        return -1;
    }

    Py_INCREF(value);
    Py_CLEAR(self->sampling_interval);
    self->sampling_interval = value;

    return 0;
}

static PyObject*
Sampler_get_sample_thread(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (self->sampling_thread == NULL) {
        Py_RETURN_NONE;
    }
    return Py_NewRef(self->sampling_thread);
}


static PyObject*
Sampler_get_life_time(SamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromLongLong(self->life_time);
}


static PyObject*
Sampler_get_acc_sampling_time(SamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromLongLong(self->acc_sampling_time);
}


static PyObject*
Sampler_get_start_time(SamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromLongLong(self->start_time);
}


static PyObject*
Sampler_get_end_time(SamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromLongLong(self->end_time);
}


static PyObject*
Sampler_get_debug(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (CHECK_FALG(self, VERBOSE))
        Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}


static int
Sampler_set_debug(SamplerObject* self,
                  PyObject* value,
                  void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError, "Cannot delete debug attribute");
        return -1;
    }
    if (!PyBool_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "debug must be a bool");
        return -1;
    }
    if (Py_IsTrue(value)) {
        ENABLE_DEBUG(self);
    } else {
        DISABLE_DEBUG(self);
    }
    return 0;
}


static PyObject*
Sampler_get_sampling_times(SamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromLong(self->sampling_times);
}


static PyObject*
Sampler_get_ignore_frozen(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (IGNORE_FROZEN_ENABLED(self)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}


static int
Sampler_set_ignore_frozen(SamplerObject* self,
                          PyObject* value,
                          void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete ignore_frozen attribute");
        return -1;
    }
    if (!PyBool_Check(value)) {
        PyErr_Format(PyExc_TypeError, "ignore_frozen must be a bool");
        return -1;
    }
    if (Py_IsTrue(value)) {
        ENABLE_IGNORE_FROZEN(self);
    } else {
        DISABLE_IGNORE_FROZEN(self);
    }
    fast_store_invalidate_stack_cache(self->store);
    return 0;
}

static PyObject*
Sampler_get_ignore_self(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (IGNORE_SELF_ENABLED(self)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}


static int
Sampler_set_ignore_self(SamplerObject* self,
                        PyObject* value,
                        void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete ignore_self attribute");
        return -1;
    }
    if (!PyBool_Check(value)) {
        PyErr_Format(PyExc_TypeError, "ignore_self must be a bool");
        return -1;
    }
    if (Py_IsTrue(value)) {
        ENABLE_IGNORE_SELF(self);
    } else {
        DISABLE_IGNORE_SELF(self);
    }
    fast_store_invalidate_stack_cache(self->store);
    return 0;
}


static PyObject*
Sampler_get_tree_mode(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (TREE_MODE_ENABLED(self)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}


static int
Sampler_set_tree_mode(SamplerObject* self,
                      PyObject* value,
                      void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete tree_mode attribute");
        return -1;
    }
    if (!PyBool_Check(value)) {
        PyErr_Format(PyExc_TypeError, "tree_mode must be a bool");
        return -1;
    }
    if (Py_IsTrue(value)) {
        ENABLE_TREE_MODE(self);
    } else {
        DISABLE_TREE_MODE(self);
    }
    fast_store_invalidate_stack_cache(self->store);
    return 0;
}


static PyObject*
Sampler_get_focus_mode(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (FOCUS_MODE_ENABLED(self)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}


static int
Sampler_set_focus_mode(SamplerObject* self,
                       PyObject* value,
                       void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete focus_mode attribute");
        return -1;
    }
    if (!PyBool_Check(value)) {
        PyErr_Format(PyExc_TypeError, "focus_mode must be a bool");
        return -1;
    }
    if (Py_IsTrue(value)) {
        ENABLE_FOCUS_MODE(self);
    } else {
        DISABLE_FOCUS_MODE(self);
    }
    fast_store_invalidate_stack_cache(self->store);
    return 0;
}


static PyObject*
Sampler_get_regex_patterns(SamplerObject* self, void* Py_UNUSED(closure)) {
    if (self->regex_tuple == NULL) {
        Py_RETURN_NONE;
    }
    // Return a fresh list copy so external mutation cannot corrupt C state
    return PySequence_List(self->regex_tuple);
}


static int
Sampler_set_regex_patterns(SamplerObject* self,
                           PyObject* value,
                           void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete regex_patterns attribute");
        return -1;
    }
    if (value != Py_None && !PyList_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "regex_patterns must be a list or None");
        return -1;
    }

    PyObject* new_tuple = NULL;
    if (value != Py_None) {
        new_tuple = PySequence_Tuple(value);
        if (new_tuple == NULL) {
            return -1;
        }
    }
    // Invalidate caches BEFORE dropping old_tuple so any pattern __del__
    // callback cannot observe new regex_tuple with stale epochs/caches.
    PyObject* old_tuple = self->regex_tuple;
    self->regex_tuple = new_tuple;
    fast_store_invalidate_regex(self->store);
    Py_XDECREF(old_tuple);

    return 0;
}


static PyGetSetDef Sampler_getset[] = {
    {
        "sampling_interval",
        (getter)Sampler_get_sampling_interval,
        (setter)Sampler_set_sampling_interval,
        "sampling interval in nanoseconds",
        NULL,
    },
    {
        "sampling_thread",
        (getter)Sampler_get_sample_thread,
        NULL,
        "sampling thread",
        NULL,
    },
    {
        "sampler_life_time",
        (getter)Sampler_get_life_time,
        NULL,
        "life time of the sampler in nanoseconds",
        NULL,
    },
    {
        "acc_sampling_time",
        (getter)Sampler_get_acc_sampling_time,
        NULL,
        "accumulated sampling time in nanoseconds",
        NULL,
    },
    {
        "start_time",
        (getter)Sampler_get_start_time,
        NULL,
        "start time in microseconds (monotonic)",
        NULL,
    },
    {
        "end_time",
        (getter)Sampler_get_end_time,
        NULL,
        "end time in microseconds (monotonic)",
        NULL,
    },
    {
        "debug",
        (getter)Sampler_get_debug,
        (setter)Sampler_set_debug,
        "debug or not",
        NULL,
    },
    {
        "ignore_frozen",
        (getter)Sampler_get_ignore_frozen,
        (setter)Sampler_set_ignore_frozen,
        "ignore frozen frames or not",
        NULL,
    },
    {
        "ignore_self",
        (getter)Sampler_get_ignore_self,
        (setter)Sampler_set_ignore_self,
        "ignore self or not",
        NULL,
    },
    {
        "tree_mode",
        (getter)Sampler_get_tree_mode,
        (setter)Sampler_set_tree_mode,
        "tree mode or not",
        NULL,
    },
    {
        "focus_mode",
        (getter)Sampler_get_focus_mode,
        (setter)Sampler_set_focus_mode,
        "focus mode - ignore stdlib and third-party libraries",
        NULL,
    },
    {
        "regex_patterns",
        (getter)Sampler_get_regex_patterns,
        (setter)Sampler_set_regex_patterns,
        "compiled regex patterns for filtering stack traces",
        NULL,
    },
    {
        "sampling_times",
        (getter)Sampler_get_sampling_times,
        NULL,
        "sampling times of the sampler",
        NULL,
    },
    {NULL, NULL, NULL, NULL, NULL}  // Sentinel
};

// implement traverse
static int
Sampler_traverse(SamplerObject* self, visitproc visit, void* arg) {
    Py_VISIT(self->sampling_thread);
    Py_VISIT(self->sampling_interval);
    Py_VISIT(self->regex_tuple);
    Py_VISIT(self->active_dict);
    Py_VISIT(self->limbo_dict);
    if (self->store) {
        int res = fast_store_traverse(self->store, visit, arg);
        if (res != 0) {
            return res;
        }
    }
    return 0;
}


static int
Sampler_clear(SamplerObject* self) {
    Py_CLEAR(self->sampling_thread);
    Py_CLEAR(self->sampling_interval);
    Py_CLEAR(self->regex_tuple);
    Py_CLEAR(self->active_dict);
    Py_CLEAR(self->limbo_dict);
    if (self->std_path) {
        free(self->std_path);
        self->std_path = NULL;
    }
    if (self->std_realpath) {
        free(self->std_realpath);
        self->std_realpath = NULL;
    }
    // Detach self->store BEFORE fast_store_free so re-entrant GC traverse sees NULL
    FastStackStore* st = self->store;
    self->store = NULL;
    if (st) {
        fast_store_free(st);
    }
    self->sampling_times = 0;
    self->acc_sampling_time = 0;
    return 0;
}


static void
Sampler_dealloc(SamplerObject* self) {
    PyObject_GC_UnTrack(self);
    Sampler_clear(self);
    Py_TYPE(self)->tp_free((PyObject*)self);
}


static PyObject*
Sampler_new(PyTypeObject* type,
            PyObject* Py_UNUSED(args),
            PyObject* Py_UNUSED(kwds)) {
    SamplerObject* self = NULL;
    self = (SamplerObject*)type->tp_alloc(type, 0);
    if (self != NULL) {
        self->sampling_thread = NULL;
        self->regex_tuple = NULL;
        self->std_path = NULL;
        self->std_realpath = NULL;
        self->active_dict = NULL;
        self->limbo_dict = NULL;
        self->store = NULL;
        self->sampling_interval = PyLong_FromLong(10000);  // 10ms
        if (!self->sampling_interval) {
            Py_DECREF(self);
            PyErr_SetString(PyExc_RuntimeError,
                            "Failed to initialize sampling_interval");
            return NULL;
        }
        self->store = fast_store_new();
        if (!self->store) {
            Py_DECREF(self);
            PyErr_SetString(PyExc_RuntimeError, "Failed to create StackStore");
            return NULL;
        }

        // Initialize std_path and resolved realpath
        self->std_path = init_std_path();
        if (!self->std_path) {
            Py_DECREF(self);
            PyErr_SetString(PyExc_RuntimeError,
                            "Failed to initialize std_path");
            return NULL;
        }
        self->std_realpath = init_std_realpath(self->std_path);
        init_threading_dicts(self, NULL);

        return (PyObject*)self;
    }
    return NULL;
}


static PyType_Slot Sampler_slots[] = {
    {Py_tp_dealloc, Sampler_dealloc},
    {Py_tp_clear, Sampler_clear},
    {Py_tp_methods, Sampler_methods},
    {Py_tp_getset, Sampler_getset},
    {Py_tp_new, Sampler_new},
    {Py_tp_traverse, Sampler_traverse},
    {0, NULL},
};

static PyType_Spec sampler_spec = {
    .name = "_telexsys.Sampler",
    .basicsize = sizeof(SamplerObject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_BASETYPE,
    .slots = Sampler_slots,
};


static PyObject*
AsyncSampler_get_sampling_tid(SamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromUnsignedLong(self->sampling_tid);
}


static int
AsyncSampler_set_sampling_tid(SamplerObject* self,
                              PyObject* value,
                              void* Py_UNUSED(closure)) {
    if (value == NULL) {
        PyErr_SetString(PyExc_AttributeError,
                        "Cannot delete sampling_tid attribute");
        return -1;
    }
    if (!PyLong_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "sampling_tid must be an integer");
        return -1;
    }

    unsigned long tid = PyLong_AsUnsignedLong(value);
    if (tid == (unsigned long)-1 && PyErr_Occurred()) {
        return -1;
    }
    self->sampling_tid = tid;
    return 0;
}


static PyObject*
AsyncSampler_get_start_time(AsyncSamplerObject* self,
                            void* Py_UNUSED(closure)) {
    return PyLong_FromLongLong(self->base.start_time);
}


static PyObject*
AsyncSampler_get_end_time(AsyncSamplerObject* self, void* Py_UNUSED(closure)) {
    return PyLong_FromLongLong(self->base.end_time);
}


static PyGetSetDef AsyncSampler_getset[] = {
    {
        "tree_mode",
        (getter)Sampler_get_tree_mode,
        (setter)Sampler_set_tree_mode,
        "tree mode or not",
        NULL,
    },
    {
        "start_time",
        (getter)AsyncSampler_get_start_time,
        NULL,
        "The tid of the thread that is being sampled",
        NULL,
    },
    {
        "end_time",
        (getter)AsyncSampler_get_end_time,
        NULL,
        "The tid of the thread that is being sampled",
        NULL,
    },
    {
        "sampling_tid",
        (getter)AsyncSampler_get_sampling_tid,
        (setter)AsyncSampler_set_sampling_tid,
        "The tid of the thread that is being sampled",
        NULL,
    },
    {
        "sampling_interval",
        (getter)Sampler_get_sampling_interval,  // share it
        (setter)Sampler_set_sampling_interval,  // share it
        "sampling interval in nanoseconds",
        NULL,
    },
    {
        "acc_sampling_time",
        (getter)Sampler_get_acc_sampling_time,  // share it
        NULL,
        "accumulated sampling time in nanoseconds",
        NULL,
    },
    {
        "sampler_life_time",
        (getter)Sampler_get_life_time,
        NULL,
        "life time of the sampler in nanoseconds",
        NULL,
    },
    {
        "debug",
        (getter)Sampler_get_debug,  // share it
        (setter)Sampler_set_debug,  // share it
        "debug or not",
        NULL,
    },
    {
        "ignore_frozen",
        (getter)Sampler_get_ignore_frozen,  // share it
        (setter)Sampler_set_ignore_frozen,  // share it
        "ignore frozen frames or not",
        NULL,
    },
    {
        "ignore_self",
        (getter)Sampler_get_ignore_self,  // share it
        (setter)Sampler_set_ignore_self,  // share it
        "ignore self or not",
        NULL,
    },
    {
        "focus_mode",
        (getter)Sampler_get_focus_mode,  // share it
        (setter)Sampler_set_focus_mode,  // share it
        "focus mode - ignore stdlib and third-party libraries",
        NULL,
    },
    {
        "regex_patterns",
        (getter)Sampler_get_regex_patterns,  // share it
        (setter)Sampler_set_regex_patterns,  // share it
        "compiled regex patterns for filtering stack traces",
        NULL,
    },
    {
        "sampling_times",
        (getter)Sampler_get_sampling_times,  // share it
        NULL,
        "sampling times of the sampler",
        NULL,
    },
    {
        NULL,
        NULL,
        NULL,
        NULL,
        NULL,
    }  // Sentinel
};


// Ultra-fast signal-driven sampling routine.
// Uses zero-materialization frame walking + L1/L2 Complete-Stack Cache + FastTrie.
static PyObject*
AsyncSampler_async_routine(AsyncSamplerObject* self,
                           PyObject* const* args,
                           Py_ssize_t nargs) {
    SamplerObject* base = (SamplerObject*)self;

    // Check for re-entrance first - if already sampling, return immediately
    if (SAMPLING_ENABLED(base)) {
        Py_RETURN_NONE;
    }

    // Critical: ignore residual signals after stop()
    if (!Sample_Enabled(base)) {
        Py_RETURN_NONE;
    }

    ENABLE_SAMPLING(base);
    if (nargs != 2) {
        DISABLE_SAMPLING(base);
        PyErr_Format(
            PyExc_TypeError,
            "async_routine() takes 2 positional arguments but %zd were given",
            nargs);
        return NULL;
    }
    if (base->sampling_tid == 0) {
        DISABLE_SAMPLING(base);
        PyErr_SetString(PyExc_RuntimeError, "AsyncSampler's tid is not set");
        return NULL;
    }
    if (self->threading == NULL) {
        DISABLE_SAMPLING(base);
        PyErr_SetString(PyExc_ImportError, "Failed to import threading");
        return NULL;
    }

    PyObject* main_frame_obj = args[1];
    PyFrameObject* main_frame = NULL;
    if (main_frame_obj != NULL && main_frame_obj != Py_None) {
        if (!PyFrame_Check(main_frame_obj)) {
            DISABLE_SAMPLING(base);
            PyErr_SetString(
                PyExc_TypeError,
                "async_routine() argument 2 must be a frame object or None");
            return NULL;
        }
        main_frame = (PyFrameObject*)main_frame_obj;
    }

    Telex_time sampling_start = unix_micro_time();

    if (!Sample_Enabled(base)) {
        DISABLE_SAMPLING(base);
        Py_RETURN_NONE;
    }

    SampleWalkCtx wctx;
    wctx.sampler = base;
    build_sample_config(base, &wctx.cfg);

    int walk_rc = telex_walk_all_threads(main_frame,
                                         base->sampling_tid,
                                         wctx.cfg.tree_mode,
                                         on_thread_stack_fast,
                                         on_thread_stack_cold,
                                         &wctx);
    release_sample_config(&wctx.cfg);
    if (walk_rc < 0) {
        DISABLE_SAMPLING(base);
        return NULL;
    }

    Telex_time sampling_end = unix_micro_time();
    base->acc_sampling_time += sampling_end - sampling_start;
    base->sampling_times++;
    DISABLE_SAMPLING(base);
    Py_RETURN_NONE;
}


static PyObject*
AsyncSampler_start(AsyncSamplerObject* self, PyObject* Py_UNUSED(ignore)) {
    SamplerObject* base = (SamplerObject*)self;
    Sample_Enable(base);
    base->start_time = unix_micro_time();
    Py_RETURN_NONE;
}

static PyObject*
AsyncSampler_stop(AsyncSamplerObject* self, PyObject* Py_UNUSED(ignore)) {
    SamplerObject* base = (SamplerObject*)self;
    Sample_Disable(base);
    base->end_time = unix_micro_time();
    base->life_time = base->end_time - base->start_time;
    Py_RETURN_NONE;
}


static PyMethodDef AsyncSampler_methods[] = {
    {
        "start",
        (PyCFunction)AsyncSampler_start,
        METH_NOARGS,
        "Start the sampler",
    },
    {
        "stop",
        (PyCFunction)AsyncSampler_stop,
        METH_NOARGS,
        "Stop the sampler",
    },
    {
        "_async_routine",
        _PyCFunction_CAST(AsyncSampler_async_routine),
        METH_FASTCALL,
        "Async sampler routine",
    },
    {
        "save",
        _PyCFunction_CAST(Sampler_save),  // share it
        METH_FASTCALL,
        "Save the stack tree to a file",
    },
    {
        "clear",
        (PyCFunction)Sampler_clear_tree,  // share it
        METH_NOARGS,
        "Clear the stack tree",
    },
    {
        "dumps",
        (PyCFunction)Sampler_dumps,  // share it
        METH_NOARGS,
        "Dumps the stack tree to a string",
    },
    {
        "dump_flamegraph_payload",
        (PyCFunction)(void (*)(void))Sampler_dump_flamegraph_payload,
        METH_VARARGS | METH_KEYWORDS,
        "Directly serialize the stack tree into compact FlameGraph v2 JSON payload",
    },
    {
        "enabled",
        (PyCFunction)Sampler_get_enabled,  // share it
        METH_NOARGS,
        "Get the sampling interval",
    },
    {NULL, NULL, 0, NULL},
};


static int
AsyncSampler_clear(AsyncSamplerObject* self) {
    Py_CLEAR(self->base.sampling_interval);
    Py_CLEAR(self->base.regex_tuple);
    Py_CLEAR(self->base.active_dict);
    Py_CLEAR(self->base.limbo_dict);
    Py_CLEAR(self->threading);
    if (self->base.std_path) {
        free(self->base.std_path);
        self->base.std_path = NULL;
    }
    if (self->base.std_realpath) {
        free(self->base.std_realpath);
        self->base.std_realpath = NULL;
    }
    // Detach self->base.store BEFORE fast_store_free so re-entrant GC traverse sees NULL
    FastStackStore* st = self->base.store;
    self->base.store = NULL;
    if (st) {
        fast_store_free(st);
    }
    return 0;
}


static void
AsyncSampler_dealloc(AsyncSamplerObject* self) {
    PyObject_GC_UnTrack(self);
    AsyncSampler_clear(self);
    Py_TYPE(self)->tp_free((PyObject*)self);
}

static PyObject*
AsyncSampler_new(PyTypeObject* type,
                 PyObject* Py_UNUSED(args),
                 PyObject* Py_UNUSED(kwds)) {
    AsyncSamplerObject* self = NULL;
    self = (AsyncSamplerObject*)type->tp_alloc(type, 0);
    if (self != NULL) {
        self->base.sampling_tid = 0;
        self->base.regex_tuple = NULL;
        self->base.std_path = NULL;
        self->base.std_realpath = NULL;
        self->base.active_dict = NULL;
        self->base.limbo_dict = NULL;
        self->base.store = NULL;
        self->threading = NULL;
        self->base.sampling_interval = PyLong_FromLong(10000);  // 10ms
        if (!self->base.sampling_interval) {
            Py_DECREF(self);
            PyErr_SetString(PyExc_RuntimeError,
                            "Failed to initialize sampling_interval");
            return NULL;
        }
        self->base.store = fast_store_new();
        if (!self->base.store) {
            Py_DECREF(self);
            PyErr_SetString(PyExc_RuntimeError, "Failed to create StackStore");
            return NULL;
        }

        // Initialize std_path and resolved realpath
        self->base.std_path = init_std_path();
        if (!self->base.std_path) {
            Py_DECREF(self);
            PyErr_SetString(PyExc_RuntimeError,
                            "Failed to initialize std_path");
            return NULL;
        }
        self->base.std_realpath = init_std_realpath(self->base.std_path);

        self->threading = PyImport_ImportModule("threading");
        init_threading_dicts(&self->base, self->threading);
        return (PyObject*)self;
    }
    return NULL;
}


static int
AsyncSampler_traverse(AsyncSamplerObject* self, visitproc visit, void* arg) {
    Py_VISIT(self->base.sampling_interval);
    Py_VISIT(self->base.regex_tuple);
    Py_VISIT(self->base.active_dict);
    Py_VISIT(self->base.limbo_dict);
    Py_VISIT(self->threading);
    if (self->base.store) {
        int res = fast_store_traverse(self->base.store, visit, arg);
        if (res != 0) {
            return res;
        }
    }
    return 0;
}

static PyType_Slot AsyncSampler_slots[] = {
    {Py_tp_dealloc, AsyncSampler_dealloc},
    {Py_tp_clear, AsyncSampler_clear},
    {Py_tp_methods, AsyncSampler_methods},
    {Py_tp_getset, AsyncSampler_getset},
    {Py_tp_new, AsyncSampler_new},
    {Py_tp_traverse, AsyncSampler_traverse},
    {0, NULL},
};

static PyType_Spec async_sampler_spec = {
    .name = "_telexsys.AsyncSampler",
    .basicsize = sizeof(AsyncSamplerObject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_BASETYPE,
    .slots = AsyncSampler_slots,
};


PyDoc_STRVAR(telexsys_doc, "An utility module for telexsys");

PyDoc_STRVAR(
    telexsys_current_frames_doc,
    "Returns a dictionary where keys are thread IDs and values are "
    "stack frames, including all threads in all Python interpreters.");

static PyObject*
telexsys_current_frames(PyObject* Py_UNUSED(module),
                        PyObject* Py_UNUSED(args)) {
    return _PyThread_CurrentFrames();
}

PyDoc_STRVAR(telexsys_unix_microtime_doc,
             "Returns the current time in microseconds since the epoch.");

static PyObject*
telexsys_unix_microtime(PyObject* Py_UNUSED(module),
                        PyObject* Py_UNUSED(args)) {
    return PyLong_FromLongLong((long long)unix_micro_time());
}

static PyObject*
telexsys_register_main(PyObject* Py_UNUSED(module),
                       PyObject* args,
                       PyObject* kwargs) {
    if (PyTuple_Size(args) < 1) {
        PyErr_SetString(PyExc_TypeError,
                        "telexsys.register_main() takes at least one "
                        "argument (the callable)");
        return NULL;
    }
    PyObject* callable = PyTuple_GetItem(args, 0);
    if (!PyCallable_Check(callable)) {
        PyErr_SetString(
            PyExc_TypeError,
            "telexsys.register_main() first argument must be callable");
        return NULL;
    }
    PyObject* new_args = PyTuple_GetSlice(args, 1, PyTuple_Size(args));
    Py_XINCREF(kwargs);
    Py_INCREF(callable);
    int result = register_func_in_main(
        callable, new_args, kwargs);  // pass ownship of new_args and kwArgs
    if (result) {
        PyErr_Format(PyExc_RuntimeError,
                     "telexsys: Failed to register a callable in main thread");
        goto error;
    }
    Py_RETURN_NONE;
error:
    Py_XDECREF(kwargs);
    Py_XDECREF(new_args);
    return NULL;
}

PyDoc_STRVAR(telexsys_register_main_doc,
             "Register a callable in the main thread.");

static PyObject*
telexsys_yield(PyObject* Py_UNUSED(module), PyObject* Py_UNUSED(args)) {

    Py_BEGIN_ALLOW_THREADS;
    sched_yield();
    Py_END_ALLOW_THREADS;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(telexsys_yield_doc, "Yield the current thread to other threads.");

PyDoc_STRVAR(telexsys_vm_read_doc,
             "Read a variable from the specified thread's frame.\n\n"
             "Args:\n"
             "    tid: Thread ID\n"
             "    name: Variable name to read\n"
             "    level: Frame level (default 0). 0 is top frame, 1 is second "
             "from top, etc.\n\n"
             "Returns:\n"
             "    The value of the variable if found, None otherwise "
             "(including when level is too deep)");

static PyObject*
telexsys_vm_read(PyObject* Py_UNUSED(module),
                 PyObject* const* args,
                 Py_ssize_t nargs) {
    // Check argument count (2 or 3 arguments)
    if (nargs < 2 || nargs > 3) {
        PyErr_Format(PyExc_TypeError,
                     "vm_read() takes 2 or 3 arguments (%zd given)",
                     nargs);
        return NULL;
    }

    // First argument: tid (should be an integer)
    PyObject* tid_obj = args[0];
    if (!PyLong_Check(tid_obj)) {
        PyErr_SetString(PyExc_TypeError,
                        "vm_read() argument 1 must be an integer (thread ID)");
        return NULL;
    }
    unsigned long tid = PyLong_AsUnsignedLong(tid_obj);
    if (tid == (unsigned long)-1 && PyErr_Occurred()) {
        return NULL;
    }

    // Second argument: name (should be a string)
    PyObject* name_obj = args[1];
    if (!PyUnicode_Check(name_obj)) {
        PyErr_SetString(
            PyExc_TypeError,
            "vm_read() argument 2 must be a string (variable name)");
        return NULL;
    }
    const char* name = PyUnicode_AsUTF8(name_obj);
    if (name == NULL) {
        return NULL;
    }

    // Third argument: level (optional, default 0)
    long level = 0;
    if (nargs == 3) {
        PyObject* level_obj = args[2];
        if (!PyLong_Check(level_obj)) {
            PyErr_SetString(
                PyExc_TypeError,
                "vm_read() argument 3 must be an integer (frame level)");
            return NULL;
        }
        level = PyLong_AsLong(level_obj);
        if (level == -1 && PyErr_Occurred()) {
            return NULL;
        }
        if (level < 0) {
            PyErr_SetString(
                PyExc_ValueError,
                "vm_read() argument 3 (level) must be non-negative");
            return NULL;
        }
    }

    // Get all thread frames - _PyThread_CurrentFrames() returns a new reference
    PyObject* frames_dict = _PyThread_CurrentFrames();
    if (frames_dict == NULL) {
        return NULL;
    }

    // Get the frame for this tid - PyDict_GetItem returns a borrowed reference
    PyObject* frame = PyDict_GetItem(frames_dict, tid_obj);

    if (frame == NULL) {
        // Thread not found
        Py_DECREF(frames_dict);
        Py_RETURN_NONE;
    }

    // frame is a borrowed reference, so we need to incref it before releasing
    // frames_dict
    Py_INCREF(frame);
    Py_DECREF(frames_dict);  // Done with frames_dict

    // Navigate to the specified frame level
    // level=0 means top frame (current frame), level=1 means f_back, etc.
    for (long i = 0; i < level; i++) {
        PyObject* back_frame = PyObject_GetAttrString(frame, "f_back");
        Py_DECREF(frame);

        if (back_frame == NULL || back_frame == Py_None) {
            // Level is too deep, reached end of stack
            Py_XDECREF(back_frame);
            PyErr_Clear();  // Clear any attribute error
            Py_RETURN_NONE;
        }

        frame = back_frame;  // Move to the previous frame
    }

    PyObject* result = NULL;

    // Try to get locals - PyObject_GetAttrString returns a new reference
    PyObject* locals = PyObject_GetAttrString(frame, "f_locals");
    if (locals != NULL) {
#if PY_VERSION_HEX >= 0x030D0000  // Python 3.13+
        // Convert name to PyObject
        PyObject* name_obj = PyUnicode_FromString(name);
        if (name_obj == NULL) {
            Py_DECREF(locals);
            Py_DECREF(frame);
            return NULL;
        }
        // PyObject_GetItem returns a new reference, sets KeyError if not found
        PyObject* value = PyObject_GetItem(locals, name_obj);
        Py_DECREF(name_obj);
        if (value == NULL) {
            // Clear the KeyError - variable not found is not an error condition
            PyErr_Clear();
        }
#else
        // PyDict_GetItemString returns a borrowed reference, NULL if not found (no exception)
        PyObject* value = PyDict_GetItemString(locals, name);
        if (value != NULL) {
            Py_INCREF(value);  // Convert borrowed reference to new reference
        }
#endif
        if (value != NULL) {
            result = value;
            Py_DECREF(locals);
            Py_DECREF(frame);
            return result;
        }
        Py_DECREF(locals);
    } else {
        // Clear the error if f_locals doesn't exist
        PyErr_Clear();
    }

    // Try to get globals - PyObject_GetAttrString returns a new reference
    PyObject* globals = PyObject_GetAttrString(frame, "f_globals");
    if (globals != NULL) {
#if PY_VERSION_HEX >= 0x030D0000  // Python 3.13+
        // Convert name to PyObject
        PyObject* name_obj = PyUnicode_FromString(name);
        if (name_obj == NULL) {
            Py_DECREF(globals);
            Py_DECREF(frame);
            return NULL;
        }
        // PyObject_GetItem returns a new reference, sets KeyError if not found
        PyObject* value = PyObject_GetItem(globals, name_obj);
        Py_DECREF(name_obj);
        if (value == NULL) {
            // Clear the KeyError - variable not found is not an error condition
            PyErr_Clear();
        }
#else
        // PyDict_GetItemString returns a borrowed reference, NULL if not found (no exception)
        PyObject* value = PyDict_GetItemString(globals, name);
        if (value != NULL) {
            Py_INCREF(value);  // Convert borrowed reference to new reference
        }
#endif
        if (value != NULL) {
            result = value;
            Py_DECREF(globals);
            Py_DECREF(frame);
            return result;
        }
        Py_DECREF(globals);
    } else {
        // Clear the error if f_globals doesn't exist
        PyErr_Clear();
    }

    // Variable not found in either locals or globals
    Py_DECREF(frame);
    Py_RETURN_NONE;
}

PyDoc_STRVAR(telexsys_vm_write_doc,
             "Write a global variable in the specified thread's frame.\n\n"
             "Args:\n"
             "    tid: Thread ID\n"
             "    name: Variable name to write (must be in f_globals)\n"
             "    value: Value to write\n\n"
             "Returns:\n"
             "    True if write succeeded, False otherwise\n\n"
             "Note:\n"
             "    Only global variables can be modified. Local variables\n"
             "    cannot be updated because f_locals is a snapshot dict.");

static PyObject*
telexsys_vm_write(PyObject* Py_UNUSED(module),
                  PyObject* const* args,
                  Py_ssize_t nargs) {
    // Check argument count
    if (nargs != 3) {
        PyErr_Format(PyExc_TypeError,
                     "vm_write() takes exactly 3 arguments (%zd given)",
                     nargs);
        return NULL;
    }

    // First argument: tid (should be an integer)
    PyObject* tid_obj = args[0];
    if (!PyLong_Check(tid_obj)) {
        PyErr_SetString(
            PyExc_TypeError,
            "vm_write() argument 1 must be an integer (thread ID)");
        return NULL;
    }
    unsigned long tid = PyLong_AsUnsignedLong(tid_obj);
    if (tid == (unsigned long)-1 && PyErr_Occurred()) {
        return NULL;
    }

    // Second argument: name (should be a string)
    PyObject* name_obj = args[1];
    if (!PyUnicode_Check(name_obj)) {
        PyErr_SetString(
            PyExc_TypeError,
            "vm_write() argument 2 must be a string (variable name)");
        return NULL;
    }
    const char* name = PyUnicode_AsUTF8(name_obj);
    if (name == NULL) {
        return NULL;
    }

    // Third argument: value (can be any Python object)
    PyObject* value = args[2];

    // Get all thread frames - _PyThread_CurrentFrames() returns a new reference
    PyObject* frames_dict = _PyThread_CurrentFrames();
    if (frames_dict == NULL) {
        return NULL;
    }

    // Get the frame for this tid - PyDict_GetItem returns a borrowed reference
    PyObject* frame = PyDict_GetItem(frames_dict, tid_obj);

    if (frame == NULL) {
        // Thread not found
        Py_DECREF(frames_dict);
        Py_RETURN_FALSE;
    }

    // frame is a borrowed reference, so we need to incref it before releasing
    // frames_dict
    Py_INCREF(frame);
    Py_DECREF(frames_dict);  // Done with frames_dict

    int result = 0;

    // NOTE: We only support updating globals because frame locals (f_locals)
    // is a snapshot dict and modifying it doesn't affect the actual frame's
    // fast locals (C-level local variables). To modify locals, we would need
    // to use PyFrame_LocalsToFast() which is not part of the stable ABI.

    // Get globals - PyObject_GetAttrString returns a new reference
    PyObject* globals = PyObject_GetAttrString(frame, "f_globals");
    if (globals != NULL) {
#if PY_VERSION_HEX >= 0x030D0000  // Python 3.13+
        // Convert name to PyObject
        PyObject* name_obj = PyUnicode_FromString(name);
        if (name_obj == NULL) {
            Py_DECREF(globals);
            Py_DECREF(frame);
            return NULL;
        }
        // Check if variable exists in globals (sets KeyError if not found)
        PyObject* existing_value = PyObject_GetItem(globals, name_obj);
        if (existing_value != NULL) {
            // Variable exists in globals, update it
            Py_DECREF(
                existing_value);  // Don't need the value, just checked existence
            // PyObject_SetItem increfs value, so we don't need to
            result = PyObject_SetItem(globals, name_obj, value);
            Py_DECREF(name_obj);
            Py_DECREF(globals);
            Py_DECREF(frame);
            if (result == 0) {
                Py_RETURN_TRUE;
            } else {
                return NULL;  // Error occurred
            }
        } else {
            // Variable not found - clear the KeyError
            PyErr_Clear();
        }
        Py_DECREF(name_obj);
#else
        // Check if variable exists in globals (no exception if not found)
        PyObject* existing_value = PyDict_GetItemString(globals, name);
        if (existing_value != NULL) {
            // Variable exists in globals, update it
            result = PyDict_SetItemString(globals, name, value);
            Py_DECREF(globals);
            Py_DECREF(frame);
            if (result == 0) {
                Py_RETURN_TRUE;
            } else {
                return NULL;  // Error occurred
            }
        }
#endif
        Py_DECREF(globals);
    } else {
        // Clear the error if f_globals doesn't exist
        PyErr_Clear();
    }

    // Variable not found in globals
    Py_DECREF(frame);
    Py_RETURN_FALSE;
}

PyDoc_STRVAR(
    telexsys_top_namespace_doc,
    "Get the top frame's namespace (locals or globals) for a thread.\n\n"
    "Args:\n"
    "    tid: Thread ID\n"
    "    flag: 0 for locals, 1 for globals, 2 for both\n\n"
    "Returns:\n"
    "    dict: The namespace dictionary when flag is 0 or 1\n"
    "    tuple: A tuple of (locals, globals) when flag is 2\n"
    "    None: If thread not found");

static PyObject*
telexsys_top_namespace(PyObject* Py_UNUSED(module),
                       PyObject* const* args,
                       Py_ssize_t nargs) {
    // Check argument count
    if (nargs != 2) {
        PyErr_Format(PyExc_TypeError,
                     "top_namespace() takes exactly 2 arguments (%zd given)",
                     nargs);
        return NULL;
    }

    // First argument: tid (should be an integer)
    PyObject* tid_obj = args[0];
    if (!PyLong_Check(tid_obj)) {
        PyErr_SetString(
            PyExc_TypeError,
            "top_namespace() argument 1 must be an integer (thread ID)");
        return NULL;
    }

    // Second argument: flag (should be an integer, 0, 1, or 2)
    PyObject* flag_obj = args[1];
    if (!PyLong_Check(flag_obj)) {
        PyErr_SetString(
            PyExc_TypeError,
            "top_namespace() argument 2 must be an integer (0, 1, or 2)");
        return NULL;
    }
    long flag = PyLong_AsLong(flag_obj);
    if (flag != 0 && flag != 1 && flag != 2) {
        PyErr_SetString(PyExc_ValueError,
                        "top_namespace() argument 2 must be 0 (locals), 1 "
                        "(globals), or 2 (both)");
        return NULL;
    }

    // Get all thread frames - _PyThread_CurrentFrames() returns a new reference
    PyObject* frames_dict = _PyThread_CurrentFrames();
    if (frames_dict == NULL) {
        return NULL;
    }

    // Get the frame for this tid - PyDict_GetItem returns a borrowed reference
    PyObject* frame = PyDict_GetItem(frames_dict, tid_obj);

    if (frame == NULL) {
        // Thread not found
        Py_DECREF(frames_dict);
        Py_RETURN_NONE;
    }

    // frame is a borrowed reference, so we need to incref it before releasing
    // frames_dict
    Py_INCREF(frame);
    Py_DECREF(frames_dict);  // Done with frames_dict

    PyObject* result = NULL;

    if (flag == 0) {
        // Return f_locals - PyObject_GetAttrString returns a new reference
        result = PyObject_GetAttrString(frame, "f_locals");
        Py_DECREF(frame);
        if (result == NULL) {
            // Clear the error if attribute doesn't exist
            PyErr_Clear();
            Py_RETURN_NONE;
        }
        return result;  // result is already a new reference
    } else if (flag == 1) {
        // Return f_globals - PyObject_GetAttrString returns a new reference
        result = PyObject_GetAttrString(frame, "f_globals");
        Py_DECREF(frame);
        if (result == NULL) {
            // Clear the error if attribute doesn't exist
            PyErr_Clear();
            Py_RETURN_NONE;
        }
        return result;  // result is already a new reference
    } else {
        // flag == 2: Return both locals and globals as a tuple
        PyObject* locals = PyObject_GetAttrString(frame, "f_locals");
        PyObject* globals = PyObject_GetAttrString(frame, "f_globals");
        Py_DECREF(frame);

        if (locals == NULL || globals == NULL) {
            // Clear the error if attribute doesn't exist
            PyErr_Clear();
            Py_XDECREF(locals);
            Py_XDECREF(globals);
            Py_RETURN_NONE;
        }

        // Create a tuple containing (locals, globals)
        result = PyTuple_Pack(2, locals, globals);
        Py_DECREF(locals);
        Py_DECREF(globals);

        if (result == NULL) {
            return NULL;
        }

        return result;
    }
}

static PyMethodDef telexsys_methods[] = {
    {
        "current_frames",
        (PyCFunction)telexsys_current_frames,
        METH_NOARGS,
        telexsys_current_frames_doc,
    },
    {
        "unix_micro_time",
        (PyCFunction)telexsys_unix_microtime,
        METH_NOARGS,
        telexsys_unix_microtime_doc,
    },
    {
        "register_main",
        _PyCFunction_CAST(telexsys_register_main),
        METH_VARARGS | METH_KEYWORDS,
        telexsys_register_main_doc,
    },
    {
        "sched_yield",
        (PyCFunction)telexsys_yield,
        METH_NOARGS,
        telexsys_yield_doc,
    },
    {
        "vm_read",
        _PyCFunction_CAST(telexsys_vm_read),
        METH_FASTCALL,
        telexsys_vm_read_doc,
    },
    {
        "vm_write",
        _PyCFunction_CAST(telexsys_vm_write),
        METH_FASTCALL,
        telexsys_vm_write_doc,
    },
    {
        "top_namespace",
        _PyCFunction_CAST(telexsys_top_namespace),
        METH_FASTCALL,
        telexsys_top_namespace_doc,
    },
    {
        NULL,
        NULL,
        0,
        NULL,
    },
};

static int
telexsys_exec(PyObject* m) {
    if (PyModule_AddStringConstant(m, "__version__", TELEXSYS_VERSION)) {
        return -1;
    }
    if (PyModule_AddIntConstant(
            m, "_INTERNAL_FRAMES_ACTIVE", TELEX_INTERNAL_FRAMES_ACTIVE)) {
        return -1;
    }
    TeleXSysState* state = PyModule_GetState(m);
    PyObject* sampler_type = PyType_FromSpec(&sampler_spec);
    if (sampler_type == NULL) {
        return -1;
    }
    state->sampler_type = (PyTypeObject*)sampler_type;
    if (PyModule_AddObjectRef(m, "Sampler", sampler_type) < 0) {
        Py_DECREF(sampler_type);
        return -1;
    }
    PyObject* async_sampler_type = PyType_FromSpec(&async_sampler_spec);
    if (async_sampler_type == NULL) {
        Py_DECREF(sampler_type);
        return -1;
    }
    state->async_sampler_type = (PyTypeObject*)async_sampler_type;
    if (PyModule_AddObjectRef(m, "AsyncSampler", async_sampler_type) < 0) {
        Py_DECREF(sampler_type);
        Py_DECREF(async_sampler_type);
        return -1;
    }
    return 0;
}

static int
telexsys_clear(PyObject* module) {
    TeleXSysState* state = PyModule_GetState(module);
    Py_CLEAR(state->sampler_type);
    Py_CLEAR(state->async_sampler_type);
    return 0;
}

static int
telexsys_traverse(PyObject* module, visitproc visit, void* arg) {
    TeleXSysState* state = PyModule_GetState(module);
    Py_VISIT(state->sampler_type);
    Py_VISIT(state->async_sampler_type);
    return 0;
}


static void
telexsys_free(void* module) {
    telexsys_clear(module);
}

static PyModuleDef_Slot telexsys_slots[] = {
    {Py_mod_exec, telexsys_exec},
    {0, NULL},
};


static struct PyModuleDef telexsys = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_telexsys",
    .m_doc = telexsys_doc,
    .m_size = sizeof(TeleXSysState),
    .m_slots = telexsys_slots,
    .m_clear = telexsys_clear,
    .m_free = telexsys_free,
    .m_methods = telexsys_methods,
    .m_traverse = telexsys_traverse,
};


PyMODINIT_FUNC
PyInit__telexsys(void) {
    return PyModuleDef_Init(&telexsys);
}