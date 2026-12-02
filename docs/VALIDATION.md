# pyabi 验证记录（M1）

## 范围

本记录只覆盖 pyabi 库本身：生命周期、值转换、两种调用方式、并发、关闭时序和性能。**不包含** TestShellServer 迁移后的验证，也不包含真实算法与仪器。

开发期自测程序 `pyabi/tests/dev_smoke.cpp` 只用于本地验证：不参与 CMake 构建、不随库发布，迁移完成后删除。复跑方法见文件头部注释。

## 环境

| 项 | Windows | RHEL |
|---|---|---|
| 系统 | Windows 11 x64 | RHEL 9.6（WSL2） |
| 编译器 | MSVC 19.44.35227，`/W4 /O2` | GCC 11.5.0，`-O2 -Wall -Wextra` |
| CMake | 3.31（VS 自带） | 3.31.8 |
| CPython | 3.13.13（`third_party/new/cpython/.../Windows`） | 3.13.13（同仓库 `.../RHEL`） |
| 库配置 | Release | Release |

## 结果

| 检查 | Windows | RHEL |
|---|---|---|
| 库编译（`/W4` / `-Wall -Wextra`） | 无警告 | 无警告 |
| 导出符号 | 21 个 `pyabi_*`，无 C++ 符号（删除 `pyabi_call_locked` 后用 `dumpbin /exports` 复核） | 22 个 + `PYABI_1.0` 版本节点（删除前的数据，未复核；版本脚本按 `pyabi_*` 通配导出，删除后应为 21 个） |
| 运行时依赖 | 仅 `python313.dll` 与 CRT | `libpython3.13.so.1.0`、`libstdc++`、`libc` |
| SONAME / RUNPATH | — | `libpyabi.so.1`；`$ORIGIN:$ORIGIN/../Python/lib` |
| 安装产物 | dll + lib + 3 个头 + CMake 包 | so.1.0.0 + 符号链接 + 3 个头 + CMake 包 |
| 开发自测 | 96/96 通过（加入 `View` / `Error` 判断函数后复跑 1 轮；此前 80/80 连续 6 轮） | 未复跑：C 接口删除了 `pyabi_call_locked`，需要在 RHEL 重新跑一次 |
| AddressSanitizer | 未复跑 | 未执行：系统缺 `libasan` |
| 引用泄漏 | 跑 20000 轮后已分配块 +93～+96（阈值 200） | +68（删除前的数据） |

自测使用不抛异常的 C++ 门面：每个失败分支通过 `ok()` / `code()` / `error()` 断言，文件里没有 `try/catch`（`std::bad_alloc` 除外）。

自测覆盖的内容：

- 版本、初始化、重复初始化拒绝。
- `exec` / `eval`，包括异常类型与 traceback。
- 无令牌调用与 GIL 作用域内调用结果一致；作用域可嵌套；令牌在别的线程上解锁返回 `PYABI_ERR_THREAD`，空令牌返回 `PYABI_ERR_ARG`。
- `PYABI_CAPTURE`：输出列表、嵌套列表、`OBJECT` 参数捕获。
- Python 异常时结果仍返回，且异常前 append 的输出保留。
- 参数转换失败时函数不执行、`*out` 为 `NULL`；非法 UTF-8 与未知类型都被拒绝。
- 快照类型：int、float、bool、None、str、list、tuple、dict、超长整数（→ `OTHER "int"`）、任意对象（→ `OTHER "object"`）、嵌套 4 层。
- `View` 判断函数：每种类型的 `is_*()` 只对本类型为真（`bool` 不算 `int`、`list` 不算 `tuple`）；`is_numeric()` 对 int / float / bool / 超长整数为真，对 str / None / 任意对象为假；越界视图与默认视图 `valid()` 为假。
- `NOT_FOUND` 与 `PYTHON` 的区分：模块不存在、子模块不存在、属性不存在、`getitem` 缺失、模块内部依赖缺失；`Error::is_python()` / `is_not_found()` 与状态码一致。
- 不抛异常的返回值：`Status`（`init` / `shutdown`）、空句柄携带错误（`import` / `attr` / `item`）、`View` 的 `fallback` 与越界 NONE 视图、`PyLock` 的 `ok()`。
- 8 线程并发调用、每线程一个 GIL 作用域、有/无 `thread_detach`。
- Python 侧线程与原生线程在同一把 Python 锁下各改 1000/500 次，结果正确。
- 重入：ctypes 回调（GIL 已释放）、Python 线程反调、外层处于 GIL 作用域时回调。
- 关闭屏障：在途调用 500 ms，`shutdown` 等待约 450 ms；关闭后调用返回 `PYABI_ERR_STATE`，旧结果仍可读，句柄仍可释放。

## 性能

口径：空函数 `def _dev_noop(): return None`，每次 100000 次调用，结果丢弃；原生基线为同进程内直接 `PyObject_Vectorcall`。单位 ns/次。Windows 为删除 `pyabi_call_locked` 后连续 4 轮的范围；RHEL 为删除前的数据，"GIL 作用域内"一行在 RHEL 上未复测。

| 模式 | Windows | RHEL |
|---|---:|---:|
| 原生 `PyObject_Vectorcall` | 17.8–20.4 | 15.7 |
| GIL 作用域内调用（C 接口） | 29–33 | 未复测（原 `pyabi_call_locked` 为 21.0） |
| GIL 作用域内调用（C++ 门面） | 35–38 | 未复测（原 `call(gil, ...)` 为 25.1–25.5） |
| 自动上锁（C 接口） | 85–90 | 80–84 |
| 自动上锁（C++ 门面） | 89–99 | 82–87 |

参考：分支 `2.x_cpython_plug_in_astra` 的 `pybridge/VALIDATION.md` 记录的空调用中位数为——Windows 锁内 88 ns、自动 170 ns；RHEL 锁内 37 ns、自动 90 ns（不同时间运行，口径相同）。

结论：

- GIL 作用域内调用是原生的 1.6–1.8 倍（C 接口），达到设计目标（≤2 倍）；C++ 门面为 1.9–2.1 倍，多出的部分是参数和结果对象的构造。比原来的 `pyabi_call_locked` 慢约 5 ns，换来少一个接口、少一种用法。仍比 pybridge 的锁内调用（Windows 88 ns）快约 2.7 倍。
- 自动上锁约为原生的 5 倍（Windows 4.8，RHEL 5.1）。Windows 比 pybridge 快约 1.9 倍；RHEL 与 pybridge 基本持平（主要开销本来就在 CPython 获取和释放 GIL）。相对 GIL 作用域内调用每次多约 55–60 ns，这部分就是一次 `PyEval_RestoreThread` + `PyEval_SaveThread` 和准入计数。
- 以上是空函数基线。真实算法耗时为微秒到毫秒级时，两种模式的差异可以忽略；需要极致开销的循环放进 GIL 作用域。

## 未覆盖

- Linux AddressSanitizer（缺运行库）、Valgrind。
- free-threaded（3.13t）、debug 版 CPython、其他 CPU 架构。
- 其他编译器 ABI（仅 MSVC 与 GCC）。
- 真实算法、仪器、TestShellServer 集成（属于第三步）。
