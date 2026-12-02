// Development smoke test for pyabi. NOT part of the build, NOT shipped; delete after migration.
//
// Windows:
//   cl /nologo /std:c++17 /EHsc /O2 /I pyabi\include /I <python>\include tests\dev_smoke.cpp ^
//      /link /LIBPATH:pyabi\build\Release /LIBPATH:<python>\libs pyabi.lib python313.lib
//   set PATH=<python>;%PATH%     (pyabi.dll must be findable too)
// RHEL:
//   g++ -std=c++17 -O2 -I pyabi/include -I <python>/include/python3.13 tests/dev_smoke.cpp ^
//       -L pyabi/build-rhel -lpyabi -L <python>/lib -lpython3.13 ^
//       -Wl,-rpath,<python>/lib -Wl,-rpath,pyabi/build-rhel
// run: dev_smoke <python home>   (exit code 0 when every check passes)
#include <pyabi.hpp>

#include <Python.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool condition, const char* what) {
    if (condition) {
        ++g_pass;
        printf("  ok   %s\n", what);
    }
    else {
        ++g_fail;
        printf("  FAIL %s\n", what);
    }
}

#define CHECK(condition) check((condition), #condition)

double millis(std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

const char* kFixture = R"PY(
class Boom(Exception):
    pass

def add(a, b):
    return a + b

def give(out, out2):
    out.append(1)
    out.append('x')
    out2.append([1.5, 2.5])

def fail_after(out):
    out.append(7)
    raise Boom("boom")

def snapshot():
    return {'i': 1, 'f': 1.5, 'b': True, 'n': None, 's': 'x', 'l': [1, 2], 't': (3,), 'big': 2 ** 70, 'o': object()}

def nested():
    return [[[[1]]]]

def slow():
    import time
    time.sleep(0.5)
    return 'done'

def spy(lock, box):
    with lock:
        box['n'] = box['n'] + 1

import ctypes
_dev_callback = None

def _dev_bind(address):
    global _dev_callback
    _dev_callback = ctypes.CFUNCTYPE(ctypes.c_longlong, ctypes.c_longlong)(address)

def _dev_reenter(value):
    return _dev_callback(value)

def _dev_from_thread(value):
    import threading
    box = []
    def run():
        box.append(_dev_callback(value))
    thread = threading.Thread(target=run)
    thread.start()
    thread.join()
    return box[0] if box else -1
)PY";

/* Called from Python through ctypes: the GIL is released while this runs. */
pyabi_object* g_add = nullptr;

}  // namespace

extern "C" long long pyabi_dev_reenter(long long value) {
    if (!g_add) return -1;
    pyabi_value args[2]{};
    args[0].type = PYABI_INT;
    args[0].i = value;
    args[1].type = PYABI_INT;
    args[1].i = 1;
    pyabi_result* out = nullptr;
    const int status = pyabi_call(g_add, args, 2, &out);
    if (status != PYABI_OK || !out) {
        if (out) pyabi_result_free(out);
        return -1;
    }
    const pyabi_value* value_out = pyabi_result_value(out);
    const long long result = value_out && value_out->type == PYABI_INT ? static_cast<long long>(value_out->i) : -2;
    pyabi_result_free(out);
    return result;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    const char* home = argc > 1 ? argv[1] : nullptr;

    printf("[version]\n");
    CHECK(pyabi_version() == PYABI_VERSION);

    printf("[init]\n");
    pyabi::Config config;
    if (home) config.home = home;
    config.print_errors = true;
    if (const auto status = pyabi::init(config); !status) {
        printf("  init failed: %s\n", status.error()->message().c_str());
        return 2;
    }
    CHECK(true);
    CHECK(pyabi_init(nullptr) != PYABI_OK);

    printf("[exec / eval]\n");
    pyabi::exec(kFixture);
    CHECK(pyabi::eval("1 + 1").as_int() == 2);
    CHECK(pyabi::eval("'ab' + 'cd'").str() == "abcd");
    {
        auto error = pyabi::eval("1/0");
        CHECK(!error);
        CHECK(error.code() == PYABI_ERR_PYTHON);
        CHECK(error.error() && error.error()->is_python() && !error.error()->is_not_found());
        CHECK(error.error() && error.error()->type() == "ZeroDivisionError");
        CHECK(error.error() && !error.error()->traceback().empty());
    }

    printf("[call]\n");
    auto main_ = pyabi::import("__main__");
    auto add = main_.attr("add");
    CHECK(add.call({1, 2}).as_int() == 3);
    CHECK(add.call({1.5, 2.5}).as_float() == 4.0);
    CHECK(add.call({"ab", "cd"}).str() == "abcd");
    CHECK(add.call({}).code() == PYABI_ERR_PYTHON);  // missing arguments

    printf("[capture]\n");
    auto give = main_.attr("give");
    {
        auto result = give.call({pyabi::out(), pyabi::out()});
        CHECK(result.ok());
        CHECK(result.arg(0).size() == 2);
        CHECK(result.arg(0)[0].as_int() == 1);
        CHECK(result.arg(0)[1].as_str() == "x");
        CHECK(result.arg(1).size() == 1);
        CHECK(result.arg(1)[0].size() == 2);
        CHECK(result.arg(1)[0][1].as_float() == 2.5);
        CHECK(result.arg(2).is_none());  // not captured
    }
    printf("[capture survives a python exception]\n");
    {
        auto result = main_.attr("fail_after").call({pyabi::out()});
        CHECK(!result);
        CHECK(result.code() == PYABI_ERR_PYTHON);
        CHECK(result.error()->type() == "Boom");
        CHECK(result.arg(0).size() == 1 && result.arg(0)[0].as_int() == 7);
    }
    printf("[capture with an opaque object argument]\n");
    {
        auto list = pyabi::make(pyabi::Value::list());
        auto result = give.call({pyabi::Value(list), pyabi::out()});
        CHECK(result.ok());
        auto content = list.read();
        CHECK(content.value().size() == 2);
        CHECK(result.arg(1).size() == 1);
    }

    printf("[argument conversion]\n");
    {
        pyabi_value broken{};
        broken.type = 99;
        pyabi_result* out = nullptr;
        CHECK(pyabi_call(add.handle(), &broken, 1, &out) == PYABI_ERR_ARG);
        CHECK(out == nullptr);  // not executed, no result
        CHECK(pyabi_last_error()->code == PYABI_ERR_ARG);
    }
    {
        pyabi_value text{};
        text.type = PYABI_STR;
        text.str.data = "\xff\xfe";
        text.str.size = 2;
        pyabi_result* out = nullptr;
        CHECK(pyabi_call(add.handle(), &text, 1, &out) == PYABI_ERR_ARG);
        CHECK(out == nullptr);
    }

    printf("[snapshot]\n");
    {
        auto result = main_.attr("snapshot").call();
        auto value = result.value();
        CHECK(value.find("i")->as_int() == 1);
        CHECK(value.find("f")->as_float() == 1.5);
        CHECK(value.find("b")->as_bool());
        CHECK(value.find("n")->is_none());
        CHECK(value.find("l")->size() == 2);
        CHECK(value.find("t")->type() == PYABI_TUPLE);
        CHECK(value.find("big")->type() == PYABI_OTHER);
        CHECK(value.find("big")->as_str() == "int");
        CHECK(value.find("o")->type() == PYABI_OTHER);
        CHECK(value.find("o")->as_str() == "object");
        CHECK(!value.find("missing").has_value());
    }
    printf("[type tests]\n");
    {
        auto result = main_.attr("snapshot").call();
        auto value = result.value();
        CHECK(value.valid() && value.is_dict());
        CHECK(value.find("n")->valid() && value.find("n")->is_none());
        CHECK(value.find("i")->is_int() && !value.find("i")->is_bool());
        CHECK(value.find("b")->is_bool() && !value.find("b")->is_int());
        CHECK(value.find("f")->is_float());
        CHECK(value.find("s")->is_str() && !value.find("s")->is_other());
        CHECK(value.find("l")->is_list() && !value.find("l")->is_tuple());
        CHECK(value.find("t")->is_tuple() && !value.find("t")->is_list());
        CHECK(value.find("big")->is_other() && value.find("big")->is_numeric());
        CHECK(value.find("o")->is_other() && !value.find("o")->is_numeric());
        CHECK(value.find("i")->is_numeric() && value.find("f")->is_numeric() && value.find("b")->is_numeric());
        CHECK(!value.find("s")->is_numeric() && !value.find("n")->is_numeric());
        const auto past_end = (*value.find("l"))[5];
        CHECK(!past_end.valid() && past_end.is_none());   // invalid position, not a real None
        CHECK(!pyabi::View().valid());
    }
    {
        auto result = main_.attr("nested").call();
        CHECK(result.value()[0][0][0][0].as_int() == 1);
    }

    printf("[objects]\n");
    {
        auto dict = pyabi::make(pyabi::Value::dict());
        dict.set("k", 1);
        CHECK(dict.get("k").as_int() == 1);
        CHECK(dict.item("k").read().as_int() == 1);
        CHECK(dict.get("missing").is_none());
        const auto missing_item = dict.item("missing");
        CHECK(!missing_item);
        CHECK(missing_item.code() == PYABI_ERR_NOT_FOUND);
        CHECK(missing_item.error() && missing_item.error()->is_not_found() && !missing_item.error()->is_python());
        CHECK(dict.method("no_such_method").code() == PYABI_ERR_NOT_FOUND);
    }

    printf("[not found vs python error]\n");
    {
        /* A module that does not exist at all is NOT_FOUND. */
        CHECK(pyabi::import("no_such_module_xyz").code() == PYABI_ERR_NOT_FOUND);
        CHECK(pyabi::import("json.definitely_not_there").code() == PYABI_ERR_NOT_FOUND);

        /* A module that exists but fails on its own missing dependency is a Python error. */
        pyabi::exec(
            "import os, sys, tempfile\n"
            "_dev_dir = tempfile.mkdtemp()\n"
            "open(os.path.join(_dev_dir, 'pyabi_dev_broken.py'), 'w').write('import no_such_dependency_xyz\\n')\n"
            "sys.path.insert(0, _dev_dir)\n");
        CHECK(pyabi::import("pyabi_dev_broken").code() == PYABI_ERR_PYTHON);
        const auto missing_attribute = main_.attr("no_such_attribute");
        CHECK(missing_attribute.code() == PYABI_ERR_NOT_FOUND);
        CHECK(missing_attribute.error() && missing_attribute.error()->type() == "AttributeError");
    }

    printf("[re-entrant calls from Python while the GIL is released]\n");
    {
        g_add = add.handle();
        CHECK(main_.attr("_dev_bind")
                  .call({pyabi::Value(static_cast<int64_t>(reinterpret_cast<intptr_t>(&pyabi_dev_reenter)))})
                  .ok());
        CHECK(main_.attr("_dev_reenter").call({41}).as_int() == 42);        // ctypes released the GIL
        CHECK(main_.attr("_dev_from_thread").call({7}).as_int() == 8);      // Python-created thread
        {
            pyabi::Gil gil;                                                   // token held across the callback
            auto reenter = main_.attr("_dev_reenter");
            CHECK(reenter.call({1}).as_int() == 2);
        }
        g_add = nullptr;
    }

    printf("[gil token]\n");
    {
        auto result = pyabi::Result();
        {
            pyabi::Gil gil;
            CHECK(gil.ok());
            result = add.call({20, 22});                                      // reuses the token
            pyabi::Gil nested;                                                // tokens nest on one thread
            CHECK(nested.ok());
        }
        CHECK(result.as_int() == 42);
    }
    {
        CHECK(pyabi_gil_unlock(nullptr) == PYABI_ERR_ARG);
        pyabi_gil* token = nullptr;
        CHECK(pyabi_gil_lock(&token) == PYABI_OK);
        int foreign = PYABI_OK;
        std::thread([&] { foreign = pyabi_gil_unlock(token); }).join();  // a token stays on its thread
        CHECK(foreign == PYABI_ERR_THREAD);
        CHECK(pyabi_gil_unlock(token) == PYABI_OK);
    }

    printf("[python lock]\n");
    {
        auto box = pyabi::make(pyabi::Value::dict({{"n", 0}}));
        pyabi::exec("import threading; _dev_lock = threading.Lock()");
        auto lock = main_.attr("_dev_lock");
        {
            pyabi::PyLock guard(lock);
            box.set("n", box.get("n").as_int() + 1);
        }
        CHECK(box.get("n").as_int() == 1);
    }

    printf("[threads]\n");
    {
        constexpr int kThreads = 8;
        constexpr int kCalls = 2000;
        std::atomic<int64_t> total{0};
        std::vector<std::thread> workers;
        for (int index = 0; index < kThreads; ++index) {
            workers.emplace_back([&, index] {
                int64_t sum = 0;
                for (int call = 0; call < kCalls; ++call) sum += add.call({call, index}).as_int();
                total.fetch_add(sum);
                if (index % 2 == 0) pyabi::thread_detach();
            });
        }
        for (auto& worker : workers) worker.join();
        int64_t expected = 0;
        for (int index = 0; index < kThreads; ++index) {
            expected += int64_t(kCalls) * (kCalls - 1) / 2 + int64_t(kCalls) * index;
        }
        CHECK(total.load() == expected);
    }
    printf("[threads with one shared gil token per thread]\n");
    {
        std::atomic<int64_t> total{0};
        std::vector<std::thread> workers;
        for (int index = 0; index < 4; ++index) {
            workers.emplace_back([&, index] {
                int64_t sum = 0;
                {
                    pyabi::Gil gil;
                    for (int call = 0; call < 2000; ++call) sum += add.call({call, index}).as_int();
                }
                total.fetch_add(sum);
                pyabi::thread_detach();
            });
        }
        for (auto& worker : workers) worker.join();
        CHECK(total.load() > 0);
    }

    printf("[concurrent python-side mutation under a lock]\n");
    {
        auto box = pyabi::make(pyabi::Value::dict({{"n", 0}}));
        auto spy = main_.attr("spy");
        auto lock = main_.attr("_dev_lock");
        constexpr int kNative = 500;
        std::thread python_worker([&] {
            {
                pyabi::Gil gil;
                for (int index = 0; index < 1000; ++index) {
                    const auto called = spy.call({pyabi::Value(lock), pyabi::Value(box)});
                    if (!called) printf("  FAIL spy: %s\n", called.error()->message().c_str());
                }
            }
            pyabi::thread_detach();
        });
        {
            pyabi::Gil gil;
            for (int index = 0; index < kNative; ++index) {
                pyabi::PyLock guard(lock);
                const int64_t now = box.get("n").as_int();
                box.set("n", now + 1);
            }
        }
        python_worker.join();
        CHECK(box.get("n").as_int() == 1000 + kNative);
    }

    printf("[no reference leaks]\n");
    {
        pyabi::exec("import sys, gc");
        auto blocks = [] {
            pyabi::exec("gc.collect()");
            return pyabi::eval("sys.getallocatedblocks()").as_int();
        };
        auto fail_after = main_.attr("fail_after");
        auto dict = pyabi::make(pyabi::Value::dict());
        auto round = [&](int count) {
            for (int index = 0; index < count; ++index) {
                auto captured = give.call({pyabi::out(), pyabi::out()});
                auto raised = fail_after.call({pyabi::out()});
                auto object = pyabi::make(pyabi::Value::list({1, "two", 3.0, pyabi::Value::dict({{"k", index}})}));
                dict.set("k", pyabi::Value(object));
                (void)captured;
                (void)raised;
            }
        };
        round(2000);
        const int64_t before = blocks();
        round(20000);

        /* Handles released on a thread without the GIL go through the deferred queue. */
        std::vector<pyabi_object*> handles;
        handles.reserve(500);
        for (int index = 0; index < 500; ++index) {
            pyabi_object* handle = nullptr;
            pyabi::Value value(index);
            pyabi_new(&value.native(), &handle);
            handles.push_back(handle);
        }
        std::thread([&handles] {
            for (pyabi_object* handle : handles) pyabi_release(handle);
        }).join();

        const int64_t after = blocks();
        printf("  allocated blocks before %lld, after %lld\n", static_cast<long long>(before),
               static_cast<long long>(after));
        CHECK(after - before < 200);
    }

    printf("[performance: 100000 no-argument calls]\n");
    {
        constexpr int kIterations = 100000;
        pyabi::exec("def _dev_noop():\n    return None");
        auto function = main_.attr("_dev_noop");

        /* Native baseline: plain PyObject_Vectorcall on a thread that owns its interpreter state. */
        double native = 0;
        {
            std::thread probe([&] {
                PyGILState_STATE state = PyGILState_Ensure();
                PyObject* module = PyImport_AddModule("__main__");
                PyObject* globals = PyModule_GetDict(module);
                PyObject* target = PyDict_GetItemString(globals, "_dev_noop");
                Py_INCREF(target);
                PyObject* args[1] = {nullptr};
                auto begin = std::chrono::steady_clock::now();
                for (int index = 0; index < kIterations; ++index) {
                    PyObject* value = PyObject_Vectorcall(target, args + 1, 0, nullptr);
                    Py_XDECREF(value);
                }
                auto end = std::chrono::steady_clock::now();
                native = millis(begin, end);
                Py_DECREF(target);
                PyGILState_Release(state);
            });
            probe.join();
        }

        /* Inside a GIL token every call reuses the lock. */
        double raw_scoped = 0;
        {
            pyabi_gil* token = nullptr;
            pyabi_gil_lock(&token);
            auto begin = std::chrono::steady_clock::now();
            for (int index = 0; index < kIterations; ++index) {
                pyabi_call(function.handle(), nullptr, 0, nullptr);
            }
            auto end = std::chrono::steady_clock::now();
            pyabi_gil_unlock(token);
            raw_scoped = millis(begin, end);
        }

        auto begin = std::chrono::steady_clock::now();
        {
            pyabi::Gil gil;
            for (int index = 0; index < kIterations; ++index) function.call_discard();
        }
        auto end = std::chrono::steady_clock::now();
        const double facade_scoped = millis(begin, end);

        begin = std::chrono::steady_clock::now();
        for (int index = 0; index < kIterations; ++index) pyabi_call(function.handle(), nullptr, 0, nullptr);
        end = std::chrono::steady_clock::now();
        const double raw_auto = millis(begin, end);

        begin = std::chrono::steady_clock::now();
        for (int index = 0; index < kIterations; ++index) function.call_discard();
        end = std::chrono::steady_clock::now();
        const double facade_auto = millis(begin, end);

        printf("  native %.3f ms (%.1f ns)\n", native, native * 1e6 / kIterations);
        printf("  in Gil abi %.3f ms (%.1f ns)  facade %.3f ms (%.1f ns)\n",
               raw_scoped, raw_scoped * 1e6 / kIterations, facade_scoped, facade_scoped * 1e6 / kIterations);
        printf("  auto   abi %.3f ms (%.1f ns)  facade %.3f ms (%.1f ns)\n",
               raw_auto, raw_auto * 1e6 / kIterations, facade_auto, facade_auto * 1e6 / kIterations);
        CHECK(true);
    }

    printf("[shutdown waits for an in-flight call]\n");
    {
        auto slow = main_.attr("slow");
        std::atomic<bool> started{false};
        int thread_status = -1;
        pyabi_result* thread_result = nullptr;
        std::thread worker([&] {
            started.store(true);
            thread_status = pyabi_call(slow.handle(), nullptr, 0, &thread_result);
        });
        while (!started.load()) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        auto begin = std::chrono::steady_clock::now();
        CHECK(pyabi::shutdown().ok());
        auto end = std::chrono::steady_clock::now();
        const double elapsed = millis(begin, end);
        worker.join();

        printf("  shutdown waited %.1f ms\n", elapsed);
        CHECK(elapsed > 300.0);
        CHECK(thread_status == PYABI_OK);
        CHECK(thread_result != nullptr);
        const pyabi_value* value = pyabi_result_value(thread_result);
        CHECK(value && value->type == PYABI_STR);
        CHECK(pyabi_call(add.handle(), nullptr, 0, nullptr) == PYABI_ERR_STATE);
        pyabi_result_free(thread_result);
        pyabi_release(add.release());
        pyabi_release(main_.release());
        CHECK(pyabi_result_value(nullptr) == nullptr);
    }

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
