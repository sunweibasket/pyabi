/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: internal.hpp
 * Description: Private implementation shared by the pyabi translation units. Python.h is only
 *              ever included here.
 *
 ** ############################################################################################# */
#ifndef PYABI_INTERNAL_HPP
#define PYABI_INTERNAL_HPP

#include "pyabi.h"

#if defined(_WIN32) && defined(_DEBUG)
/* A Debug build of the library still links the deployed release interpreter: hide _DEBUG while
   including the CPython headers so the python3xx_d ABI is not selected. */
#  pragma push_macro("_DEBUG")
#  undef _DEBUG
#  include <Python.h>
#  pragma pop_macro("_DEBUG")
#else
#  include <Python.h>
#endif

#if PY_VERSION_HEX < 0x030D0000
#  error "pyabi requires CPython 3.13 or newer"
#endif
#if defined(Py_GIL_DISABLED)
#  error "pyabi v1 requires the GIL-enabled CPython build"
#endif

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pyabi {

/* Subtrees nested deeper than this are reported as PYABI_OTHER (output) or rejected (input). */
constexpr int kMaxDepth = 64;

/* ---------------------------------------------------------------------------------------------
 * Failures
 * ------------------------------------------------------------------------------------------- */

struct Failure {
    int code = PYABI_OK;
    std::string type;
    std::string message;
    std::string traceback;
};

[[noreturn]] void fail(int code, const char* message);

/* ---------------------------------------------------------------------------------------------
 * Owned Python reference
 * ------------------------------------------------------------------------------------------- */

class Ref {
public:
    Ref() = default;
    explicit Ref(PyObject* owned) : p_(owned) {}
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    Ref(Ref&& rhs) noexcept : p_(std::exchange(rhs.p_, nullptr)) {}
    Ref& operator=(Ref&& rhs) noexcept {
        if (this != &rhs) reset(std::exchange(rhs.p_, nullptr));
        return *this;
    }
    ~Ref() { Py_XDECREF(p_); }

    PyObject* get() const { return p_; }
    PyObject* release() { return std::exchange(p_, nullptr); }
    void reset(PyObject* owned = nullptr) {
        PyObject* old = std::exchange(p_, owned);
        Py_XDECREF(old);
    }
    explicit operator bool() const { return p_ != nullptr; }

private:
    PyObject* p_ = nullptr;
};

/* ---------------------------------------------------------------------------------------------
 * Runtime state, admission and per-thread interpreter state
 * ------------------------------------------------------------------------------------------- */

enum class State : int { idle, open, closing, closed };

struct Runtime {
    std::atomic<State> state{State::idle};
    std::atomic<int64_t> active{0};          /* in-flight auto calls plus open GIL tokens */
    std::mutex mutex;                        /* init/shutdown transitions and idle wakeups */
    std::condition_variable idle;
    std::thread::id owner;
    PyThreadState* main_state = nullptr;     /* init thread state, detached while idle */
    uint32_t flags = 0;

    std::atomic<bool> garbage_pending{false};
    std::mutex garbage_mutex;
    std::vector<PyObject*> garbage;          /* references released without the GIL */
};

struct ThreadState {
    PyThreadState* cached = nullptr;  /* this thread's interpreter state, detached while idle */
    bool main = false;                /* `cached` is the init thread's state */
    bool ensured = false;             /* `cached` came from a PyGILState_Ensure still to balance */
    bool borrowed = false;            /* outermost entry found the thread already attached */
    uint32_t depth = 0;               /* GIL nesting on this thread */
};

extern Runtime g_runtime;
extern thread_local ThreadState t_thread;
extern thread_local Failure t_error;

/* Counts the caller as active or throws PYABI_ERR_STATE. */
void admit();
void dismiss() noexcept;

/* One GIL acquisition. Nested acquisitions normally just count, but when code in between released
   the GIL (ctypes, Py_BEGIN_ALLOW_THREADS) the nested level re-attaches with PyGILState and must
   undo exactly that on release. */
struct Acquired {
    bool ensured = false;
    PyGILState_STATE state{};
};

Acquired acquire_gil();
void release_gil(const Acquired& acquired) noexcept;

/* Whether this thread can run Python right now. Depth counters alone are not enough: inner code
   may have released the GIL while an outer pyabi entry is still on the stack. */
inline bool holds_gil() noexcept { return PyThreadState_GetUnchecked() != nullptr; }

/* Admission plus GIL for auto-locking entry points; transparent when called from inside a token
   or from a Python thread that already holds the GIL. */
class Entry {
public:
    Entry() {
        if (t_thread.depth > 0) {
            acquired_ = acquire_gil();
            return;
        }
        admit();
        try {
            acquired_ = acquire_gil();
        }
        catch (...) {
            dismiss();
            throw;
        }
        admitted_ = true;
    }
    ~Entry() {
        release_gil(acquired_);
        if (admitted_) dismiss();
    }
    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;

private:
    Acquired acquired_;
    bool admitted_ = false;
};

/* Releases references queued by pyabi_release. Requires the GIL; never throws. */
void drain_garbage() noexcept;

/* Runs an entry point body, translating every failure into a status and this thread's error. */
void clear_error() noexcept;
int record(const Failure& failure) noexcept;
int record(int code, const char* message) noexcept;

template <class Body>
int guard(Body&& body) noexcept {
    clear_error();
    try {
        body();
        return PYABI_OK;
    }
    catch (const Failure& failure) {
        return record(failure);
    }
    catch (const std::bad_alloc&) {
        return record(PYABI_ERR_MEMORY, "out of memory");
    }
    catch (const std::exception& error) {
        return record(PYABI_ERR_INTERNAL, error.what());
    }
    catch (...) {
        return record(PYABI_ERR_INTERNAL, "unexpected native exception");
    }
}

/* ---------------------------------------------------------------------------------------------
 * Python errors (require the GIL)
 * ------------------------------------------------------------------------------------------- */

/* Builds a Failure from an exception. PYABI_ERR_PYTHON carries a formatted traceback and is
   printed to sys.stderr when PYABI_PRINT_ERRORS is enabled. */
Failure describe(PyObject* exception, int code);

/* Throws the pending Python exception with `code`. */
[[noreturn]] void raise_pending(int code = PYABI_ERR_PYTHON);

/* Like raise_pending, but AttributeError/KeyError/IndexError become PYABI_ERR_NOT_FOUND. */
[[noreturn]] void raise_lookup();

/* True when `exception` is a ModuleNotFoundError for `module` or one of its parent packages. */
bool module_missing(PyObject* exception, const char* module);

/* ---------------------------------------------------------------------------------------------
 * Values
 * ------------------------------------------------------------------------------------------- */

/* Bump allocator owned by a result. Everything allocated here is released with the result. */
class Arena {
public:
    Arena() = default;
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    ~Arena();

    void* allocate(size_t size, size_t align);
    pyabi_value* values(size_t count);
    const char* copy(const char* data, size_t size);

private:
    alignas(16) unsigned char inline_[512];
    unsigned char* cursor_ = inline_;
    size_t used_ = 0;
    size_t capacity_ = sizeof(inline_);
    std::vector<unsigned char*> blocks_;
};

/* Python -> native. Never fails for Python-side reasons: objects the value model cannot express
   become PYABI_OTHER carrying the type name. Requires the GIL. */
void snapshot(PyObject* object, pyabi_value& out, Arena& arena, int depth = 0);

/* Native -> Python. Throws PYABI_ERR_ARG on malformed input. Requires the GIL. */
Ref to_python(const pyabi_value& value, int depth = 0);

}  // namespace pyabi

struct pyabi_object {
    PyObject* value = nullptr;
};

struct pyabi_result {
    pyabi::Arena arena;
    pyabi_value value{};
    const pyabi_value** args = nullptr;  /* nargs entries; NULL where not captured */
    int64_t nargs = 0;
};

struct pyabi_gil {
    std::thread::id thread;
    pyabi::Acquired acquired;
};

#endif /* PYABI_INTERNAL_HPP */
