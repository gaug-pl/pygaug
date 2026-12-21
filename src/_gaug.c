/* ========================================================================= */
/* _gaug.c — CPython extension wrapping the Gaug C API (gauglanguage.h)      */
/* =========================================================================
   Module: pygaug._gaug

   Every public function serializes through g_gaug_lock because the C API's
   value/global functions are not internally locked and must not run while
   a script executes on another thread. gaug_cancel() is the deliberate
   exception: it is lock-free by design and must NOT take our mutex, or a
   cancel from another thread would deadlock behind a running script.

   Value boxes (GaugValue*) are GC roots — every box obtained from the API
   is released with gaug_value_free() before returning to Python.        */

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "gauglanguage.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <ctype.h>

/* ------------------------------------------------------------------ */
/* interpreter state                                                   */
/* ------------------------------------------------------------------ */

static PyThread_type_lock g_gaug_lock = NULL;
static int g_initialized = 0;
static int g_shutdown = 0;

static int ensure_init(void) {
    if (g_shutdown) {
        PyErr_SetString(PyExc_RuntimeError,
                        "pygaug: interpreter was shut down; call pygaug.init() again");
        return 0;
    }
    if (!g_initialized) {
        GaugConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        gaug_init(&cfg);
        g_initialized = 1;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* GaugValue — opaque wrapper around a rooted GaugValue* box           */
/* ------------------------------------------------------------------ */

static PyObject *gaug_to_py(GaugValue *v, int depth);

typedef struct {
    PyObject_HEAD
    GaugValue *box;
} PyGaugValue;

static PyTypeObject PyGaugValueType;

static PyObject *pygaug_wrap_box(GaugValue *box) {
    if (!box) Py_RETURN_NONE;
    PyGaugValue *self = (PyGaugValue *)PyGaugValueType.tp_alloc(&PyGaugValueType, 0);
    if (!self) { gaug_value_free(box); return NULL; }
    self->box = box;
    return (PyObject *)self;
}

static const char *gaug_value_kind_name(GaugValueType t) {
    switch (t) {
        case GAUG_VALUE_NULL: return "null";
        case GAUG_VALUE_BOOL: return "bool";
        case GAUG_VALUE_NUMBER: return "number";
        case GAUG_VALUE_STRING: return "string";
        case GAUG_VALUE_BUFFER: return "buffer";
        case GAUG_VALUE_LIST: return "list";
        case GAUG_VALUE_DICT: return "dict";
        case GAUG_VALUE_FUNCTION: return "function";
        case GAUG_VALUE_BUILTIN: return "builtin";
        case GAUG_VALUE_TASK: return "task";
        case GAUG_VALUE_HANDLE: return "handle";
        case GAUG_VALUE_USERDATA: return "userdata";
        case GAUG_VALUE_BOUND: return "bound";
        case GAUG_VALUE_PARTIAL: return "partial";
        case GAUG_VALUE_SUPERTYPE: return "supertype";
        default: return "value";
    }
}

static void pygaug_value_dealloc(PyGaugValue *self) {
    if (self->box) {
        if (g_gaug_lock) {
            PyThread_acquire_lock(g_gaug_lock, 1);
            gaug_value_free(self->box);
            PyThread_release_lock(g_gaug_lock);
        } else {
            gaug_value_free(self->box);
        }
        self->box = NULL;
    }
    Py_TYPE(self)->tp_free((PyObject *)self);
}

static PyObject *pygaug_value_repr(PyGaugValue *self) {
    const char *kind = self->box ? gaug_value_kind_name(gaug_value_type(self->box)) : "dead";
    return PyUnicode_FromFormat("<GaugValue %s>", kind);
}

/* to_python(): eagerly convert the wrapped value into plain Python
   objects (same conversion get_global/call_function use). */
static PyObject *pygaug_value_to_python(PyGaugValue *self, PyObject *Py_UNUSED(ignored)) {
    if (!self->box) { PyErr_SetString(PyExc_RuntimeError, "GaugValue is dead"); return NULL; }
    PyThread_acquire_lock(g_gaug_lock, 1);
    PyObject *out = gaug_to_py(self->box, 0);
    PyThread_release_lock(g_gaug_lock);
    return out;
}

static PyMethodDef pygaug_value_methods[] = {
    {"to_python", (PyCFunction)pygaug_value_to_python, METH_NOARGS,
     "Convert the wrapped Gaug value into plain Python objects."},
    {NULL, NULL, 0, NULL}
};

static PyTypeObject PyGaugValueType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "pygaug.GaugValue",
    .tp_basicsize = sizeof(PyGaugValue),
    .tp_itemsize = 0,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_dealloc = (destructor)pygaug_value_dealloc,
    .tp_repr = (reprfunc)pygaug_value_repr,
    .tp_methods = pygaug_value_methods,
};

/* ------------------------------------------------------------------ */
/* Python -> Gaug                                                      */
/* ------------------------------------------------------------------ */

/* Returns a new rooted box, or NULL with a Python error set. */
static GaugValue *py_to_gaug(PyObject *obj, int depth) {
    if (depth > 100) {
        PyErr_SetString(PyExc_ValueError, "pygaug: value nesting too deep");
        return NULL;
    }
    /* A GaugValue wrapper passes its underlying value straight through —
       re-boxed so the caller's gaug_value_free() can't consume it. */
    if (PyObject_TypeCheck(obj, &PyGaugValueType)) {
        PyGaugValue *wv = (PyGaugValue *)obj;
        if (!wv->box) {
            PyErr_SetString(PyExc_RuntimeError, "GaugValue is dead");
            return NULL;
        }
        GaugValue *ref = gaug_value_ref(wv->box);
        if (!ref) PyErr_NoMemory();
        return ref;
    }
    if (obj == Py_None) return gaug_value(GAUG_VALUE_NULL);
    if (PyBool_Check(obj)) return gaug_value(GAUG_VALUE_BOOL, PyObject_IsTrue(obj));
    if (PyLong_Check(obj)) {
        double d = PyLong_AsDouble(obj);
        if (d == -1.0 && PyErr_Occurred()) return NULL;
        return gaug_value(GAUG_VALUE_NUMBER, d);
    }
    if (PyFloat_Check(obj)) return gaug_value(GAUG_VALUE_NUMBER, PyFloat_AS_DOUBLE(obj));
    if (PyUnicode_Check(obj)) {
        const char *utf8 = PyUnicode_AsUTF8AndSize(obj, NULL);
        if (!utf8) return NULL;
        return gaug_value(GAUG_VALUE_STRING, utf8);
    }
    if (PyBytes_Check(obj) || PyByteArray_Check(obj)) {
        Py_buffer view;
        if (PyObject_GetBuffer(obj, &view, PyBUF_SIMPLE) < 0) return NULL;
        GaugValue *box = gaug_value(GAUG_VALUE_BUFFER, (size_t)view.len);
        if (box) {
            unsigned char *dst = gaug_value_buffer_data(box);
            if (dst && view.len) memcpy(dst, view.buf, (size_t)view.len);
        }
        PyBuffer_Release(&view);
        return box;
    }
    if (PyList_Check(obj) || PyTuple_Check(obj)) {
        Py_ssize_t n = PySequence_Size(obj);
        if (n < 0) return NULL;
        GaugValue *box = gaug_value(GAUG_VALUE_LIST);
        if (!box) return NULL;
        for (Py_ssize_t i = 0; i < n; i++) {
            PyObject *item = PySequence_GetItem(obj, i);
            if (!item) { gaug_value_free(box); return NULL; }
            GaugValue *child = py_to_gaug(item, depth + 1);
            Py_DECREF(item);
            if (!child) { gaug_value_free(box); return NULL; }
            if (!gaug_value_list_push(box, child)) {
                gaug_value_free(child);
                gaug_value_free(box);
                PyErr_SetString(PyExc_RuntimeError, "pygaug: list push failed");
                return NULL;
            }
            gaug_value_free(child);   /* list_push copies the value */
        }
        return box;
    }
    if (PyDict_Check(obj)) {
        GaugValue *box = gaug_value(GAUG_VALUE_DICT);
        if (!box) return NULL;
        PyObject *key, *value;
        Py_ssize_t pos = 0;
        while (PyDict_Next(obj, &pos, &key, &value)) {
            /* Gaug keys are strings or numbers; bools are rejected (they
               are ints in Python but a distinct Gaug type). */
            if (PyBool_Check(key) ||
                (!PyUnicode_Check(key) && !PyLong_Check(key) && !PyFloat_Check(key))) {
                gaug_value_free(box);
                PyErr_SetString(PyExc_TypeError,
                                "pygaug: dict keys must be str, int, or float");
                return NULL;
            }
            GaugValue *kbox = py_to_gaug(key, depth + 1);
            GaugValue *vbox = kbox ? py_to_gaug(value, depth + 1) : NULL;
            if (!vbox) { if (kbox) gaug_value_free(kbox); gaug_value_free(box); return NULL; }
            /* set_value copies both boxes into the dict. */
            int ok = gaug_value_dict_set_value(box, kbox, vbox);
            gaug_value_free(kbox);
            gaug_value_free(vbox);
            if (!ok) {
                gaug_value_free(box);
                PyErr_SetString(PyExc_RuntimeError, "pygaug: dict set failed");
                return NULL;
            }
        }
        return box;
    }
    PyErr_Format(PyExc_TypeError,
                 "pygaug: cannot convert %s to a Gaug value", Py_TYPE(obj)->tp_name);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Gaug -> Python                                                      */
/* ------------------------------------------------------------------ */

static PyObject *gaug_to_py(GaugValue *v, int depth);

static PyObject *gaug_dict_to_py(GaugValue *dict, int depth) {
    GaugValue *keys = gaug_value_dict_keys(dict);
    if (!keys) {
        PyErr_SetString(PyExc_RuntimeError, "pygaug: dict key enumeration failed");
        return NULL;
    }
    PyObject *out = PyDict_New();
    if (!out) { gaug_value_free(keys); return NULL; }
    int n = gaug_value_list_len(keys);
    for (int i = 0; i < n; i++) {
        GaugValue *kbox = gaug_value_list_get(keys, i);
        if (!kbox) continue;
        GaugValue *vbox = gaug_value_dict_get_value(dict, kbox);
        PyObject *kpy = gaug_to_py(kbox, depth + 1);
        gaug_value_free(kbox);
        if (!kpy) goto fail;
        if (!vbox) { Py_DECREF(kpy); continue; }   /* key vanished mid-iteration */
        PyObject *vpy = gaug_to_py(vbox, depth + 1);
        gaug_value_free(vbox);
        if (!vpy) { Py_DECREF(kpy); goto fail; }
        if (PyDict_SetItem(out, kpy, vpy) < 0) {
            Py_DECREF(kpy); Py_DECREF(vpy); goto fail;
        }
        Py_DECREF(kpy); Py_DECREF(vpy);
        continue;
    fail:
        Py_DECREF(out);
        gaug_value_free(keys);
        return NULL;
    }
    gaug_value_free(keys);
    return out;
}

static PyObject *gaug_to_py(GaugValue *v, int depth) {
    if (!v) Py_RETURN_NONE;
    if (depth > 100) {
        PyErr_SetString(PyExc_ValueError, "pygaug: value nesting too deep");
        return NULL;
    }
    switch (gaug_value_type(v)) {
        case GAUG_VALUE_NULL: Py_RETURN_NONE;
        case GAUG_VALUE_BOOL: {
            int b = gaug_value_as(v, GAUG_AS_BOOL).boolean;
            if (b) Py_RETURN_TRUE; Py_RETURN_FALSE;
        }
        case GAUG_VALUE_NUMBER: {
            double d = gaug_value_as(v, GAUG_AS_NUMBER).number;
            double ip;
            if (modf(d, &ip) == 0.0 && fabs(ip) < 9007199254740992.0) {
                return PyLong_FromLongLong((long long)ip);
            }
            return PyFloat_FromDouble(d);
        }
        case GAUG_VALUE_STRING: {
            GaugValueData d = gaug_value_as(v, GAUG_AS_CSTRING);
            if (!d.cstring) Py_RETURN_NONE;
            return PyUnicode_FromString(d.cstring);
        }
        case GAUG_VALUE_BUFFER: {
            size_t size = gaug_value_buffer_size(v);
            unsigned char *data = gaug_value_buffer_data(v);
            if (!data && size) {
                PyErr_SetString(PyExc_RuntimeError, "pygaug: buffer data unavailable");
                return NULL;
            }
            return PyBytes_FromStringAndSize((const char *)data, (Py_ssize_t)size);
        }
        case GAUG_VALUE_LIST: {
            int n = gaug_value_list_len(v);
            PyObject *out = PyList_New(n < 0 ? 0 : n);
            if (!out) return NULL;
            for (int i = 0; i < n; i++) {
                GaugValue *item = gaug_value_list_get(v, i);
                PyObject *py = item ? gaug_to_py(item, depth + 1) : NULL;
                if (item) gaug_value_free(item);
                if (!py) { Py_DECREF(out); return NULL; }
                PyList_SET_ITEM(out, i, py);
            }
            return out;
        }
        case GAUG_VALUE_DICT:
            return gaug_dict_to_py(v, depth);
        default: {
            /* Functions, builtins, tasks, handles, userdata: no Python
               equivalent — expose the Gaug string form so callers at least
               see what they got. */
            GaugValueData d = gaug_value_as(v, GAUG_AS_STRING);
            if (!d.string) Py_RETURN_NONE;
            PyObject *s = PyUnicode_FromString(d.string);
            free(d.string);
            return s;
        }
    }
}

/* ------------------------------------------------------------------ */
/* module functions                                                    */
/* ------------------------------------------------------------------ */

static PyObject *pygaug_init(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    int ok;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    g_shutdown = 0;   /* init() also revives a previously shutdown runtime */
    ok = ensure_init();
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (!ok) return NULL;
    Py_RETURN_NONE;
}

static PyObject *pygaug_run(PyObject *self, PyObject *args) {
    const char *source;
    if (!PyArg_ParseTuple(args, "s", &source)) return NULL;
    if (!ensure_init()) return NULL;
    int rc;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    rc = gaug_run_string(source);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    return PyLong_FromLong(rc);
}

static PyObject *pygaug_last_error(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    const char *err = gaug_last_error();
    if (!err || !*err) Py_RETURN_NONE;
    return PyUnicode_FromString(err);
}

static PyObject *pygaug_cancel(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    gaug_cancel();   /* deliberately lock-free — safe from any thread */
    Py_RETURN_NONE;
}

static PyObject *pygaug_cancelled(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    return PyBool_FromLong(gaug_cancelled());
}

static PyObject *pygaug_exit_code(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    return PyLong_FromLong(gaug_exit_code());
}

static PyObject *pygaug_shutdown(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    if (g_initialized) { gaug_shutdown(); g_initialized = 0; }
    g_shutdown = 1;
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

/* Shared call_function impl; raw=1 returns the result as a GaugValue
   wrapper instead of converting to Python. */
static PyObject *call_function_impl(PyObject *args, int raw) {
    Py_ssize_t argc = PyTuple_GET_SIZE(args);
    if (argc < 1) {
        PyErr_SetString(PyExc_TypeError, "call_function(name, *args)");
        return NULL;
    }
    PyObject *name_obj = PyTuple_GET_ITEM(args, 0);
    if (!PyUnicode_Check(name_obj)) {
        PyErr_SetString(PyExc_TypeError, "call_function name must be str");
        return NULL;
    }
    const char *name = PyUnicode_AsUTF8AndSize(name_obj, NULL);
    if (!name) return NULL;
    if (!ensure_init()) return NULL;

    Py_ssize_t n = argc - 1;
    GaugValue **boxes = (GaugValue **)calloc((size_t)(n ? n : 1), sizeof(GaugValue *));
    if (!boxes) return PyErr_NoMemory();
    Py_ssize_t made = 0;
    for (Py_ssize_t i = 0; i < n; i++) {
        boxes[i] = py_to_gaug(PyTuple_GET_ITEM(args, i + 1), 0);
        if (!boxes[i]) goto conv_fail;
        made++;
    }

    GaugValue *result_box = NULL;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    result_box = gaug_call_function(name, (GaugValue *const *)boxes, (int)n);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS

    for (Py_ssize_t i = 0; i < made; i++) gaug_value_free(boxes[i]);
    free(boxes);

    if (!result_box) {
        const char *err = gaug_last_error();
        if (err && *err) PyErr_SetString(PyExc_RuntimeError, err);
        else PyErr_SetString(PyExc_RuntimeError, "pygaug: call_function failed");
        return NULL;
    }
    if (raw) return pygaug_wrap_box(result_box);
    PyObject *out = gaug_to_py(result_box, 0);
    gaug_value_free(result_box);
    return out;

conv_fail:
    for (Py_ssize_t i = 0; i < made; i++) gaug_value_free(boxes[i]);
    free(boxes);
    return NULL;
}

static PyObject *pygaug_call_function(PyObject *self, PyObject *args) {
    (void)self;
    return call_function_impl(args, 0);
}

static PyObject *pygaug_call_function_value(PyObject *self, PyObject *args) {
    (void)self;
    return call_function_impl(args, 1);
}

/* value(obj) — convert a Python object into a Gaug-native value object
   without converting back. The result is a GaugValue wrapper that can be
   passed to set_global/call_function/check_type or inspected via
   .to_python(). */
static PyObject *pygaug_value(PyObject *self, PyObject *args) {
    PyObject *value_obj;
    if (!PyArg_ParseTuple(args, "O", &value_obj)) return NULL;
    (void)self;
    if (!ensure_init()) return NULL;
    GaugValue *box = py_to_gaug(value_obj, 0);
    if (!box) return NULL;
    return pygaug_wrap_box(box);
}

/* get_global_value(name) — like get_global but returns the raw GaugValue
   wrapper instead of a converted Python object. */
static PyObject *pygaug_get_global_value(PyObject *self, PyObject *args) {
    PyObject *name_obj;
    if (!PyArg_ParseTuple(args, "O", &name_obj)) return NULL;
    (void)self;
    if (!PyUnicode_Check(name_obj)) {
        PyErr_SetString(PyExc_TypeError, "get_global_value name must be str");
        return NULL;
    }
    const char *name = PyUnicode_AsUTF8AndSize(name_obj, NULL);
    if (!name) return NULL;
    if (!ensure_init()) return NULL;
    GaugValue *box;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    box = gaug_get_global(name);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (!box) Py_RETURN_NONE;
    return pygaug_wrap_box(box);
}

/* exports_value() — like exports() but returns the raw exports dict as a
   GaugValue wrapper. */
static PyObject *pygaug_exports_value(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    if (!ensure_init()) return NULL;
    GaugValue *box;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    box = gaug_get_exports();
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (!box) Py_RETURN_NONE;
    return pygaug_wrap_box(box);
}

static PyObject *pygaug_set_global(PyObject *self, PyObject *args) {
    PyObject *name_obj, *value_obj;
    if (!PyArg_ParseTuple(args, "OO", &name_obj, &value_obj)) return NULL;
    if (!PyUnicode_Check(name_obj)) {
        PyErr_SetString(PyExc_TypeError, "set_global name must be str");
        return NULL;
    }
    const char *name = PyUnicode_AsUTF8AndSize(name_obj, NULL);
    if (!name) return NULL;
    if (!ensure_init()) return NULL;
    GaugValue *box = py_to_gaug(value_obj, 0);
    if (!box) return NULL;
    int ok;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    ok = gaug_set_global(name, box);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    gaug_value_free(box);   /* set_global copies the value */
    if (!ok) {
        PyErr_SetString(PyExc_RuntimeError, "pygaug: set_global failed");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *pygaug_get_global(PyObject *self, PyObject *args) {
    PyObject *name_obj;
    if (!PyArg_ParseTuple(args, "O", &name_obj)) return NULL;
    if (!PyUnicode_Check(name_obj)) {
        PyErr_SetString(PyExc_TypeError, "get_global name must be str");
        return NULL;
    }
    const char *name = PyUnicode_AsUTF8AndSize(name_obj, NULL);
    if (!name) return NULL;
    if (!ensure_init()) return NULL;
    GaugValue *box;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    box = gaug_get_global(name);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (!box) Py_RETURN_NONE;
    PyObject *out = gaug_to_py(box, 0);
    gaug_value_free(box);
    return out;
}

static PyObject *pygaug_list_functions(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    if (!ensure_init()) return NULL;
    /* Registry reads are fast — keep the GIL and just hold the gaug lock,
       since building the Python list needs the GIL. */
    PyThread_acquire_lock(g_gaug_lock, 1);
    int n = gaug_function_count();
    PyObject *out = PyList_New(n);
    if (out) {
        for (int i = 0; i < n; i++) {
            const char *fname = gaug_function_name(i);
            PyList_SET_ITEM(out, i, PyUnicode_FromString(fname ? fname : ""));
        }
    }
    PyThread_release_lock(g_gaug_lock);
    return out;
}

static PyObject *pygaug_exports(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    if (!ensure_init()) return NULL;
    GaugValue *box;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    box = gaug_get_exports();
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (!box) Py_RETURN_NONE;
    PyObject *out = gaug_to_py(box, 0);
    gaug_value_free(box);
    return out;
}

static PyObject *pygaug_list_types(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    if (!ensure_init()) return NULL;
    /* Registry reads are fast — hold the GIL and just the gaug lock. */
    PyThread_acquire_lock(g_gaug_lock, 1);
    int n = gaug_type_count();
    PyObject *out = PyList_New(n < 0 ? 0 : n);
    if (out) {
        for (int i = 0; i < n; i++) {
            PyObject *d = PyDict_New();
            if (!d) { Py_DECREF(out); out = NULL; break; }
            const char *name = gaug_type_name(i);
            const char *kind = gaug_type_kind(i);
            PyDict_SetItemString(d, "name", PyUnicode_FromString(name ? name : ""));
            PyDict_SetItemString(d, "kind", PyUnicode_FromString(kind ? kind : ""));
            PyDict_SetItemString(d, "strict", gaug_type_is_strict(i) ? Py_True : Py_False);
            PyList_SET_ITEM(out, i, d);
        }
    }
    PyThread_release_lock(g_gaug_lock);
    return out;
}

static PyObject *pygaug_check_type(PyObject *self, PyObject *args) {
    PyObject *value_obj, *ann_obj;
    if (!PyArg_ParseTuple(args, "OO", &value_obj, &ann_obj)) return NULL;
    if (!PyUnicode_Check(ann_obj)) {
        PyErr_SetString(PyExc_TypeError, "check_type annotation must be str");
        return NULL;
    }
    const char *ann = PyUnicode_AsUTF8AndSize(ann_obj, NULL);
    if (!ann) return NULL;
    if (!ensure_init()) return NULL;
    GaugValue *box = py_to_gaug(value_obj, 0);   /* needs the GIL */
    if (!box) return NULL;
    int rc;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    rc = gaug_value_fits_type(box, ann);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    gaug_value_free(box);
    if (rc < 0) {
        const char *err = gaug_last_error();
        PyErr_SetString(PyExc_RuntimeError, err && err[0] ? err : "gaug type check failed");
        return NULL;
    }
    return PyBool_FromLong(rc);
}

/* pragma_get(name) -> int: current default for a '!name' source pragma
   (-1 unknown). pragma_set(name, value) -> bool. pragma_names() -> list. */
static PyObject *pygaug_pragma_get(PyObject *self, PyObject *args) {
    const char *name;
    if (!PyArg_ParseTuple(args, "s", &name)) return NULL;
    (void)self;
    if (!ensure_init()) return NULL;
    int v;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    v = gaug_pragma_get(name);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (v < 0) {
        PyErr_Format(PyExc_KeyError, "unknown gaug pragma '%s'", name);
        return NULL;
    }
    return PyLong_FromLong(v);
}

static PyObject *pygaug_pragma_set(PyObject *self, PyObject *args) {
    const char *name;
    long value;
    if (!PyArg_ParseTuple(args, "sl", &name, &value)) return NULL;
    (void)self;
    if (!ensure_init()) return NULL;
    int ok;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    ok = gaug_pragma_set(name, (int)value);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    if (!ok) {
        PyErr_Format(PyExc_ValueError,
                     "cannot set gaug pragma '%s' to %ld", name, value);
        return NULL;
    }
    Py_RETURN_TRUE;
}

static PyObject *pygaug_pragma_names(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    if (!ensure_init()) return NULL;
    int n;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    n = gaug_pragma_count();
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    PyObject *out = PyList_New(n);
    if (!out) return NULL;
    for (int i = 0; i < n; i++) {
        const char *name;
        Py_BEGIN_ALLOW_THREADS
        PyThread_acquire_lock(g_gaug_lock, 1);
        name = gaug_pragma_name(i);
        PyThread_release_lock(g_gaug_lock);
        Py_END_ALLOW_THREADS
        PyList_SET_ITEM(out, i, PyUnicode_FromString(name ? name : ""));
    }
    return out;
}

static PyObject *pygaug_api_version(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    return PyLong_FromLong(gaug_api_version());
}

static PyObject *pygaug_set_vm_enabled(PyObject *self, PyObject *args) {
    int enabled;
    if (!PyArg_ParseTuple(args, "p", &enabled)) return NULL;
    if (!ensure_init()) return NULL;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    gaug_set_vm_enabled(enabled);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

static PyObject *pygaug_set_debug(PyObject *self, PyObject *args) {
    int enabled;
    if (!PyArg_ParseTuple(args, "p", &enabled)) return NULL;
    if (!ensure_init()) return NULL;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    gaug_set_debug(enabled);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

static PyObject *pygaug_set_filename(PyObject *self, PyObject *args) {
    const char *name;
    if (!PyArg_ParseTuple(args, "s", &name)) return NULL;
    if (!ensure_init()) return NULL;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    gaug_set_filename(name);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

static PyObject *pygaug_set_args(PyObject *self, PyObject *args) {
    PyObject *seq;
    if (!PyArg_ParseTuple(args, "O", &seq)) return NULL;
    if (!PySequence_Check(seq)) {
        PyErr_SetString(PyExc_TypeError, "set_args expects a sequence of str");
        return NULL;
    }
    Py_ssize_t n = PySequence_Size(seq);
    if (n < 0) return NULL;
    /* argv[i] points into each unicode object's UTF-8 buffer, so the
       objects must stay alive for the duration of the call — `keep`
       owns those references. */
    PyObject *keep = PyList_New(n);
    char **argv = (char **)calloc((size_t)(n ? n : 1), sizeof(char *));
    if (!keep || !argv) { Py_XDECREF(keep); free(argv); return PyErr_NoMemory(); }
    int ok = 1;
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *item = PySequence_GetItem(seq, i);
        if (!item || !PyUnicode_Check(item)) { Py_XDECREF(item); ok = 0; break; }
        const char *s = PyUnicode_AsUTF8AndSize(item, NULL);
        if (!s) { Py_DECREF(item); ok = 0; break; }
        argv[i] = (char *)s;
        PyList_SET_ITEM(keep, i, item);   /* steals the reference */
    }
    if (!ok || PyErr_Occurred()) {
        Py_DECREF(keep); free(argv);
        if (!PyErr_Occurred())
            PyErr_SetString(PyExc_TypeError, "set_args elements must be str");
        return NULL;
    }
    if (!ensure_init()) { Py_DECREF(keep); free(argv); return NULL; }
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    gaug_set_args((int)n, (const char *const *)argv);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    Py_DECREF(keep);
    free(argv);
    Py_RETURN_NONE;
}

/* ------------------------------------------------------------------ */
/* host function bridge — Python callables callable from Gaug          */
/* ------------------------------------------------------------------ */

/* gaug_register_host_function() slots are capped at 64 by the embed
   API; keep our bookkeeping table the same size. */
#define PYGAUG_MAX_HOST_FNS 64

typedef struct {
    char name[128];
    PyObject *callable;   /* owned reference; NULL = empty slot */
} PyHostReg;

static PyHostReg g_host_regs[PYGAUG_MAX_HOST_FNS];

static int pygaug_name_valid(const char *name) {
    if (!name || !*name || strlen(name) >= 64) return 0;
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '.')) return 0;
    }
    return 1;
}

/* GaugHostFn trampoline. Runs on the Gaug thread WITHOUT the GIL
   (pygaug_run releases it), so re-acquire via PyGILState_Ensure — this
   also makes nested pygaug.run() inside a callback safe. args[] boxes
   are borrowed; the returned box's ownership transfers to the embed
   dispatcher, which frees it. *error is snprintf'd by the dispatcher
   immediately, so a static buffer is sufficient (g_gaug_lock serializes
   all Gaug execution). */
static GaugValue *pygaug_host_tramp(void *user, GaugValue *const *args,
                                   int argc, const char **error) {
    PyObject *callable = (PyObject *)user;
    PyGILState_STATE gil = PyGILState_Ensure();

    PyObject *result = NULL;
    PyObject *pyargs = PyTuple_New(argc > 0 ? argc : 0);
    if (pyargs) {
        int ok = 1;
        for (int i = 0; i < argc && ok; i++) {
            PyObject *a = gaug_to_py(args[i], 0);
            if (!a) { ok = 0; break; }
            PyTuple_SET_ITEM(pyargs, i, a);
        }
        if (ok) result = PyObject_CallObject(callable, pyargs);
        Py_DECREF(pyargs);
    }
    if (result) {
        GaugValue *box = py_to_gaug(result, 0);
        Py_DECREF(result);
        if (box) {
            PyGILState_Release(gil);
            return box;
        }
    }

    static char errbuf[512];
    errbuf[0] = '\0';
    PyObject *etype = NULL, *evalue = NULL, *etb = NULL;
    PyErr_Fetch(&etype, &evalue, &etb);
    if (evalue) {
        PyObject *s = PyObject_Str(evalue);
        if (s) {
            const char *u = PyUnicode_AsUTF8(s);
            if (u) snprintf(errbuf, sizeof errbuf, "pygaug host function: %s", u);
            Py_DECREF(s);
        }
    }
    Py_XDECREF(etype);
    Py_XDECREF(evalue);
    Py_XDECREF(etb);
    if (!errbuf[0])
        snprintf(errbuf, sizeof errbuf, "pygaug host function failed");
    if (error) *error = errbuf;
    PyGILState_Release(gil);
    return NULL;
}

/* Core of register("func", name, callable): bookkeeping slot + trampoline
   registration. Returns 1 on success; 0 with a Python exception set. */
static int pygaug_host_fn_register(const char *name, PyObject *fn) {
    if (!pygaug_name_valid(name)) {
        PyErr_SetString(PyExc_ValueError,
                        "register name must be 1-63 chars of "
                        "letters, digits, '_' or '.'");
        return 0;
    }
    if (!ensure_init()) return 0;

    /* Reserve bookkeeping under the GIL: find the name's slot (or an
       empty one), take our own reference on the callable. The slot is
       committed only after the Gaug-side registration succeeds. */
    PyHostReg *slot = NULL;
    PyHostReg *empty = NULL;
    for (int i = 0; i < PYGAUG_MAX_HOST_FNS; i++) {
        if (g_host_regs[i].callable && !strcmp(g_host_regs[i].name, name)) {
            slot = &g_host_regs[i];
            break;
        }
        if (!empty && !g_host_regs[i].callable) empty = &g_host_regs[i];
    }
    if (!slot) {
        if (!empty) {
            PyErr_SetString(PyExc_RuntimeError,
                            "pygaug: host function table full (64)");
            return 0;
        }
        slot = empty;
        memset(slot, 0, sizeof *slot);
        snprintf(slot->name, sizeof slot->name, "%s", name);
    }
    PyObject *old = slot->callable;
    Py_INCREF(fn);
    slot->callable = fn;   /* provisional — rolled back if register fails */

    /* gaug_register_host_function is pure C table/env work: it needs
       g_gaug_lock but NOT the GIL. Release the GIL first so a running
       script's trampoline can never deadlock against us. */
    int ok;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    ok = gaug_register_host_function(name, pygaug_host_tramp, fn);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS

    if (!ok) {
        slot->callable = old;
        Py_DECREF(fn);
        PyErr_Format(PyExc_RuntimeError,
                     "pygaug: cannot register host function '%s' "
                     "(name collision or table full)", name);
        return 0;
    }
    Py_XDECREF(old);
    return 1;
}

/* Remove one of our host-function registrations by name; returns 1 when a
   slot was found and cleared (Gaug-side unregister attempted). */
static int pygaug_host_fn_unregister(const char *name) {
    PyHostReg *slot = NULL;
    for (int i = 0; i < PYGAUG_MAX_HOST_FNS; i++)
        if (g_host_regs[i].callable && !strcmp(g_host_regs[i].name, name)) {
            slot = &g_host_regs[i];
            break;
        }
    if (!slot) return 0;
    PyObject *fn = slot->callable;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    gaug_unregister_host_function(name);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    slot->callable = NULL;
    Py_DECREF(fn);
    return 1;
}

/* Shared 'publish a value as a Gaug global' core for register(). */
static int pygaug_do_set_global(const char *name, PyObject *value_obj) {
    GaugValue *box = py_to_gaug(value_obj, 0);
    if (!box) return 0;
    int ok;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    ok = gaug_set_global(name, box);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    gaug_value_free(box);   /* set_global copies the value */
    if (!ok) {
        PyErr_SetString(PyExc_RuntimeError, "pygaug: set_global failed");
        return 0;
    }
    return 1;
}

/* Publish `vbox` at dotted `path` under the Gaug lock. */
static int pygaug_locked_set_global(const char *path, GaugValue *vbox) {
    int ok;
    Py_BEGIN_ALLOW_THREADS
    PyThread_acquire_lock(g_gaug_lock, 1);
    ok = gaug_set_global(path, vbox);
    PyThread_release_lock(g_gaug_lock);
    Py_END_ALLOW_THREADS
    return ok;
}

/* register("class", name, value): a GaugValue publishes as-is (a real
   Gaug class/dict); a Python dict becomes a Gaug dict in the GLOBAL
   namespace whose callable members are host functions reachable as
   Name.member(...) — `this` is NOT bound, methods receive only their
   explicit arguments. Members are published via dotted set_global so
   everything lands in one dict (host-fn registration alone would put
   'Name' in the readonly builtin namespace instead). */
static int pygaug_class_register(const char *name, PyObject *value_obj) {
    if (PyObject_TypeCheck(value_obj, &PyGaugValueType))
        return pygaug_do_set_global(name, value_obj);
    if (!PyDict_Check(value_obj)) {
        PyErr_SetString(PyExc_TypeError,
                        "register('class', ...) value must be a dict or GaugValue");
        return 0;
    }
    if (!pygaug_name_valid(name)) {
        PyErr_SetString(PyExc_ValueError,
                        "register name must be 1-63 chars of "
                        "letters, digits, '_' or '.'");
        return 0;
    }
    if (!ensure_init()) return 0;

    /* Drop stale 'name.*' member host-functions from a previous
       registration of the same class name. */
    size_t nl = strlen(name);
    for (int i = 0; i < PYGAUG_MAX_HOST_FNS; i++) {
        if (g_host_regs[i].callable &&
            strncmp(g_host_regs[i].name, name, nl) == 0 &&
            g_host_regs[i].name[nl] == '.')
            pygaug_host_fn_unregister(g_host_regs[i].name);
    }

    /* Create the root dict first: registering 'name.member' host
       functions would otherwise create a readonly 'name' dict in the
       builtin namespace, and a same-named const there makes the global
       publish fail. The global dict shadows it for scripts. */
    GaugValue *root = gaug_value(GAUG_VALUE_DICT);
    if (!root) { PyErr_NoMemory(); return 0; }
    int pok = pygaug_locked_set_global(name, root);
    gaug_value_free(root);
    if (!pok) {
        PyErr_SetString(PyExc_RuntimeError,
                        "pygaug: cannot create class dict "
                        "(name collision or const binding)");
        return 0;
    }

    PyObject *key, *member;
    Py_ssize_t pos = 0;
    char mname[160];
    while (PyDict_Next(value_obj, &pos, &key, &member)) {
        if (!PyUnicode_Check(key)) {
            PyErr_SetString(PyExc_TypeError,
                            "register('class', ...) member names must be str");
            return 0;
        }
        const char *kstr = PyUnicode_AsUTF8(key);
        if (!kstr) return 0;
        if (snprintf(mname, sizeof mname, "%s.%s", name, kstr) >=
            (int)sizeof mname) {
            PyErr_Format(PyExc_ValueError,
                         "register('class', ...) member name too long: '%s'", kstr);
            return 0;
        }
        GaugValue *vbox;
        if (PyCallable_Check(member)) {
            if (!pygaug_host_fn_register(mname, member)) return 0;
            /* Resolve the just-published builtin back into a value box —
               builtin_env lookup needs the Gaug lock. */
            Py_BEGIN_ALLOW_THREADS
            PyThread_acquire_lock(g_gaug_lock, 1);
            vbox = gaug_value(GAUG_VALUE_BUILTIN, mname);
            PyThread_release_lock(g_gaug_lock);
            Py_END_ALLOW_THREADS
            if (!vbox) {
                PyErr_Format(PyExc_RuntimeError,
                             "pygaug: cannot resolve host function '%s'", mname);
                return 0;
            }
        } else {
            vbox = py_to_gaug(member, 0);
            if (!vbox) return 0;
        }
        pok = pygaug_locked_set_global(mname, vbox);
        gaug_value_free(vbox);
        if (!pok) {
            PyErr_Format(PyExc_RuntimeError,
                         "pygaug: cannot publish class member '%s'", mname);
            return 0;
        }
    }
    return 1;
}

/* register(kind, name, value) — unified host->Gaug publishing:
     "func"  callable -> host function (Name(...) in scripts);
             GaugValue -> published as a global (e.g. a Gaug function
             obtained from exports_value()/get_global_value()).
     "var"/"const" -> published as a mutable Gaug global (Gaug globals
             have no const flag — "const" is accepted for symmetry).
     "class" GaugValue -> published as-is; dict -> Gaug dict whose
             callable members become Name.member(...) host functions. */
static PyObject *pygaug_register(PyObject *self, PyObject *args) {
    const char *kind, *name;
    PyObject *value_obj;
    if (!PyArg_ParseTuple(args, "ssO", &kind, &name, &value_obj)) return NULL;
    (void)self;
    if (!pygaug_name_valid(name)) {
        PyErr_SetString(PyExc_ValueError,
                        "register name must be 1-63 chars of "
                        "letters, digits, '_' or '.'");
        return NULL;
    }

    int ok;
    if (!strcmp(kind, "func")) {
        if (PyCallable_Check(value_obj)) {
            ok = pygaug_host_fn_register(name, value_obj);
        } else if (PyObject_TypeCheck(value_obj, &PyGaugValueType)) {
            ok = pygaug_do_set_global(name, value_obj);
        } else {
            PyErr_SetString(PyExc_TypeError,
                            "register('func', ...) value must be callable or GaugValue");
            return NULL;
        }
    } else if (!strcmp(kind, "var") || !strcmp(kind, "const")) {
        ok = pygaug_do_set_global(name, value_obj);
    } else if (!strcmp(kind, "class")) {
        ok = pygaug_class_register(name, value_obj);
    } else {
        PyErr_Format(PyExc_ValueError,
                     "register kind must be 'func', 'var', 'const', or 'class' (got '%s')",
                     kind);
        return NULL;
    }
    if (!ok) return NULL;
    Py_RETURN_NONE;
}

static PyObject *pygaug_unregister_function(PyObject *self, PyObject *args) {
    const char *name;
    if (!PyArg_ParseTuple(args, "s", &name)) return NULL;
    (void)self;
    if (!ensure_init()) return NULL;
    if (!pygaug_host_fn_unregister(name)) {
        PyErr_Format(PyExc_KeyError, "no host function named '%s'", name);
        return NULL;
    }
    Py_RETURN_TRUE;
}

static PyObject *pygaug_host_functions(PyObject *self, PyObject *args) {
    (void)self; (void)args;
    PyObject *out = PyList_New(0);
    if (!out) return NULL;
    for (int i = 0; i < PYGAUG_MAX_HOST_FNS; i++)
        if (g_host_regs[i].callable) {
            PyObject *s = PyUnicode_FromString(g_host_regs[i].name);
            if (s) { PyList_Append(out, s); Py_DECREF(s); }
        }
    return out;
}

/* ------------------------------------------------------------------ */
/* module init                                                         */
/* ------------------------------------------------------------------ */

static PyMethodDef pygaug_methods[] = {
    {"init", pygaug_init, METH_NOARGS,
     "Initialize the Gaug interpreter (idempotent; also called lazily)."},
    {"run", pygaug_run, METH_VARARGS,
     "run(source: str) -> int\\n"
     "Execute Gaug source. Returns 0 (GAUG_OK), 1 (parse error), or\\n"
     "2 (runtime error); see last_error() for details."},
    {"last_error", pygaug_last_error, METH_NOARGS,
     "-> str | None: message from the most recent failed run/call."},
    {"cancel", pygaug_cancel, METH_NOARGS,
     "Request cooperative cancellation of the running script.\\n"
     "Safe to call from any thread, including while run() is in progress."},
    {"cancelled", pygaug_cancelled, METH_NOARGS,
     "-> bool: whether the most recent run ended via cancel()."},
    {"exit_code", pygaug_exit_code, METH_NOARGS,
     "-> int: the code passed to runtime.os.exit(), or 0."},
    {"shutdown", pygaug_shutdown, METH_NOARGS,
     "Shut the interpreter down. init() brings it back."},
    {"call_function", pygaug_call_function, METH_VARARGS,
     "call_function(name: str, *args) -> object\\n"
     "Call a Gaug function declared by a previous run() and convert its\\n"
     "return value to Python. Raises RuntimeError on Gaug errors."},
    {"call_function_value", pygaug_call_function_value, METH_VARARGS,
     "call_function_value(name: str, *args) -> GaugValue\\n"
     "Like call_function but returns the raw GaugValue wrapper."},
    {"value", pygaug_value, METH_VARARGS,
     "value(obj) -> GaugValue\\n"
     "Convert a Python object into a Gaug-native value object without\\n"
     "converting back. Pass it to set_global/call_function/check_type."},
    {"set_global", pygaug_set_global, METH_VARARGS,
     "set_global(name: str, value)\\n"
     "Publish a Python value as a Gaug global (dotted names create nested\\n"
     "dicts). value may be None/bool/int/float/str/bytes/list/tuple/dict."},
    {"get_global", pygaug_get_global, METH_VARARGS,
     "get_global(name: str) -> object | None\\n"
     "Read a Gaug global back into Python."},
    {"get_global_value", pygaug_get_global_value, METH_VARARGS,
     "get_global_value(name: str) -> GaugValue | None\\n"
     "Like get_global but returns the raw GaugValue wrapper."},
    {"list_functions", pygaug_list_functions, METH_NOARGS,
     "-> list[str]: names of functions defined by run() sources, in\\n"
     "definition order."},
    {"exports", pygaug_exports, METH_NOARGS,
     "Return the exports dict of the last-run source (or None)."},
    {"exports_value", pygaug_exports_value, METH_NOARGS,
     "Like exports() but returns the raw GaugValue wrapper."},
    {"list_types", pygaug_list_types, METH_NOARGS,
     "-> list[dict]: {name, kind, strict} for every registered Gaug type."},
    {"check_type", pygaug_check_type, METH_VARARGS,
     "check_type(value, annotation: str) -> bool\\n"
     "Whether a Python value satisfies a Gaug type annotation "
     "('number', '*u64', 'list{int}', ...)."},
    {"pragma_get", pygaug_pragma_get, METH_VARARGS,
     "pragma_get(name: str) -> int: default for a '!name' source pragma."},
    {"pragma_set", pygaug_pragma_set, METH_VARARGS,
     "pragma_set(name: str, value: int) -> bool: set a pragma default."},
    {"pragma_names", pygaug_pragma_names, METH_NOARGS,
     "-> list[str]: names of settable pragmas."},
    {"api_version", pygaug_api_version, METH_NOARGS,
     "-> int: embedded Gaug C API version."},
    {"set_vm_enabled", pygaug_set_vm_enabled, METH_VARARGS,
     "set_vm_enabled(bool): use the bytecode VM (default) or tree-walker."},
    {"set_debug", pygaug_set_debug, METH_VARARGS,
     "set_debug(bool): trace tokens and execution to stderr."},
    {"set_filename", pygaug_set_filename, METH_VARARGS,
     "set_filename(str): label shown in Gaug diagnostics."},
    {"set_args", pygaug_set_args, METH_VARARGS,
     "set_args(seq[str]): script arguments visible to runtime.args."},
    {"register", pygaug_register, METH_VARARGS,
     "register(kind: str, name: str, value)\n"
     "Publish a Python object into Gaug. kind is 'func' (callable ->\n"
     "host function callable from scripts; GaugValue -> global),\n"
     "'var'/'const' (any convertible value -> mutable global), or\n"
     "'class' (GaugValue -> global; dict -> Gaug dict whose callable\n"
     "members become Name.member(...) host functions). Names: 1-63\n"
     "chars of letters, digits, '_' or '.' (dotted = module paths)."},
    {"unregister_function", pygaug_unregister_function, METH_VARARGS,
     "unregister_function(name: str) -> bool\n"
     "Remove a Python-registered host function from Gaug."},
    {"host_functions", pygaug_host_functions, METH_NOARGS,
     "-> list[str]: names of Python callables registered as host functions."},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef pygaug_module = {
    PyModuleDef_HEAD_INIT,
    "_gaug",
    "Low-level CPython bindings for the Gaug language runtime.",
    -1,
    pygaug_methods
};

PyMODINIT_FUNC PyInit__gaug(void) {
    if (PyType_Ready(&PyGaugValueType) < 0) return NULL;
    PyObject *m = PyModule_Create(&pygaug_module);
    if (!m) return NULL;
    g_gaug_lock = PyThread_allocate_lock();
    if (!g_gaug_lock) {
        Py_DECREF(m);
        return PyErr_NoMemory();
    }
    Py_INCREF(&PyGaugValueType);
    if (PyModule_AddObject(m, "GaugValue", (PyObject *)&PyGaugValueType) < 0) {
        Py_DECREF(m);
        return NULL;
    }
    return m;
}
