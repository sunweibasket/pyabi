/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: pyabi.h
 * Description: Generic embedded-CPython C ABI. Consumers do not include Python.h and do not
 *              manage the GIL or reference counts. See docs/API.md for the full manual.
 *
 ** ############################################################################################# */
#ifndef PYABI_H
#define PYABI_H

#include <stdint.h>

#include "pyabi_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ABI version: major in the high 16 bits, minor in the low 16 bits. */
#define PYABI_VERSION UINT32_C(0x00010000)

/* Status codes returned by every fallible entry point. */
enum {
    PYABI_OK             = 0,
    PYABI_ERR_ARG        = 1,  /* invalid argument */
    PYABI_ERR_STATE      = 2,  /* not initialized, already closed, or initialized twice */
    PYABI_ERR_THREAD     = 3,  /* wrong thread for a GIL token or for shutdown */
    PYABI_ERR_PYTHON     = 4,  /* Python code raised */
    PYABI_ERR_NOT_FOUND  = 5,  /* requested module, attribute, key or method does not exist */
    PYABI_ERR_MEMORY     = 6,
    PYABI_ERR_INTERNAL   = 7
};

/* Value kinds. */
enum {
    PYABI_NONE   = 0,
    PYABI_BOOL   = 1,
    PYABI_INT    = 2,
    PYABI_FLOAT  = 3,
    PYABI_STR    = 4,
    PYABI_LIST   = 5,
    PYABI_TUPLE  = 6,
    PYABI_DICT   = 7,
    PYABI_OBJECT = 8,
    PYABI_OTHER  = 9
};

/* pyabi_value.flags */
#define PYABI_CAPTURE        (1u << 0)  /* input only: copy this argument into the result */
#define PYABI_NUMERIC        (1u << 1)  /* output only: an OTHER whose object implements the number protocol */

/* pyabi_config.flags */
#define PYABI_PRINT_ERRORS   (1u << 0)  /* print Python tracebacks to sys.stderr */
#define PYABI_WRITE_BYTECODE (1u << 1)  /* allow writing .pyc files */

typedef struct pyabi_object pyabi_object;
typedef struct pyabi_result pyabi_result;
typedef struct pyabi_gil    pyabi_gil;

struct pyabi_value;

/* UTF-8 text. As an input, size < 0 means NUL-terminated. */
typedef struct pyabi_str {
    const char* data;
    int64_t     size;
} pyabi_str;

/* LIST/TUPLE: `count` items. DICT: items alternate key/value and `count` is the number of
   pairs, so `items` holds 2*count elements. */
typedef struct pyabi_seq {
    const struct pyabi_value* items;
    int64_t                   count;
} pyabi_seq;

/* A value used both for arguments and for results. Inputs are borrowed for the duration of the
   call. Result values are owned by the result and remain valid until pyabi_result_free. */
typedef struct pyabi_value {
    int32_t  type;   /* PYABI_* */
    uint32_t flags;  /* input: PYABI_CAPTURE; output: PYABI_NUMERIC */
    union {
        int64_t       i;       /* BOOL (0/1), INT */
        double        f;       /* FLOAT */
        pyabi_str     str;     /* STR, OTHER (type name) */
        pyabi_seq     seq;     /* LIST, TUPLE, DICT */
        pyabi_object* object;  /* OBJECT */
    };
} pyabi_value;

typedef struct pyabi_config {
    uint32_t           struct_size;  /* must be sizeof(pyabi_config) */
    uint32_t           flags;        /* PYABI_PRINT_ERRORS | PYABI_WRITE_BYTECODE */
    const char*        home;         /* Python home, NULL for the CPython default */
    const char*        executable;   /* sys.executable, NULL for the default */
    const char* const* paths;        /* module search paths, NULL derives them from home */
    int64_t            path_count;
} pyabi_config;

typedef struct pyabi_error {
    int32_t     code;       /* status code; 0 after a successful call */
    const char* type;       /* Python exception type, "" for native errors */
    const char* message;
    const char* traceback;  /* may be "" */
} pyabi_error;

/* ---------------------------------------------------------------------------------------------
 * Version and errors
 * ------------------------------------------------------------------------------------------- */

/* Returns PYABI_VERSION. Safe before pyabi_init. */
PYABI_API uint32_t PYABI_CALL pyabi_version(void);

/* Returns this thread's error record. Never NULL. The record is cleared at the start of every
   entry point and stays valid until this thread calls pyabi again. */
PYABI_API const pyabi_error* PYABI_CALL pyabi_last_error(void);

/* ---------------------------------------------------------------------------------------------
 * Lifecycle
 * ------------------------------------------------------------------------------------------- */

/* Initializes the interpreter once per process. Returns with the GIL released. Repeated calls,
   and calls after pyabi_shutdown, fail with PYABI_ERR_STATE. `config` may be NULL. */
PYABI_API int PYABI_CALL pyabi_init(const pyabi_config* config);

/* Rejects new calls, waits for in-flight calls and GIL tokens, releases queued references and
   finalizes. Call only on the pyabi_init thread, outside any GIL token. */
PYABI_API int PYABI_CALL pyabi_shutdown(void);

/* Optional: releases the per-thread interpreter state cached for the calling thread. Call it
   before a short-lived thread exits. */
PYABI_API int PYABI_CALL pyabi_thread_detach(void);

/* ---------------------------------------------------------------------------------------------
 * Code and objects
 * ------------------------------------------------------------------------------------------- */

/* Executes `code` in the __main__ namespace. SystemExit is reported as PYABI_ERR_PYTHON instead
   of terminating the process. */
PYABI_API int PYABI_CALL pyabi_exec(const char* code);

/* Evaluates `expression` in the __main__ namespace. */
PYABI_API int PYABI_CALL pyabi_eval(const char* expression, pyabi_result** out);

/* Imports `module` (dotted names supported) and returns a handle. PYABI_ERR_NOT_FOUND means the
   requested module or one of its parent packages is missing; any failure inside the module
   fails with PYABI_ERR_PYTHON. */
PYABI_API int PYABI_CALL pyabi_import(const char* module, pyabi_object** out);

PYABI_API int PYABI_CALL pyabi_getattr(pyabi_object* object, const char* name, pyabi_object** out);
PYABI_API int PYABI_CALL pyabi_getitem(pyabi_object* object, const pyabi_value* key, pyabi_object** out);
PYABI_API int PYABI_CALL pyabi_setitem(pyabi_object* object, const pyabi_value* key, const pyabi_value* value);

/* Creates a Python object from a native value. */
PYABI_API int PYABI_CALL pyabi_new(const pyabi_value* value, pyabi_object** out);

/* Copies the object's current content into a Python-free result. */
PYABI_API int PYABI_CALL pyabi_read(pyabi_object* object, pyabi_result** out);

/* Releases a handle. NULL is accepted. Never blocks: when the calling thread does not hold the
   GIL the reference is released later by whichever thread next enters the library. A handle may
   be released from any thread and must be released exactly once. */
PYABI_API void PYABI_CALL pyabi_release(pyabi_object* object);

/* ---------------------------------------------------------------------------------------------
 * Calls
 * ------------------------------------------------------------------------------------------- */

/* Calls a function. The call locks the GIL itself unless the calling thread already holds it
   (inside a GIL token or a Python callback), in which case it reuses that lock. `out` may be NULL
   to skip all result conversion.
   When Python raises, the status is PYABI_ERR_PYTHON and *out is still set (the return value is
   NONE and captured arguments keep the content they had when the exception was raised).
   When argument conversion fails the function is not called and *out stays NULL. */
PYABI_API int PYABI_CALL pyabi_call(pyabi_object* function,
                                    const pyabi_value* args, int64_t nargs,
                                    pyabi_result** out);

/* Calls object.<method>(*args). Locking and result rules match pyabi_call. */
PYABI_API int PYABI_CALL pyabi_call_method(pyabi_object* object, const char* method,
                                           const pyabi_value* args, int64_t nargs,
                                           pyabi_result** out);

/* ---------------------------------------------------------------------------------------------
 * GIL tokens
 * ------------------------------------------------------------------------------------------- */

/* Holds the GIL on the calling thread until the matching pyabi_gil_unlock. Every pyabi call made
   on this thread in between reuses that lock instead of locking again, so a sequence of calls is
   cheaper and no other thread runs Python between two of them (it still can while Python code
   inside a call runs). Tokens may be nested; every lock must be paired with one unlock on the
   same thread. Do not wait for another thread that may call pyabi while holding a token. */
PYABI_API int PYABI_CALL pyabi_gil_lock(pyabi_gil** out);
PYABI_API int PYABI_CALL pyabi_gil_unlock(pyabi_gil* gil);

/* ---------------------------------------------------------------------------------------------
 * Results
 * ------------------------------------------------------------------------------------------- */

PYABI_API const pyabi_value* PYABI_CALL pyabi_result_value(const pyabi_result* result);

/* Content of argument `index` after the call. Only arguments marked PYABI_CAPTURE have one. */
PYABI_API const pyabi_value* PYABI_CALL pyabi_result_arg(const pyabi_result* result, int64_t index);

/* Frees a result. NULL is accepted. Results are pure native data: they may be read, moved
   between threads, and freed without the GIL, including after pyabi_shutdown. */
PYABI_API void PYABI_CALL pyabi_result_free(pyabi_result* result);

#ifdef __cplusplus
}
#endif
#endif /* PYABI_H */
