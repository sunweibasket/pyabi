/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: api.cpp
 * Description: Code, object, call, GIL token and result entry points.
 *
 ** ############################################################################################# */
#include "internal.hpp"

#include <memory>

namespace pyabi {
namespace {

/* Converted positional arguments laid out for vectorcall: slot 0 is scratch space so CPython may
   use PY_VECTORCALL_ARGUMENTS_OFFSET to prepend `self` without copying. */
class Arguments {
public:
    Arguments(const pyabi_value* args, int64_t count) {
        if (count < 0) fail(PYABI_ERR_ARG, "argument count is negative");
        if (count > 0 && !args) fail(PYABI_ERR_ARG, "arguments are null");
        if (count + 1 > kInline) {
            heap_.reset(new PyObject*[static_cast<size_t>(count) + 1]);
            slots_ = heap_.get();
        }
        slots_[0] = nullptr;
        for (int64_t index = 0; index < count; ++index) {
            slots_[index + 1] = to_python(args[index]).release();
            converted_ = index + 1;
        }
    }
    Arguments(const Arguments&) = delete;
    Arguments& operator=(const Arguments&) = delete;
    ~Arguments() {
        for (int64_t index = 1; index <= converted_; ++index) Py_XDECREF(slots_[index]);
    }

    PyObject* const* data() const { return slots_ + 1; }
    PyObject* at(int64_t index) const { return slots_[index + 1]; }
    size_t vector_size() const { return static_cast<size_t>(converted_) | PY_VECTORCALL_ARGUMENTS_OFFSET; }

private:
    static constexpr int64_t kInline = 9;
    PyObject* inline_[kInline];
    PyObject** slots_ = inline_;
    std::unique_ptr<PyObject*[]> heap_;
    int64_t converted_ = 0;
};

pyabi_result* build_result(PyObject* returned, const pyabi_value* args, const Arguments& converted, int64_t nargs) {
    std::unique_ptr<pyabi_result> result(new pyabi_result());
    snapshot(returned, result->value, result->arena, 0);
    result->nargs = nargs;
    for (int64_t index = 0; index < nargs; ++index) {
        if ((args[index].flags & PYABI_CAPTURE) == 0) continue;
        if (!result->args) {
            void* memory = result->arena.allocate(static_cast<size_t>(nargs) * sizeof(const pyabi_value*), alignof(const pyabi_value*));
            result->args = static_cast<const pyabi_value**>(memory);
            for (int64_t clear = 0; clear < nargs; ++clear) result->args[clear] = nullptr;
        }
        pyabi_value* value = result->arena.values(1);
        snapshot(converted.at(index), *value, result->arena, 0);
        result->args[index] = value;
    }
    return result.release();
}

/* Requires the GIL. `method` selects object.method(*args) instead of callable(*args). */
void invoke(PyObject* callable, const char* method, const pyabi_value* args, int64_t nargs, pyabi_result** out) {
    Arguments converted(args, nargs);

    Ref target;
    if (method) {
        PyObject* bound = nullptr;
        const int found = PyObject_GetOptionalAttrString(callable, method, &bound);
        if (found < 0) raise_pending();
        if (found == 0) fail(PYABI_ERR_NOT_FOUND, "method does not exist");
        target.reset(bound);
        callable = bound;
    }

    Ref returned(PyObject_Vectorcall(callable, converted.data(), converted.vector_size(), nullptr));
    Ref exception;
    if (!returned) exception.reset(PyErr_GetRaisedException());

    /* The function ran: the result is produced even when it raised, so outputs appended before
       the exception are not lost. */
    if (out) *out = build_result(returned.get(), args, converted, nargs);
    if (exception) throw describe(exception.get(), PYABI_ERR_PYTHON);
}

PyObject* main_dict() {
    PyObject* module = PyImport_AddModuleRef("__main__");
    if (!module) raise_pending(PYABI_ERR_STATE);
    Ref owner(module);
    return PyModule_GetDict(module);  /* borrowed; the module stays alive in sys.modules */
}

pyabi_object* adopt(Ref value) {
    pyabi_object* handle = new pyabi_object();
    handle->value = value.release();
    return handle;
}

void require_object(const pyabi_object* object) {
    if (!object || !object->value) fail(PYABI_ERR_ARG, "object handle is null or released");
}

void require_name(const char* name, const char* message) {
    if (!name || !*name) fail(PYABI_ERR_ARG, message);
}

}  // namespace
}  // namespace pyabi

using pyabi::Entry;
using pyabi::Ref;
using pyabi::fail;
using pyabi::guard;

/* ---------------------------------------------------------------------------------------------
 * Code
 * ------------------------------------------------------------------------------------------- */

int pyabi_exec(const char* code) {
    return guard([&] {
        if (!code) fail(PYABI_ERR_ARG, "code is null");
        Entry entry;
        PyObject* globals = pyabi::main_dict();
        Ref result(PyRun_String(code, Py_file_input, globals, globals));
        if (!result) pyabi::raise_pending();
    });
}

int pyabi_eval(const char* expression, pyabi_result** out) {
    if (out) *out = nullptr;
    return guard([&] {
        if (!expression) fail(PYABI_ERR_ARG, "expression is null");
        if (!out) fail(PYABI_ERR_ARG, "result output is null");
        Entry entry;
        PyObject* globals = pyabi::main_dict();
        Ref value(PyRun_String(expression, Py_eval_input, globals, globals));
        if (!value) pyabi::raise_pending();
        std::unique_ptr<pyabi_result> result(new pyabi_result());
        pyabi::snapshot(value.get(), result->value, result->arena, 0);
        *out = result.release();
    });
}

/* ---------------------------------------------------------------------------------------------
 * Objects
 * ------------------------------------------------------------------------------------------- */

int pyabi_import(const char* module, pyabi_object** out) {
    if (out) *out = nullptr;
    return guard([&] {
        pyabi::require_name(module, "module name is empty");
        if (!out) fail(PYABI_ERR_ARG, "object output is null");
        Entry entry;
        Ref imported(PyImport_ImportModule(module));
        if (!imported) {
            Ref exception(PyErr_GetRaisedException());
            if (!exception) fail(PYABI_ERR_PYTHON, "import failed without an exception");
            const int code = pyabi::module_missing(exception.get(), module) ? PYABI_ERR_NOT_FOUND : PYABI_ERR_PYTHON;
            throw pyabi::describe(exception.get(), code);
        }
        *out = pyabi::adopt(std::move(imported));
    });
}

int pyabi_getattr(pyabi_object* object, const char* name, pyabi_object** out) {
    if (out) *out = nullptr;
    return guard([&] {
        pyabi::require_object(object);
        pyabi::require_name(name, "attribute name is empty");
        if (!out) fail(PYABI_ERR_ARG, "object output is null");
        Entry entry;
        Ref value(PyObject_GetAttrString(object->value, name));
        if (!value) pyabi::raise_lookup();
        *out = pyabi::adopt(std::move(value));
    });
}

int pyabi_getitem(pyabi_object* object, const pyabi_value* key, pyabi_object** out) {
    if (out) *out = nullptr;
    return guard([&] {
        pyabi::require_object(object);
        if (!key) fail(PYABI_ERR_ARG, "key is null");
        if (!out) fail(PYABI_ERR_ARG, "object output is null");
        Entry entry;
        Ref native_key = pyabi::to_python(*key);
        Ref value(PyObject_GetItem(object->value, native_key.get()));
        if (!value) pyabi::raise_lookup();
        *out = pyabi::adopt(std::move(value));
    });
}

int pyabi_setitem(pyabi_object* object, const pyabi_value* key, const pyabi_value* value) {
    return guard([&] {
        pyabi::require_object(object);
        if (!key || !value) fail(PYABI_ERR_ARG, "key or value is null");
        Entry entry;
        Ref native_key = pyabi::to_python(*key);
        Ref native_value = pyabi::to_python(*value);
        if (PyObject_SetItem(object->value, native_key.get(), native_value.get()) < 0) pyabi::raise_pending();
    });
}

int pyabi_new(const pyabi_value* value, pyabi_object** out) {
    if (out) *out = nullptr;
    return guard([&] {
        if (!value) fail(PYABI_ERR_ARG, "value is null");
        if (!out) fail(PYABI_ERR_ARG, "object output is null");
        Entry entry;
        *out = pyabi::adopt(pyabi::to_python(*value));
    });
}

int pyabi_read(pyabi_object* object, pyabi_result** out) {
    if (out) *out = nullptr;
    return guard([&] {
        pyabi::require_object(object);
        if (!out) fail(PYABI_ERR_ARG, "result output is null");
        Entry entry;
        std::unique_ptr<pyabi_result> result(new pyabi_result());
        pyabi::snapshot(object->value, result->value, result->arena, 0);
        *out = result.release();
    });
}

void pyabi_release(pyabi_object* object) {
    if (!object) return;
    PyObject* value = object->value;
    object->value = nullptr;
    delete object;
    if (!value) return;

    using pyabi::State;
    const State state = pyabi::g_runtime.state.load(std::memory_order_seq_cst);
    if (state != State::open && state != State::closing) return;  /* finalization owns it */
    if (pyabi::holds_gil()) {
        Py_DECREF(value);
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(pyabi::g_runtime.garbage_mutex);
        pyabi::g_runtime.garbage.push_back(value);
        pyabi::g_runtime.garbage_pending.store(true, std::memory_order_release);
    }
    catch (...) {
        /* Out of memory while queueing: leaking one reference is the only safe choice here. */
    }
}

/* ---------------------------------------------------------------------------------------------
 * Calls
 * ------------------------------------------------------------------------------------------- */

int pyabi_call(pyabi_object* function, const pyabi_value* args, int64_t nargs, pyabi_result** out) {
    if (out) *out = nullptr;
    return guard([&] {
        pyabi::require_object(function);
        Entry entry;
        pyabi::invoke(function->value, nullptr, args, nargs, out);
    });
}

int pyabi_call_method(pyabi_object* object, const char* method, const pyabi_value* args, int64_t nargs,
                      pyabi_result** out) {
    if (out) *out = nullptr;
    return guard([&] {
        pyabi::require_object(object);
        pyabi::require_name(method, "method name is empty");
        Entry entry;
        pyabi::invoke(object->value, method, args, nargs, out);
    });
}

/* ---------------------------------------------------------------------------------------------
 * GIL tokens
 * ------------------------------------------------------------------------------------------- */

int pyabi_gil_lock(pyabi_gil** out) {
    if (out) *out = nullptr;
    return guard([&] {
        if (!out) fail(PYABI_ERR_ARG, "token output is null");
        std::unique_ptr<pyabi_gil> token(new pyabi_gil());
        token->thread = std::this_thread::get_id();
        pyabi::admit();
        try {
            token->acquired = pyabi::acquire_gil();
        }
        catch (...) {
            pyabi::dismiss();
            throw;
        }
        *out = token.release();
    });
}

int pyabi_gil_unlock(pyabi_gil* gil) {
    return guard([&] {
        if (!gil) fail(PYABI_ERR_ARG, "GIL token is null");
        if (gil->thread != std::this_thread::get_id()) fail(PYABI_ERR_THREAD, "GIL token belongs to another thread");
        if (pyabi::t_thread.depth == 0) fail(PYABI_ERR_STATE, "GIL token is not locked");
        pyabi::release_gil(gil->acquired);
        pyabi::dismiss();
        delete gil;
    });
}

/* ---------------------------------------------------------------------------------------------
 * Results
 * ------------------------------------------------------------------------------------------- */

const pyabi_value* pyabi_result_value(const pyabi_result* result) {
    return result ? &result->value : nullptr;
}

const pyabi_value* pyabi_result_arg(const pyabi_result* result, int64_t index) {
    if (!result || !result->args || index < 0 || index >= result->nargs) return nullptr;
    return result->args[index];
}

void pyabi_result_free(pyabi_result* result) {
    delete result;
}
