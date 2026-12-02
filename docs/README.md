# pyabi

配套文档：[API.md](API.md) 使用手册，[DESIGN.md](DESIGN.md) 设计说明，[VALIDATION.md](VALIDATION.md) 验证数据，[cpython_usage_analysis.md](cpython_usage_analysis.md) 迁移前的依赖分析。

## 1. 总体定位

pyabi 是一层通用的嵌入式 CPython 封装，对外只暴露一套纯 C 的 ABI。使用者不需要包含 `Python.h`，也不需要自己管理 GIL 和引用计数。TestShellServer 以前直接调用 `Py*` API，现在只通过 `pyabi.hpp` 的 C++ 接口（`pyabi::`）调用，代码里不直接使用 `pyabi_*` 函数和 `PYABI_*` 常量。

整体分三层：

```
使用者代码 (TestShellServer)
   |  #include "pyabi.hpp"   C++ 便利封装（header-only，在使用者一侧编译）
   v
pyabi.h / pyabi_export.h     C ABI（21 个导出函数）
   v
pyabi.dll / libpyabi.so      src/*.cpp 实现，只有这一层使用 Python.h
   v
python313.dll / libpython3.13.so
```

要点：

- DLL 边界上只有 C 函数和 POD 结构，不受编译器和 STL 版本影响。
- `pyabi::pyabi` 这个 CMake target 不传播 Python 的头文件和库，使用者编译时不需要 Python 开发环境。
- 调用结果 `pyabi_result` 是纯原生数据，不持有 Python 引用，可以在没有 GIL 的情况下读取、跨线程传递和释放。
- `pyabi_release` 永不阻塞：当前线程没有 GIL 时，句柄先进入待释放队列，等下次有线程进入库时再统一清理。

## 2. include/（对外公开，使用者会引用）

| 文件 | 作用 |
|---|---|
| `pyabi_export.h` | 跨平台符号导出宏。Windows 上，编译库本身（定义了 `PYABI_EXPORTS`）时 `PYABI_API` 为 `dllexport`，使用者侧为 `dllimport`；Linux 上为 `visibility("default")`。同时定义调用约定宏 `PYABI_CALL`。 |
| `pyabi.h` | 核心 C 接口。包含状态码 `PYABI_OK` / `PYABI_ERR_*`；值类型枚举 `NONE`、`BOOL`、`INT`、`FLOAT`、`STR`、`LIST`、`TUPLE`、`DICT`、`OBJECT`、`OTHER`；数据结构 `pyabi_value`（参数和结果共用）、`pyabi_config`、`pyabi_error`；不透明句柄 `pyabi_object`、`pyabi_result`、`pyabi_gil`。函数分为：生命周期（`init` / `shutdown` / `thread_detach`）、代码和对象（`exec` / `eval` / `import` / `getattr` / `getitem` / `setitem` / `new` / `read` / `release`）、调用（`call` / `call_method`，在 GIL 作用域内自动复用那把锁）、GIL 作用域（`gil_lock` / `gil_unlock`，可选，期间本线程的调用只加一次锁）、结果（`result_value` / `result_arg` / `result_free`），以及 `version` 和 `last_error`。 |
| `pyabi.hpp` | C++17 header-only 封装，在使用者侧编译，不进 DLL，因此不影响 ABI。提供 `Error`（纯值类型，保存状态码、异常类型、消息和 traceback）、`Status`（没有返回值的操作的结果）、`Value`（构造参数，`out()` 表示捕获输出）、`View` / `Result`（读取结果并自动释放）、`Object`（对象句柄，析构时自动 `release`）、`Gil`（可选的 GIL 作用域：期间本线程的所有调用复用同一次加锁）、`PyLock`（包装 Python 的 `threading.Lock`，等锁期间释放 GIL），以及自由函数 `init`、`shutdown`、`exec`、`eval`、`import`、`make`。门面不抛业务异常：失败以返回值上的 `ok()` / `code()` / `error()` 表达，与 C 接口的状态码一一对应，`Error::is_python()` / `is_not_found()` 判断两种需要分支的错误；`View` 的取值函数用 `fallback`，越界和类型不符都不报错，类型用 `is_none()` / `is_bool()` / `is_int()` / `is_float()` / `is_str()` / `is_list()` / `is_tuple()` / `is_dict()` / `is_other()` / `is_numeric()` 判断，`valid()` 区分越界视图和真正的 None。C++ 使用者因此不需要直接比较 `PYABI_*` 常量。 |

## 3. src/（内部实现，不对外暴露）

| 文件 | 作用 |
|---|---|
| `internal.hpp` | 库内部共享的私有头，也是唯一包含 `Python.h` 的地方。包含 `Ref`（Python 引用的 RAII）、`Runtime`（全局状态 idle / open / closing / closed，带在途调用计数和延迟释放队列）、`ThreadState`（每线程缓存的 `PyThreadState` 和 GIL 嵌套深度）、`Entry`（准入加取 GIL 的 RAII）、`Arena`（结果使用的 bump 分配器）、`guard()`（把 C++ 异常统一转换为状态码），以及三个不透明结构的真实定义。 |
| `runtime.cpp` | 生命周期、线程和错误：`pyabi_init` / `shutdown` / `thread_detach`；准入机制 `admit` / `dismiss`；每线程 GIL 的获取与释放 `acquire_gil` / `release_gil`；延迟释放队列 `drain_garbage`；错误处理 `pyabi_last_error`，以及异常和 traceback 的格式化 `describe` / `raise_*`；把路径转为宽字符用于 `PyConfig`。 |
| `api.cpp` | 对外入口函数：`exec` / `eval` / `import` / `getattr` / `getitem` / `setitem` / `new` / `read` / `release`、`call` / `call_method`、`gil_lock` / `gil_unlock`、`result_*`。内部的 `invoke` 和 `Arguments` 负责转换参数、调用 `PyObject_Vectorcall`、构建结果并处理 `PYABI_CAPTURE` 参数。 |
| `value.cpp` | 值的双向转换：`snapshot` 把 Python 对象转成 `pyabi_value` 树并放入 `Arena`，无法表达的对象退化为 `OTHER`，深度上限 64；`to_python` 把 `pyabi_value` 转成 `PyObject`；以及 `Arena` 的实现。 |
| `pyabi.map` | Linux 版本脚本。只导出 `pyabi_*` 符号，其余全部为 local，符号版本为 `PYABI_1.0`，避免泄漏内部符号。 |

## 4. 其他目录

- `tests/dev_smoke.cpp`：开发用冒烟测试（生命周期、调用、线程、性能）。
- `docs/`：设计、使用手册、验证数据和迁移分析文档。
- `CMakePresets.json`：`x64-debug` / `x64-release` / `linux-debug` / `linux-release` 预设。
