/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: runtime.cpp
 * Description: Interpreter lifecycle, admission, per-thread GIL state and error formatting.
 *
 ** ############################################################################################# */
#include "internal.hpp"

#include <cstring>
#include <exception>
#include <string>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace pyabi {

Runtime g_runtime;
thread_local ThreadState t_thread;
thread_local Failure t_error;

void fail(int code, const char* message) {
    throw Failure{code, std::string(), message ? std::string(message) : std::string(), std::string()};
}

/* ---------------------------------------------------------------------------------------------
 * Error record
 * ------------------------------------------------------------------------------------------- */

void clear_error() noexcept {
    t_error.code = PYABI_OK;
    t_error.type.clear();
    t_error.message.clear();
    t_error.traceback.clear();
}

int record(const Failure& failure) noexcept {
    try {
        t_error = failure;
        if (t_error.message.empty()) t_error.message = "pyabi operation failed";
    }
    catch (...) {
        t_error.code = failure.code;
    }
    return failure.code;
}

int record(int code, const char* message) noexcept {
    try {
        t_error.code = code;
        t_error.type.clear();
        t_error.traceback.clear();
        t_error.message = message ? message : "pyabi operation failed";
    }
    catch (...) {
        t_error.code = code;
    }
    return code;
}

/* ---------------------------------------------------------------------------------------------
 * Error formatting (requires the GIL)
 * ------------------------------------------------------------------------------------------- */

namespace {

std::string unicode_text(PyObject* text) {
    if (!text) return std::string();
    Py_ssize_t size = 0;
    const char* data = PyUnicode_AsUTF8AndSize(text, &size);
    if (!data) {
        PyErr_Clear();
        return std::string();
    }
    return std::string(data, static_cast<size_t>(size));
}

std::string format_traceback(PyObject* exception) {
    PyObject* traceback = PyException_GetTraceback(exception);
    if (!traceback) return std::string();
    Ref traceback_ref(traceback);
    Ref module(PyImport_ImportModule("traceback"));
    if (!module) {
        PyErr_Clear();
        return std::string();
    }
    Ref format(PyObject_GetAttrString(module.get(), "format_exception"));
    if (!format) {
        PyErr_Clear();
        return std::string();
    }
    Ref lines(PyObject_CallFunctionObjArgs(format.get(), exception, nullptr));
    if (!lines) {
        PyErr_Clear();
        return std::string();
    }
    Ref separator(PyUnicode_FromString(""));
    if (!separator) {
        PyErr_Clear();
        return std::string();
    }
    Ref text(PyUnicode_Join(separator.get(), lines.get()));
    if (!text) {
        PyErr_Clear();
        return std::string();
    }
    return unicode_text(text.get());
}

std::string exception_message(PyObject* exception) {
    Ref text(PyObject_Str(exception));
    if (!text) {
        PyErr_Clear();
        return std::string();
    }
    return unicode_text(text.get());
}

#if defined(_WIN32)
std::wstring widen(const char* text) {
    const int size = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (size <= 1) return std::wstring();
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide.data(), size);
    wide.resize(static_cast<size_t>(size - 1));
    return wide;
}
#endif

/* Paths are handed to CPython as wide strings decoded from UTF-8. */
struct WidePath {
    wchar_t* data = nullptr;

    explicit WidePath(const char* path) {
#if defined(_WIN32)
        std::wstring text = widen(path);
        if (!text.empty()) {
            data = static_cast<wchar_t*>(PyMem_RawMalloc((text.size() + 1) * sizeof(wchar_t)));
            if (data) std::memcpy(data, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        }
#else
        data = Py_DecodeLocale(path, nullptr);
#endif
    }
    WidePath(const WidePath&) = delete;
    WidePath& operator=(const WidePath&) = delete;
    ~WidePath() {
        if (data) PyMem_RawFree(data);
    }
    explicit operator bool() const { return data != nullptr; }
};

void set_path(PyConfig& config, wchar_t** target, const char* label, const char* value) {
    WidePath path(value);
    if (!path) fail(PYABI_ERR_ARG, label);
    PyStatus status = PyConfig_SetString(&config, target, path.data);
    if (PyStatus_Exception(status)) fail(PYABI_ERR_INTERNAL, label);
}

void append_path(PyConfig& config, const char* value) {
    WidePath path(value);
    if (!path) fail(PYABI_ERR_ARG, "module search path is not valid UTF-8");
    PyStatus status = PyWideStringList_Append(&config.module_search_paths, path.data);
    if (PyStatus_Exception(status)) fail(PYABI_ERR_INTERNAL, "cannot append module search path");
}

void apply_config(PyConfig& config, const pyabi_config* input) {
    config.write_bytecode = (input->flags & PYABI_WRITE_BYTECODE) ? 1 : 0;

    if (input->home && *input->home) set_path(config, &config.home, "python home is not valid UTF-8", input->home);
    if (input->executable && *input->executable) {
        set_path(config, &config.executable, "executable path is not valid UTF-8", input->executable);
        set_path(config, &config.program_name, "executable path is not valid UTF-8", input->executable);
    }

    if (input->paths && input->path_count > 0) {
        config.module_search_paths_set = 1;
        for (int64_t index = 0; index < input->path_count; ++index) {
            if (!input->paths[index]) fail(PYABI_ERR_ARG, "module search path entry is null");
            append_path(config, input->paths[index]);
        }
    }
}

}  // namespace

Failure describe(PyObject* exception, int code) {
    Failure failure;
    failure.code = code;
    if (!exception) {
        failure.message = "Python error without an exception object";
        return failure;
    }
    failure.type = Py_TYPE(exception)->tp_name;
    failure.message = exception_message(exception);
    if (code == PYABI_ERR_PYTHON) {
        failure.traceback = format_traceback(exception);
        if ((g_runtime.flags & PYABI_PRINT_ERRORS) != 0) {
            /* Not PyErr_Print: that would terminate the process on SystemExit. */
            PyErr_DisplayException(exception);
            if (PyErr_Occurred()) PyErr_Clear();
        }
    }
    if (failure.message.empty()) failure.message = failure.type;
    return failure;
}

void raise_pending(int code) {
    Ref exception(PyErr_GetRaisedException());
    if (!exception) fail(code, "Python error without an exception object");
    throw describe(exception.get(), code);
}

void raise_lookup() {
    const bool missing = PyErr_ExceptionMatches(PyExc_AttributeError) ||
                         PyErr_ExceptionMatches(PyExc_KeyError) ||
                         PyErr_ExceptionMatches(PyExc_IndexError);
    raise_pending(missing ? PYABI_ERR_NOT_FOUND : PYABI_ERR_PYTHON);
}

bool module_missing(PyObject* exception, const char* module) {
    if (!exception || !module) return false;
    if (!PyErr_GivenExceptionMatches(exception, PyExc_ModuleNotFoundError)) return false;
    Ref name(PyObject_GetAttrString(exception, "name"));
    if (!name) {
        PyErr_Clear();
        return false;
    }
    const std::string missing = unicode_text(name.get());
    if (missing.empty()) return false;
    const std::string requested(module);
    if (requested == missing) return true;
    return requested.size() > missing.size() &&
           requested.compare(0, missing.size(), missing) == 0 &&
           requested[missing.size()] == '.';
}

/* ---------------------------------------------------------------------------------------------
 * Admission and GIL
 * ------------------------------------------------------------------------------------------- */

void admit() {
    if (g_runtime.state.load(std::memory_order_seq_cst) == State::open) {
        g_runtime.active.fetch_add(1, std::memory_order_seq_cst);
        if (g_runtime.state.load(std::memory_order_seq_cst) == State::open) return;
        dismiss();
    }
    fail(PYABI_ERR_STATE, "pyabi is not open");
}

void dismiss() noexcept {
    if (g_runtime.active.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
        g_runtime.state.load(std::memory_order_seq_cst) == State::closing) {
        std::lock_guard<std::mutex> lock(g_runtime.mutex);
        g_runtime.idle.notify_all();
    }
}

Acquired acquire_gil() {
    Acquired acquired;
    if (t_thread.depth > 0) {
        if (PyThreadState_GetUnchecked() == nullptr) {
            /* An outer pyabi entry is on the stack but inner code released the GIL. */
            acquired.state = PyGILState_Ensure();
            acquired.ensured = true;
        }
        ++t_thread.depth;
        return acquired;
    }

    if (PyThreadState_GetUnchecked() != nullptr) {
        /* Python thread or callback: the interpreter state and the GIL are already ours. */
        t_thread.borrowed = true;
        t_thread.depth = 1;
        return acquired;
    }

    if (t_thread.cached) {
        PyEval_RestoreThread(t_thread.cached);
    }
    else {
        /* First entry on this thread: CPython creates (or reuses) and registers the state. The
           matching PyGILState_Release happens in pyabi_thread_detach; until then the state stays
           cached and is only attached/detached. */
        PyGILState_Ensure();
        t_thread.cached = PyThreadState_Get();
        t_thread.ensured = true;
    }
    t_thread.depth = 1;
    drain_garbage();
    return acquired;
}

void release_gil(const Acquired& acquired) noexcept {
    if (t_thread.depth > 1) {
        --t_thread.depth;
        if (acquired.ensured) PyGILState_Release(acquired.state);
        return;
    }
    if (t_thread.depth == 0) return;
    t_thread.depth = 0;

    if (t_thread.borrowed) {
        t_thread.borrowed = false;
        return;
    }
    t_thread.cached = PyEval_SaveThread();
    if (t_thread.main) g_runtime.main_state = t_thread.cached;
}

void drain_garbage() noexcept {
    if (!g_runtime.garbage_pending.load(std::memory_order_acquire)) return;
    std::vector<PyObject*> pending;
    try {
        std::lock_guard<std::mutex> lock(g_runtime.garbage_mutex);
        pending.swap(g_runtime.garbage);
        g_runtime.garbage_pending.store(false, std::memory_order_release);
    }
    catch (...) {
        return;
    }
    for (PyObject* object : pending) Py_XDECREF(object);
    if (PyErr_Occurred()) PyErr_Clear();
}

/* ---------------------------------------------------------------------------------------------
 * Lifecycle
 * ------------------------------------------------------------------------------------------- */

namespace {

void initialize(const pyabi_config* input) {
    static const pyabi_config defaults{sizeof(pyabi_config), 0, nullptr, nullptr, nullptr, 0};
    if (!input) input = &defaults;
    if (input->struct_size < sizeof(pyabi_config)) fail(PYABI_ERR_ARG, "pyabi_config is truncated");
    if (input->path_count < 0) fail(PYABI_ERR_ARG, "path count is negative");
    if (input->path_count > 0 && !input->paths) fail(PYABI_ERR_ARG, "path list is null");

    std::lock_guard<std::mutex> lock(g_runtime.mutex);
    if (g_runtime.state.load() != State::idle) fail(PYABI_ERR_STATE, "pyabi_init has already been called");
    if (Py_IsInitialized()) fail(PYABI_ERR_STATE, "a Python interpreter is already initialized");

    PyPreConfig pre;
    PyPreConfig_InitIsolatedConfig(&pre);
    PyStatus status = Py_PreInitialize(&pre);
    if (PyStatus_Exception(status)) {
        g_runtime.state.store(State::closed);
        fail(PYABI_ERR_INTERNAL, status.err_msg ? status.err_msg : "Python pre-initialization failed");
    }

    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    std::string message;
    try {
        apply_config(config, input);
        status = Py_InitializeFromConfig(&config);
        if (PyStatus_Exception(status)) message = status.err_msg ? status.err_msg : "Python initialization failed";
    }
    catch (...) {
        PyConfig_Clear(&config);
        g_runtime.state.store(State::closed);
        throw;
    }
    PyConfig_Clear(&config);

    if (!message.empty()) {
        g_runtime.state.store(State::closed);
        if (Py_IsInitialized()) Py_FinalizeEx();
        fail(PYABI_ERR_INTERNAL, message.c_str());
    }

    g_runtime.flags = input->flags;
    g_runtime.owner = std::this_thread::get_id();

    t_thread.main = true;
    t_thread.cached = PyEval_SaveThread();
    g_runtime.main_state = t_thread.cached;
    g_runtime.state.store(State::open, std::memory_order_seq_cst);
}

void finalize() {
    {
        std::unique_lock<std::mutex> lock(g_runtime.mutex);
        if (g_runtime.state.load() != State::open) fail(PYABI_ERR_STATE, "pyabi is not open");
        if (g_runtime.owner != std::this_thread::get_id()) {
            fail(PYABI_ERR_THREAD, "pyabi_shutdown must run on the init thread");
        }
        if (t_thread.depth > 0) fail(PYABI_ERR_THREAD, "pyabi_shutdown must not run inside a GIL token");
        g_runtime.state.store(State::closing, std::memory_order_seq_cst);
        g_runtime.idle.wait(lock, [] { return g_runtime.active.load(std::memory_order_seq_cst) == 0; });
    }

    PyEval_RestoreThread(g_runtime.main_state);
    g_runtime.main_state = nullptr;
    t_thread.cached = nullptr;
    t_thread.main = false;

    drain_garbage();
    const int finalized = Py_FinalizeEx();
    g_runtime.state.store(State::closed, std::memory_order_seq_cst);
    if (finalized < 0) fail(PYABI_ERR_PYTHON, "flushing buffered data failed during finalization");
}

}  // namespace

}  // namespace pyabi

using pyabi::Failure;
using pyabi::State;
using pyabi::g_runtime;
using pyabi::record;
using pyabi::t_error;
using pyabi::t_thread;

/* ---------------------------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------------------------- */

uint32_t pyabi_version(void) { return PYABI_VERSION; }

const pyabi_error* pyabi_last_error(void) {
    static thread_local pyabi_error view{};
    view.code = t_error.code;
    view.type = t_error.type.c_str();
    view.message = t_error.message.c_str();
    view.traceback = t_error.traceback.c_str();
    return &view;
}

int pyabi_init(const pyabi_config* config) {
    return pyabi::guard([&] { pyabi::initialize(config); });
}

int pyabi_shutdown(void) {
    return pyabi::guard([] { pyabi::finalize(); });
}

int pyabi_thread_detach(void) {
    return pyabi::guard([] {
        if (t_thread.depth > 0) pyabi::fail(PYABI_ERR_THREAD, "pending GIL token on this thread");
        if (!t_thread.cached || t_thread.main) return;  /* the init thread is owned by shutdown */
        if (g_runtime.state.load() != State::open) {
            /* Finalization already freed every interpreter state. */
            t_thread.cached = nullptr;
            t_thread.ensured = false;
            return;
        }
        pyabi::admit();
        PyEval_RestoreThread(t_thread.cached);
        t_thread.cached = nullptr;
        if (t_thread.ensured) {
            t_thread.ensured = false;
            /* Balances the PyGILState_Ensure of the first entry and detaches. */
            PyGILState_Release(PyGILState_UNLOCKED);
        }
        else {
            PyEval_SaveThread();
        }
        pyabi::dismiss();
    });
}
