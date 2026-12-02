# pyabi 设计（v1 草案，评审用）

配套文档：[API.md](API.md) 面向使用者，[cpython_usage_analysis.md](cpython_usage_analysis.md) 是迁移前的依赖分析。

## 0. 范围

| 项 | 决定 |
|---|---|
| 定位 | 通用 CPython 嵌入层，不含业务逻辑；业务语义全部由使用者用通用接口实现 |
| 目标平台 | Windows x64（MSVC）、Linux x86_64（GCC），同一套 C ABI |
| 运行时 | CPython 3.13，GIL 构建；不使用 Stable ABI |
| 本版不做 | C# 绑定、free-threaded（3.13t）、子解释器、重复初始化、沙箱、跨进程句柄 |
| 消费者 | TestShellServer 通过已安装的 `find_package(pyabi)` 消费，不 `add_subdirectory` |
| 参考实现 | 分支 `2.x_cpython_plug_in_astra` 的 `pybridge`（已实测，含 TestShellServer 迁移）。pyabi 沿用它的生命周期和所有权结论，接口收敛为 21 个函数，并补上线程状态缓存和通用性缺口 |

## 1. 线程与 GIL

### 1.1 初始化线程

- `pyabi_init` 在调用它的线程上创建解释器，随后让其他线程可以进入，并释放 GIL。
- 初始化线程的 `PyThreadState` 由库保存，用于 `pyabi_shutdown` 时 finalize。
- `pyabi_shutdown` 只能在初始化线程调用：先置 closed 标志，再等在途调用和未解锁的 GIL 令牌归零，最后清理所有句柄、finalize。

### 1.2 其他线程

每个调用过库的线程有一份缓存：

```c
struct ThreadState {
    PyThreadState* cached;  /* 本线程的解释器状态，空闲时已分离（detached） */
    uint32_t depth;         /* GIL 嵌套计数 */
    bool main;              /* cached 属于初始化线程 */
    bool ensured;           /* cached 由一次尚未配对的 PyGILState_Ensure 建立 */
    bool borrowed;          /* 最外层进入时线程已附着（Python 线程或回调） */
};
```

进入、离开的三条路径：

| 情形 | 进入 | 离开 |
|---|---|---|
| 首次进入本线程 | `PyGILState_Ensure()` 建立并注册状态，缓存指针 | `PyEval_SaveThread()`，状态保留 |
| 后续进入 | `PyEval_RestoreThread(cached)` | `PyEval_SaveThread()` |
| 线程已附着（Python 线程、ctypes 回调） | 不做任何操作，记 `borrowed` | 同样不做任何操作 |

- 首次进入用 `PyGILState_Ensure` 建立状态，线程退出时在 `pyabi_thread_detach` 里用 `PyGILState_Release` 配对回收。这样省掉了每次调用的状态创建/销毁，Windows 上自动上锁从 pybridge 的 170 ns 降到约 85 ns。
- 缓存条目不是线程局部的析构对象：Windows 下线程退出时执行 DLL 的线程局部析构函数可能仍处于 loader lock，此时获取 GIL 有死锁风险。因此只在 `pyabi_thread_detach` 或 `pyabi_shutdown` 时回收。
- 死锁场景：`thread_local` 变量的析构带着 loader lock 运行，如果在析构函数里删除缓存，就需要获取 GIL，两个线程会互相等待：
  - 线程 A：持有 loader lock（正在退出，正在执行 `thread_local` 析构），想获取 GIL；
  - 线程 B：持有 GIL（正在执行 Python 代码），此时若触发了需要 loader lock 的操作（例如 `LoadLibrary`、导入扩展模块、创建新线程），就会等待 loader lock。
  - A 等 B 释放 GIL，B 等 A 释放 loader lock，形成死锁。
- 不调 `pyabi_thread_detach` 的短命线程会残留一份线程状态，直到 `shutdown`。

### 1.2.1 嵌套与「中途释放 GIL」

`depth` 计数不能单独作为「当前持有 GIL」的依据：外层 pyabi 调用进行中，内层 Python 代码可能通过 ctypes 或 `Py_BEGIN_ALLOW_THREADS` 释放了 GIL，然后回调进 pyabi。此时 `depth > 0` 但线程已经不在解释器上。

因此每一层进入都以 `PyThreadState_GetUnchecked()` 的实际结果为准：若 `depth > 0` 却发现线程已分离，这一层用 `PyGILState_Ensure` 重新附着，并在离开时用 `PyGILState_Release` 精确撤销。每个 `Entry`/令牌都记录了自己是否这样做（`Acquired`），释放时不会多减也不会少减。

### 1.3 GIL 作用域（令牌）

- `pyabi_gil_lock` 返回一个令牌，记录所属线程和自己那一层的 `Acquired`；可以嵌套，`pyabi_gil_unlock` 按层撤销。令牌只用于解锁，没有别的接口接收它。
- 令牌记录了所属线程，跨线程解锁返回 `PYABI_ERR_THREAD`。
- 持有令牌期间，本线程的所有接口（包括 `pyabi_call`）都走 1.2.1 的嵌套路径：只做深度计数，不再 Restore/Save、不再做准入计数。因此不需要单独的"持锁调用"接口；v1 草案中的 `pyabi_call_locked` 已删除，它比作用域内的普通调用只快约 5 ns，却让调用方多掌握一套用法。
- 令牌同时承担"准入"作用：`shutdown` 会等待未解锁的令牌，所以已准入的批次可以跑完。
- **令牌不是互斥锁**：持有期间，其他线程只能在本线程执行 Python 代码（字节码、`__del__`、阻塞操作）时插进来，两次调用之间插不进来；但库不保证这一点能用于互斥，互斥要用 Python 业务锁。
- **持有令牌时在 C/C++ 里等待别的线程会死锁**：对方调 pyabi 要等 GIL，而 GIL 在等待方手里。普通调用一返回就释放 GIL，没有这个问题。尽量避免 CPython 和 pyabi 混合使用；GIL 作用域尽量小，只在真正高频的地方使用，与自动上锁相比每次调用相差 55–60 ns。

### 1.4 Python 自己创建的线程

Python 若通过 `threading` 或 ctypes 回调在库自己没有登记的线程上进入 C 代码，CPython 会自行处理线程状态；库不参与，也不阻塞它们。`shutdown` 只等待经 pyabi 发起的调用，所以使用者必须先停掉这类线程。尽量避免 CPython 和 pyabi 混合使用。

## 2. 内存与所有权

| 对象 | 归属 | 释放方式 | 需要 GIL |
|---|---|---|---|
| `pyabi_object` | 持有 1 个 Python 强引用 | `pyabi_release` | 释放时不需要，见 2.1 |
| `pyabi_result` | 纯原生数据，单块分配 | `pyabi_result_free` | 不需要 |
| `pyabi_gil` | 库内部结构 | `pyabi_gil_unlock` | 释放时不需要 |
| `pyabi_error` | 每线程一份 | 自动覆盖 | 不需要 |
| 输入值 | 调用方 | 调用方自己管理 | — |

### 2.1 句柄释放

- 当前线程持有 GIL：立即 `Py_DECREF`。
- 否则：把裸指针放入待释放队列后返回，不会被阻塞。队列在下一次任意线程进入库时（已经持有 GIL）统一清理，`shutdown` 时也会清一次。
- `shutdown` 之后调用 `pyabi_release`：解释器已经 finalize，只释放外壳内存。此时不会访问 Python。

### 2.2 结果

- 转换在持 GIL 时一次性完成，生成不与 Python 共享内存的树。
- 结果的所有指针指向结果自身的分配，`pyabi_result_free` 一次释放。
- 结果可以跨线程读取、转交、释放，也可以在 `shutdown` 之后继续使用。

## 3. 错误

- 每个线程一份 `pyabi_error`，每次接口调用开始时清空，`pyabi_last_error()` 返回它的只读视图，指针在该线程下次调用前有效。
- 成功路径只把错误码置 0 并清空字符串（保留容量），不做内存分配。
- Python 异常在持 GIL 时取出异常对象，格式化成类型名、消息和 traceback 文本后填进 `pyabi_error`。`PYABI_PRINT_ERRORS` 打开时，在解锁前额外调用 `PyErr_DisplayException` 写到 `sys.stderr`，效果等同 `PyErr_Print`，但遇到 `SystemExit` 不会终止进程。只打印 `PYABI_ERR_PYTHON`，`NOT_FOUND` 不打印。
- 非 Python 错误（参数、状态、线程）只填 `code` 和 `message`，`type` 为空字符串。

## 4. 值与转换

- 输入：`pyabi_value` 递归转换，规则见 API.md 3.1。不合法的输入一律返回 `PYABI_ERR_ARG`，函数不会被执行；`PYABI_OBJECT` 必须是有效句柄。
- 输出：见 API.md 3.1 的四条规则，保证"调用成功就一定有结果"，无法表达的对象退化为 `PYABI_OTHER`（带类型名），而不是让整个调用失败。这与原服务"读不到就当空值"的容错方向一致。
- 深度上限 64：输入超过时报错，输出超过的部分转成 `PYABI_OTHER`；不跟随循环引用（深度上限即保护）。
- 快照 list/dict 前先持有全部元素的引用，避免数值转换（`__index__`/`__float__`）执行的 Python 代码修改容器后访问失效指针。
- `PYABI_CAPTURE` 在调用返回后、解锁前转换捕获参数；即使函数抛异常也照常转换，返回值记为 `NONE`。这一条对应原服务"异常前已 append 的输出照常记录"的行为。

## 5. 调用路径

```
pyabi_call(fn, args, n, out)
  ├─ 参数校验                                    —— 无锁、无 GIL
  ├─ 准入计数 +1                                  —— 一条原子操作（GIL 作用域内跳过）
  ├─ 取/复用本线程 GIL                            —— RestoreThread（首次为 Ensure）并清理延迟释放队列；
  │                                                  GIL 作用域内只把深度 +1
  ├─ 转换参数 → PyObject
  ├─ PyObject_Vectorcall（参数槽多留一格给 self）
  ├─ 取异常对象（若有）
  ├─ 转换返回值（out != NULL 时）与 CAPTURE 参数
  ├─ 可选打印 traceback
  ├─ 释放临时引用
  ├─ 释放 GIL                                     —— SaveThread；GIL 作用域内只把深度 -1
  └─ 准入计数 -1
```

所有接口只有这一条路径。GIL 作用域（1.3）内，准入计数和 Restore/Save 都被跳过，只剩深度计数。`out == NULL` 时跳过返回值与 CAPTURE 的转换，是热路径上最省的形态。

结果在构造时一次性分配：一棵原生值树放在名为 `Arena` 的 bump 分配器里（内联 512 字节，超出才另分配块），`pyabi_result_free` 只做常数次 `delete`。因此 `pyabi_read` / `pyabi_call` 的结果生成没有逐个节点的 `new`。

## 6. 构建与部署

### 6.1 构建

| 项 | 值 |
|---|---|
| CMake | ≥ 3.21（`FindPython3` 的 Development.Embed 组件），C++17；和 commonUtil 一样用 `CMakePresets.json`（Ninja，`x64-debug/x64-release/linux-debug/linux-release`），版本信息用 `cmake/VersionInfo.cmake` |
| CPython 来源 | `find_package(Python3 3.13 EXACT COMPONENTS Development.Embed REQUIRED)`，默认 `Python3_ROOT_DIR` 指向仓库内的 `third_party/new/cpython/cpython-3.13.13/install/<平台>`；可用 `-DPYABI_PYTHON_ROOT=` 覆盖 |
| 产物 | `out/build/<preset>/bin/pyabi.dll`（+ `lib/pyabi.lib`）/ `out/build/<preset>/lib/libpyabi.so`（无 SONAME 版本后缀，和 commonUtil 一致） |
| 导出 | Windows 用 `PYABI_API`（`__declspec(dllexport)`）；Linux 用 `pyabi.map` 版本脚本，符号版本 `PYABI_1.0`，只导出 `pyabi_*` 和版本函数 `version` |
| CMake 包 | 构建目录本身就是 CMake 包（`export()` 生成 `pyabiTargets.cmake`，另有 `pyabiConfig*.cmake`）；`cmake --install` 也会安装 `include/`、`bin`/`lib`、`lib/cmake/pyabi/*.cmake` |
| CMake target | `pyabi::pyabi`，`INTERFACE_INCLUDE_DIRECTORIES` 指向 `pyabi/include`，不传播 Python 依赖 |
| Linux RUNPATH | `$ORIGIN:$ORIGIN/../Python/lib`，保证部署到 `lib/` 的 `libpyabi.so` 能找到 `libpython3.13.so`（可执行文件的 RUNPATH 不作用于传递依赖） |
| Debug | 和服务同一个构建类型构建（Debug 服务链接 Debug 版 pyabi）。库内部在 `_DEBUG` 下包含 `Python.h` 时临时 `#undef _DEBUG`，所以 Debug 版仍链接 release 的 `python313.dll` |

构建顺序：`package.py`（Windows）和 `buildServer.sh`（Linux）在 TestShellServer 之前构建 pyabi。手动构建：在 `pyabi/` 下 `cmake --preset x64-release && cmake --build out/build/x64-release`。

### 6.2 TestShellServer 消费方式

```cmake
# 预设名和构建类型与 TestShellServer 相同
set(PYABI_BUILD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../pyabi/out/build/${PYABI_PRESET})
find_package(pyabi 1 CONFIG REQUIRED PATHS ${PYABI_BUILD_DIR} NO_DEFAULT_PATH)
target_link_libraries(${PROJECT_NAME} PRIVATE pyabi::pyabi)
# 不再需要: PY_INC_DIR、${PY_LIB}；运行时仍需部署 python313.dll / libpython3.13.so
```

部署目录：

```
bin/   ptSemight-TestShellServer
Dll/   pyabi.dll ...          (Windows)
lib/   libpyabi.so ...        (Linux)
Python/  (CPython 运行时)
PyCom/   (业务脚本，位置不变)
```

Linux 发布时，`buildServer.sh` 把 `out/build/linux-<type>/lib/libpyabi.so` 复制到 staging 的 `lib/`（服务的 RUNPATH `$ORIGIN/../lib` 能找到它）。

## 7. 性能

验收口径：空函数调用循环 100000 次，结果丢弃；基线是同进程内直接 `PyObject_Vectorcall`。实测数据见 [VALIDATION.md](VALIDATION.md)，摘要如下（ns/次）：

| 模式 | 目标 | Windows 实测 | RHEL 实测 |
|---|---|---:|---:|
| 原生基线 | — | 17.8–20.4 | 15.7 |
| GIL 作用域内调用（C 接口 / C++ 门面） | ≤ 2× 基线 | 29–33（1.6–1.8×） / 35–38（1.9–2.1×） | 未复测 |
| 自动上锁调用（C 接口 / C++ 门面） | ≤ 5× 基线 | 85–90（4.8×） / 89–99 | 80–84（5.1×） |

达成手段：线程状态缓存（省掉每次 Ensure 的状态创建）、GIL 作用域内只做深度计数、`out == NULL` 跳过快照、单块分配的结果树、准入只用一条原子操作。RHEL 的自动上锁略超 5 倍（5.1×），差额来自 CPython 自身 GIL 切换，库内已无可削减的部分；需要极致开销时把循环放进 GIL 作用域。

删除 `pyabi_call_locked` 的代价：作用域内的普通调用比原来的 `pyabi_call_locked`（Windows 24–26 ns，RHEL 21 ns）多约 5 ns，C 接口仍在 2 倍目标之内；C++ 门面因为参数和结果对象的构造，偶尔略超 2 倍。真实算法耗时在微秒到毫秒级，这点差异可以忽略。

## 8. 与 pybridge 的差异

| pybridge | pyabi | 原因 |
|---|---|---|
| `Session` 作为资源域 | 去掉；句柄直接引用对象，`shutdown` 统一清理 | 生命周期是消费方的策略（lot / recipe / 测试会话），不该由库规定；去掉后库只剩"运行时 + 句柄 + 调用 + 值"四个概念，任何宿主都能直接映射。消费方用一个自己的类管理生命周期，见第 9 节 |
| `Prepared`/Frame 预编参数帧 | 去掉；每次调用重新转换参数 | 原服务的算法参数本来就是每轮重建（`rebuild_py_args`），输出槽语义改为 `PYABI_CAPTURE`，更直观 |
| `shared_dict` + `exchange_if_in`/`increment` | 去掉；用 `getitem`/`setitem`/`call_method` + `PyLock` 组合 | 同样的原子性，但接口只有 3 个通用函数；特殊逻辑可以写成 Python 辅助函数再用 `exec` 定义 |
| before/finally 调用链 | 去掉；使用者按顺序直接调用，热路径可再包一个 `Gil` 作用域 | 顺序由使用者代码表达，更容易读、容易调试 |
| `pb_error*` 出参 | `pyabi_last_error()` 线程局部 | 每个接口少一个参数，C# 等后续绑定更好写 |
| 35 个导出 | 21 个 | 见 API.md 4.5。v1 草案曾有 22 个，其中 `pyabi_call_locked` 已删除（见 1.3） |

## 9. 消费方的生命周期管理（推荐模式）

库不提供资源域，消费方用一个自己的类（下称"作用域类"，例如 TestShellServer 的 `LotScope`）管理一段时间内用到的 Python 资源。库为此保证三点：

1. `pyabi_release` 在任意线程安全、不阻塞、不需要 GIL，所以作用域类的析构函数可以直接释放全部句柄，不用关心当前在哪个线程。
2. `pyabi_shutdown` 自带准入门槛并等待在途调用，所以作用域类只要在 `shutdown` 之前析构即可，不需要自己实现"等待在途调用"。
3. 同一个句柄不能一边使用一边释放（与 CPython 的 `Py_DECREF` 规则相同）。这是消费方的责任：作用域类必须在所有可能使用它的线程停止之后才析构。

作用域类一般负责：

| 职责 | 做法 |
|---|---|
| 持有常用对象 | 构造时 `import(...).attr(...)` 取得句柄，作为成员保存 |
| 记录自己加的 `sys.path` 项 | 加之前检查是否已存在，只记录自己新加的；析构时只删除记录过、且当前仍在 `sys.path` 中的项 |
| 记录自己导入的模块 | 析构时从 `sys.modules` 中 `pop`，再 `gc.collect()`；只删除自己导入的名字 |
| 清理全局状态 | 原地 `clear()`，保持 dict 和锁对象的身份不变，避免其他模块里缓存的引用失效 |
| 释放句柄 | 成员 `pyabi::Object` 析构时自动 `release` |

时序约束（必须遵守）：

```
停止提交新任务 → join 所有会使用这些句柄的线程 → 作用域类析构 → （进程退出前）pyabi::shutdown()
```

示例骨架：

```cpp
class LotScope {
public:
    LotScope() : main_(pyabi::import("__main__")),
                 sysinfo_(main_.attr("SYSINFO")),
                 sysinfo_lock_(main_.attr("SYSINFO_LOCK")) {
        if (!main_ || !sysinfo_ || !sysinfo_lock_) failed_ = true;   // 空句柄带着错误，不抛异常
    }
    ~LotScope() {
        sysinfo_.method("clear");                  // 原地清理，保持对象身份
        const auto path = pyabi::import("sys").attr("path");
        for (auto& dir : added_paths_) path.method("remove", {dir});
        const auto modules = pyabi::import("sys").attr("modules");
        for (auto& name : loaded_modules_) modules.method("pop", {name, pyabi::Value()});
        pyabi::exec("import gc; gc.collect()");
        // 每一步都可能失败，但只是返回带错误的对象，析构照常走完
    }                                              // 成员 Object 自动 release
    bool failed() const { return failed_; }
    void add_path(const std::string& dir);         // 只记录自己新加的项
    pyabi::Object load(const std::string& module); // 记录模块名
private:
    pyabi::Object main_, sysinfo_, sysinfo_lock_;
    std::vector<std::string> added_paths_, loaded_modules_;
    bool failed_ = false;
};
```

析构函数里不需要 `try/catch`：门面的调用不会抛业务异常，边清理边记录错误即可。

作用域类属于消费方代码，不进 pyabi，也不受 pyabi 的 ABI 约束，可以按业务需要随意演进。

## 10. 迁移映射（第三步用）

| 原实现 | 新实现 |
|---|---|
| `CPyThreadLock` | 隐式：每个接口自己加锁。只有两类地方保留 `pyabi::Gil` 作用域：热路径上的固定调用序列；几次不执行 Python 代码的容器操作需要对其他线程表现为一次完成（原来靠 `CPyThreadLock` 保证） |
| `PyRun_SimpleString` | `pyabi_exec` |
| `PyImport_ImportModule` + `PyModule_GetDict` + `PyDict_GetItemString` | `pyabi_import` + `pyabi_getattr`；`NOT_FOUND` 才回退 |
| `PyObject_CallObject` | `pyabi_call` |
| `PyObject_CallMethod(lock, "acquire")` | `pyabi::PyLock` 或 `call_method` |
| `Py_BuildValue` / `PyList_New` / `Py_SET_ITEM` | `pyabi_value` 构造 + `pyabi_new` |
| `PyDict_SetItem` / `PyList_Append` / `PyList_Clear` | `pyabi_setitem` / `call_method("append")` / `call_method("clear")` |
| `PyArg_Parse` / `PyFloat_AsDouble` / `PyList_Size` | `pyabi_result_*` + `View` |
| `PyList_Check` / `PyUnicode_Check` / `PyDict_Check` / `PyNumber_Check` | `View::is_list()` / `is_str()` / `is_dict()` / `is_numeric()` |
| `Py_INCREF/DECREF/CLEAR` | 不存在；由 `Object`/`Result` 的 RAII 管理 |
| `PyErr_Print` | `PYABI_PRINT_ERRORS` + `pyabi_last_error` |
| `PyGC_Collect` | `pyabi_exec("import gc; gc.collect()")` |
| `Py_Finalize`（main） | `pyabi_shutdown` |
| `release_py` / `pyres_release` 中的 DECREF、`sys.modules.pop`、`sys.path.remove` | 消费方作用域类的析构（第 9 节） |

行为等价要求见 `cpython_usage_analysis.md` 第 5 节；逐项核对在第三步迁移方案中给出。

---

## 11. C++ 门面的错误模型

C 接口的错误模型只有一种：状态码 + 线程局部的 `pyabi_last_error`。门面不引入第二种模型，只是把状态码搬到返回值里，让 C++ 使用者不用 `pyabi_object*` 空指针判断。

| 层次 | 失败怎么表示 | 为什么 |
|---|---|---|
| C ABI | `int` 状态码；详情在 `pyabi_last_error()` | 所有语言都能直接消费，不要求异常机制 |
| C++ 门面 | 返回值自带 `ok()` / `code()` / `error()` | 与 C 接口一一对应；不抛异常，调用方不必写 `try/catch`，也不会因为漏接异常而终止线程 |

### 11.1 错误跟着返回值走

失败时门面把 `pyabi_last_error()` 的内容复制成 `std::shared_ptr<const pyabi::Error>`，放进返回的 `Object`、`Result` 或 `Status`。复制发生在 C 调用刚返回时，因为下一次 pyabi 调用会清空线程上的记录。

这样做的直接后果有两件事：

- 错误可以活得比 `Gil` / `PyLock` 作用域长。若改成"失败时去读 `pyabi_last_error()`"，作用域析构里的 `pyabi_gil_unlock` / `release` 会先清空记录，错误就丢了。
- 空句柄可以把错误继续往下传。`attr`、`item`、`set`、`read`、`call`、`method` 发现句柄为空且自身带错误时，不再调用库，直接返回同一个错误，所以链式调用只要在链尾检查一次。

### 11.2 取值函数不报错

`View` 的 `as_int` / `as_float` / `as_str` / `as_bool` 接受一个 `fallback`，类型不符时返回它；`operator[]` 越界返回 NONE 视图；`size()` 对非容器返回 0；`copy()` 遇到无法表达的值返回 `nullopt`。这样"读结果"这条路径完全不需要判断错误，而类型判断用 `is_str()` / `is_list()` / `is_int()` 等函数做。

代价是可能把"类型不符"和"值恰好等于 fallback"混起来。需要区分时先用 `is_*()` 判断类型；要区分"越界得到的 NONE 视图"和"真正的 None"时用 `valid()`。

### 11.3 C++ 代码不出现 `PYABI_*` 常量

`PYABI_*` 常量属于 C 接口。门面把使用者需要分支的地方都做成了成员函数，使用者代码里不再和常量比较：

| 需要判断 | C 接口写法 | 门面写法 |
|---|---|---|
| 值的类型 | `value->type == PYABI_STR` | `view.is_str()`，每种结果类型一个（`is_none` ... `is_other`） |
| 数值协议 | `type == PYABI_OTHER && (flags & PYABI_NUMERIC)` | `view.is_numeric()`，同时覆盖 `BOOL` / `INT` / `FLOAT`，与 `PyNumber_Check` 一致 |
| 位置上有没有值 | `value != NULL` | `view.valid()` |
| Python 抛出异常 | `code == PYABI_ERR_PYTHON` | `error->is_python()` |
| 查找的对象不存在 | `code == PYABI_ERR_NOT_FOUND` | `error->is_not_found()` |

取舍：

- 类型判断严格对应 `type()`，`is_int()` 不包含 `BOOL`。如果让 `is_int()` 也接受 `BOOL`（像 Python 的 `isinstance(True, int)`），`is_int()` 和 `is_bool()` 就会同时为真，判断不再与 `type()` 一一对应；需要两者都接受时写 `is_int() || is_bool()`，读代码的人一眼能看出来。
- 只为 `PYTHON` 和 `NOT_FOUND` 两种状态码提供判断函数：它们是使用者真正会分支的两种情况（Python 异常已经打印过、找不到就回退）。其余状态码表示用法或环境错误，记录 `code()` 和 `message()` 即可，不值得各配一个函数。
- `type()`、`flags()`、`native()`、`code()` 仍然保留，供需要底层值的场合（如日志里打印状态码）使用。

### 11.4 不提供抛异常的接口

需要异常风格的消费者在门面之上包一层即可（见 `API.md` 5.2）；库不维护两套接口，也不通过宏在"抛 / 不抛"之间切换。C 边界不跨异常这一条（`cpython_usage_analysis.md` R14）同样适用于门面。
