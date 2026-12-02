# TestShellServer 的 CPython 依赖分析

> 第一步交付物。目标：弄清 TestShellServer 用到了哪些 CPython 能力、在哪些线程以什么频率使用、现有写法有哪些问题，并据此整理出新共享库（pyabi）必须提供的、与业务无关的能力清单。
>
> 基线：`3b1b2dca` 中已提交的 TestShellServer 源码（迁移前），CPython 3.13.13。以下位置和计数均以这个版本为准，不计工作区里进行中的替换。

## 1. 范围与规模

| 文件（相对 `TestShellServer`） | CPython 调用点 | `CPyThreadLock` 声明处 | 职责 |
|---|---:|---:|---|
| `src/seq_control/pyapin.cpp` | 336 | 33 | `CPyApiIn`（钩子脚本、全局字典、日志）、`TestFramework` |
| `src/seq_control/algohandle.cpp` | 252 | 25 | 算法解析、参数构建、调用、结果提取、`print_py_log` |
| `src/main.cpp` | 22 | 0 | 解释器初始化/结束，主线程释放和恢复 GIL |
| `src/seq_control/pythreadlock.cpp` | 3 | 1 | 封装 `PyGILState_Ensure/Release`；`clear_py_error` 调用 `PyErr_Print` |
| `src/core_cmd/initcmd.cpp` | 0 | 1 | 在整个算法校验循环外持有一次 GIL |

统计方法：对基线源码去掉 C++ 注释、字符串和字符字面量，计数 `Py…(`/`_Py…(` 形式的 CPython 函数和宏，另计无括号的 `Py_BEGIN_ALLOW_THREADS`、`Py_END_ALLOW_THREADS`。包含条件编译分支，不计类型名和业务类 `PyPtapiInvocationGuard`。这是静态位置数，不是一次运行的调用次数。

构建依赖：`TestShellServer/CMakeLists.txt` 目前直接使用 `${PY_INC_DIR}`、链接 `${PY_LIB}`。迁移后只链接 `pyabi::pyabi`；部署时仍需要匹配的 CPython 运行时及业务扩展模块。

头文件泄漏：`Util.h → pyapin.h → pythreadlock.h → Python.h`，`algohandle.h` 也直接 include `Python.h`。因此几乎每个业务 .cpp 都间接依赖 Python 头文件，`PyObject*` 出现在这些公开接口里：

- `pyapin.h`：`TestFramework` 的 10 个成员和 8 个 `xxx_begin/end(PyObject* sys_info, PyObject* lock)`；`CPyApiIn::update_py_output(key, PyObject*)`、`get_log_handle()`，以及 9 个 `PyObject*` 成员和 `map<int, PyObject*>`
- `algohandle.h`：`import_pymodule()` 的返回值、`PyBody::pAlgoMethod`、`PyBody::m_AlgoArgs`、`m_pParserAlgo`、`m_AlgoModuleMap`、`collect_pyargs*(..., PyObject* result)`

运行时：Windows 和 RHEL 用的都是带 GIL 的普通构建（两边 `pyconfig.h` 都没有定义 `Py_GIL_DISABLED`）。代码里保留的 python313t（free-threaded）分支和 `PY_MINOR_VERSION < 13` 分支目前都不会编译进去。

## 2. 用到的 CPython 功能

| # | 能力 | 用到的 API（次数） | 典型位置 |
|---|---|---|---|
| F1 | 解释器生命周期 | `PyConfig_InitIsolatedConfig`、`PyConfig_SetString/SetBytesString`、`PyWideStringList_Append`、`Py_InitializeFromConfig`、`PyConfig_Clear`、`Py_IsInitialized`、`Py_FinalizeEx/Py_Finalize`、`Py_BEGIN/END_ALLOW_THREADS` | `main.cpp` 247–413；Windows 下还要执行 `os.add_dll_directory(sys.prefix)` |
| F2 | 线程挂接 / GIL | `PyGILState_Ensure/Release` 封装在 `CPyThreadLock` 中；60 处守卫声明 | 钩子、算法、结果处理及外层校验循环等 |
| F3 | 执行源码 | `PyRun_SimpleString`（49）、`PyRun_String`（2，临时命名空间诊断） | `setup_script`、`define_lot_info`、`RunIgnore*`、`RunDeviceReboot`、sys.path、sys.modules 清理 |
| F4 | 模块、属性、sys | `PyImport_ImportModule`（8）、`PyImport_AddModule`、`PyImport_GetModuleDict`、`PyModule_GetDict`（6）、`PyModule_GetNameObject`、`PyObject_GetAttrString`（11）、`PySys_GetObject("path")`、`PySequence_Contains/Index/DelItem`、`PyDict_DelItem(sys.modules, …)` | `import_api`、`is_valid`、`init_parser`、`TestFramework`、`pyres_release` |
| F5 | 调用 | `PyObject_CallObject`（7）、`PyObject_CallFunctionObjArgs`（2，其中一次传入 20 个参数）、`PyObject_CallMethod`（4，`Lock.acquire/release`） | 钩子、算法、`parse_params`、`get_log_info`、`stopAllAlgo`、`set_runtime_context_algoinfo` |
| F6 | 构造值 | `Py_BuildValue`（96，格式 `s`/`i`/`d`/`(O)`/`[s]`）、`PyLong_FromLong`、`PyFloat_FromDouble`、`PyUnicode_FromString(AndSize)`、`PyTuple_New/SetItem/SET_ITEM`、`PyList_New/SetItem/SET_ITEM/Append`、`PyDict_New` | `update_py_*`、`build_py_args`、`rebuild_py_args` |
| F7 | 读取和类型判断 | `PyArg_Parse`（`s`/`i`，15）、`PyUnicode_AsUTF8`、`PyUnicode_AsEncodedString + PyBytes_AsString`、`PyLong_AsLong`、`PyFloat_AsDouble`（9）、`PyList_Size/GetItem`、`PyTuple_Size/GetItem`、`PyDict_Keys/Next/GetItem/GetItemString/Contains`、`Py{List,Tuple,Unicode,Long,Float,Bool,Number}_Check` | `update_c_lot_info`、`check_py_sys`、`extract_outputs`、`collect_pyargs*`、`print_py_log` |
| F8 | 修改容器 | `PyDict_SetItem`/`PyDict_SetItemString`（合计 17）、`PyDict_DelItem(String)`、`PyDict_Clear`、`PyList_Clear`、`PyList_SetItem`（替换最后一行） | 全局字典更新、输出列表复位 |
| F9 | 引用计数 | `Py_INCREF/XINCREF/DECREF/XDECREF/CLEAR`（合计 93），外加借用 / 窃取 / 新引用三种语义 | 对象获取、容器组装、失败及清理路径 |
| F10 | 异常 | `PyErr_Print`（69）、`PyErr_Clear`、`PyErr_Occurred` | 调用、转换、初始化及清理路径 |
| F11 | GC | `PyGC_Collect` | `pyres_release` |
| F12 | 内部结构（已失效） | `_PyModule_Clear`、`Py_SIZE`、`ob_item`、`PyMem_FREE` | 只在 `< 3.13` 分支里，新库不提供 |

### 2.1 Python 侧约定（业务层，不进共享库）

下面这些都是业务约定，共享库只需提供能实现它们的通用能力：

- 钩子脚本：`PyCom/<stage>.py` 中的同名函数，共 24 个 stage；其中 wafer/die/module/algo 这几个 stage 还有 `initialize()`，各 stage 第一次执行前调用一次。函数无参数，返回值忽略。
- 全局状态：`__main__` 中的 `SYSINFO`（+`SYSINFO_LOCK`）、`LOTINFO`、`LOT_TEST_RESULT`、`ALGO_INFO`、`GLOBAL_DATA['outputs']`（+`GLOBAL_DATA_LOCK`），由 `setup_script` 用 Python 源码创建。
- 日志：把 `sys.stdout/stderr` 重定向到 `StringIO`，然后通过 `get_log_info(list)` 用"出参列表"的方式取回日志行。
- 算法：先用 `semight.util.parse_params(func)` 解析注解，得到 `[[name, type], ...]`；调用约定是 `algo(*inputs, *output_lists[, device_count])`，算法把结果 append 到传入的输出列表里。
- 每次算法调用前后：`semight.pyptapi.set_runtime_context_algoinfo(20 个 str)` / `clear_context_id()`，写入 ptcapi.dll 的线程局部存储（TLS）。
- 线程策略：`set_thread_policy_connect/disconnect(bool)`、`device_reboot([pins])`，同样作用于当前 OS 线程的 TLS。
- `TestFramework`：`test_framework.py` 中的 `wafer/die/module/algo_begin/end()`，调用后在 `SYSINFO_LOCK` 保护下读取 `FLOW_FLAG`，并按条件复位。

## 3. 线程与热点路径

### 3.1 调用 Python 的线程

业务代码只通过大约 15 个入口进入 Python 封装层，主要是 `exec_py_api`（31 个调用点）和 `run_py`（2 个）；其余函数都在 `exec_py_api` 内部调用。

| 线程 | 创建位置 | 调用 Python 的内容 |
|---|---|---|
| T0 主线程 | `main.cpp:316` | 初始化 → `Py_BEGIN_ALLOW_THREADS`（397）→ join T1/T2 → `Py_END_ALLOW_THREADS` → `Py_Finalize`。服务运行期间不调用 Python |
| T1 状态机 `TestShellServerCore` | `main.cpp:400` | init/engineer/testing/clean 各命令：`initialize`、PRE_PARSE_*、`init_parser`、`is_valid`/`build_py_args`、PRE/POST_LOT_START、`release_py`、`pyres_release` |
| T2 gRPC | `main.cpp:406` | 不调用嵌入的解释器（只把命令入队；`run_toolkit` 启动的是外部 python 进程） |
| T3 `LotTestThread` / T3e `EngineerTestThread` | `testingcmd.cpp:89` / `engineercmd.cpp:462` | wafer/die/module 级钩子、`RunDeviceReboot`、复测时的 `run_py` |
| T4 算法线程池 `Poco::ThreadPool(16, 24)` | `handletask.cpp:19` | `RunResetConnectionFlag`/`RunIgnore*`、`update_py_algo_info`、POST_ALGO_START/PRE_ALGO_COMPLETE（含 `algo_begin/end`）、`run_py` |
| T5 异步结果线程 `ProcRes` | `algohandle.cpp:1532`，静态对象 | `extract_outputs` → `update_py_output`、`print_py_log` |
| T6 `stop_all_algo_async` | `pyapin.cpp:176`，detach 线程 | `semight.pywlrapi.stopAllAlgo()` |

并发关系：

- T4 和 T4 会并发：`run_algo` 先单独跑 task 0，再并行跑其余 task；enhanced 模式下每个依赖分量一个 executor。因此 `run_py`、算法级钩子和 `RunIgnore*` 都会被多个线程同时调用。
- T5 和 T3/T4 一直在并发，只在 `wait_result_process_finshed` 处同步。
- T3 和 T4 不会并发（T3 阻塞在 `joinAll`）；T1 和其他线程实际上是串行的。
- T6 可能和任何线程并发，包括 `release_py`、`pyres_release` 以及 `Py_Finalize`。
- T3、T4、T5 都没有持久的 `PyThreadState`：每个最外层的 `CPyThreadLock` 都会创建一次线程状态，结束时再销毁。

执行模型约束：ptcapi.dll 的 TLS 要求 `RunReset/RunIgnore*` → `set_runtime_context_algoinfo` → 算法 → `clear_context_id` 都在同一个线程池线程上同步执行，`TaskExecutor` 目前保证了这一点。

阻塞等待目前都发生在 GIL 作用域之外，新库必须保持这一点：`check_py_sys` 等待操作员时、`fvalue_calcu_resultEx(…, true)` 最长等待 T5 10 秒时，都没有持有 GIL。

### 3.1.1 调用频率（每个 lot）

记 W = wafer 数（含复测），D = 每片 wafer 的 die 数，M = 每个 die 的 module 数，G = 每个 module 的算法组数，A = 每个 module 的算法实例数，O = 每个算法的输出数，P = 器件并行数。

| 层级 | 每个单位的 Python 入口 | 单位数 |
|---|---|---|
| Lot | 约 10 次 `exec_py_api` + 初始化/导入/释放 | 1 |
| Wafer | 4 次 `exec_py_api` | W |
| Die | 4 次 `exec_py_api`（其中 2 次 O(I) 的 `update_py_die_info`） | W·D |
| Module | 6 次 `exec_py_api`（1 次 O(I) 的 die-info） | W·D·M |
| 算法组 | 1–5 次 `PyRun_SimpleString` | W·D·M·G |
| 算法实例 | 2 次 `exec_py_api` + `run_py` + `print_py_log` | W·D·M·A |
| 输出 | 1 次 `extract_outputs` + P 次 `update_py_output` | W·D·M·A·O |

举例：W=25、D=40、M=30、A=15、O=3 时，约有 45 万次 `run_py`、110 万次 `exec_py_api`、135 万次 `extract_outputs`。算法级和输出级路径占全部 Python 往返的 85% 以上，而且正好是并发的那部分（T4 + T5）。第二个热点是 `update_py_die_info`：它按整个 lot 的测试项数 I 编组数据，每个 module 要执行 3 次。

非算法 stage 的 `exec_py_api` 每次要获取 7–9 次 GIL（前置更新 + `check_py_sys` ×2 + 钩子 + framework + `print_py_log` + 后置更新）。

### 3.2 每个算法的 GIL 获取次数（现状）

以 `AlgoRunnable::run` 为例，一个算法实例大致要经过：

| 步骤 | GIL 获取 | 其他开销 |
|---|---:|---|
| `TaskExecutor`：`RunResetConnectionFlag`（每组一次；classify 组再多 2 次 `RunIgnore*`） | 1 | 2 次 `PyRun_SimpleString`，每次都要编译源码并执行 `from semight.pyptapi import *` |
| `update_py_algo_info`（启用时） | 1 | 2 个临时 str |
| `exec_py_api(POST_ALGO_START)` | 1–2 | 加上 `TestFramework::algo_begin`：调用 1 次 + 取 flag 1 次（`Lock.acquire/release`） |
| `rebuild_py_args`（首次执行或输入引用了临时输出时） | N + 4 | N = 参数个数，每个参数单独获取一次 GIL |
| `run_py` 主调用 | 1 | 2 次 `PyImport_ImportModule("semight.pyptapi")`、2 次 `GetAttr`、20 个临时 str |
| 异步结果线程 `extract_outputs` | 每个输出 1 次，每个结果再嵌套 1 次 | `update_py_output` 每次都要 `GLOBAL_DATA_LOCK.acquire/release` |
| 异步结果线程 `print_py_log` | 1 | 创建 tuple + list，调用 `get_log_info` |
| `exec_py_api(PRE_ALGO_COMPLETE)` | 1–2 | 加上 `TestFramework::algo_end` |

结论：每个算法实例大约要获取 10–20 次 GIL、编译 2–6 次源码、import 2 次模块。这些开销可以合并成"一次进入作用域 + 多次调用"，函数和模块句柄也可以缓存。

### 3.3 已经在用"一次加锁、循环多次调用"的地方

- `initcmd.cpp:512`：在整个"遍历 module × algo → `is_valid` + `build_py_args`"循环外持有一次 GIL，循环内的 `CPyThreadLock` 只做重入计数。
- `CAlgoHandle::run_py`：在同一个 GIL 作用域里依次完成设置上下文、清空输出列表、调用算法、清除上下文。

这正是新库"高性能 call"要服务的场景。

## 4. 现状的问题

### 4.1 设计层面

1. GIL 粒度过细：热点路径里每一步都单独 `Ensure/Release`（见 3.2）。
2. 引用计数有三种语义混用：借用（`PyDict_GetItemString`、`PyList_GetItem`、`PyTuple_GetItem`）、窃取（`PyList_SetItem`、`PyTuple_SetItem`、`dict_set` 辅助函数）、新引用，正确性全靠注释约定；`m_garbagePyObject` 还做了延迟释放。
3. `PyObject*` 泄漏到业务层（见第 1 节）；`Python.h` 经由 `Util.h` 进入几乎所有编译单元。
4. 错误处理：约 70 处 `PyErr_Print` 散落在业务代码里，没有统一的返回码和错误文本。由于 stderr 已被重定向到 `StringIO`，traceback 实际上会混进 `print_py_log` 的输出里，这是一个隐式依赖。
5. 线程亲和性没有写成约定：ptcapi.dll 的 TLS 要求"设置上下文 → 调用算法 → 清除上下文"都在同一个 OS 线程上执行。
6. 生命周期：`stop_all_algo_async` 启动的是 detach 线程，`ProcRes` 是静态对象，它们都可能在 `Py_Finalize` 之后还在访问 Python。

### 4.2 阅读中发现的缺陷（迁移时一并消除）

| # | 位置 | 问题 | 风险 |
|---|---|---|---|
| B1 | `algohandle.cpp` `collect_pyargs` 2672、2681 | 对 `PyList_GetItem` 拿到的借用引用执行 `Py_CLEAR(ListItem)` | 引用计数被多减一次：参数描述列表被提前释放，之后释放 `result` 时会再次 DECREF，导致内存破坏 |
| B2 | `collect_pyargs`/`collect_pyargs_spec` + `common.cpp` `remove_list_brackets_str` | 对 `PyArg_Parse("s")` 拿到的 `char*` 原地写入 `'\0'`，等于修改 Python `str` 对象的内部缓冲 | 未定义行为；如果是驻留字符串（interned），会污染全局 |
| B3 | `collect_pyargs_spec` | 在 GIL 内拿到 `char*`，释放 GIL 之后才使用（包括 B2 的写入） | 在 GIL 之外读写 Python 对象的内存 |
| B4 | `run_py` + `ProcRes` | `AlgoRes.param_tuple` 是不持有引用的裸指针。同一个算法的下一次 `run_py` 会对同一个元组执行 `PyList_Clear` 清空输出；输入引用临时输出时，`rebuild_py_args` 还会 `Py_XDECREF` 旧元组 | 前一次的结果可能丢失或被下一次覆盖；可能出现释放后使用 |
| B5 | `update_py_wafer_info` 873、877 | `PyDict_SetItem(dict, Py_BuildValue("s", …), list)` 中的 key 没有释放 | 每个 wafer 泄漏 2 个 str |
| B6 | `update_c_lot_info` | key 不是 str 时 `infos == NULL`，仍然传给 `PyDict_GetItemString` | 空指针 |
| B7 | `check_py_sys` 与 `get_flow_flag` | 前者读写 `SYSINFO` 时不加 `SYSINFO_LOCK`，后者加锁 | 和 Python 侧线程之间存在竞态 |
| B8 | `exec_py_api` | `m_APIndex`、`m_APInitialCallMap` 会被多个 T4 线程同时写，没有加锁 | 钩子的 `initialize()` 可能被执行两次 |
| B9 | `release_py` 与 `print_py_log` | 前者先拿 GIL 再拿 `mtxLogInfo`，后者先拿 `mtxLogInfo` 再拿 GIL | 加锁顺序相反，存在 ABBA 死锁风险，目前只是被 `cleancmd:46` 的等待掩盖了 |
| B10 | `ProcRes`（T5）、T6、`~TestFramework` | T5 在 `Py_Initialize` 之前就已启动，在 `Py_Finalize` 之后才 join；T6 从不 join | 结束阶段可能访问已经 finalize 的解释器 |
| B11 | `print_py_log` | 并发的算法共用同一个 `sys.stdout` 缓冲 | 日志会被记到恰好去取日志的那个调用方名下 |
| B12 | `update_c_lot_info` | 值不是 str 时 `PyArg_Parse("s")` 失败，留下的 `TypeError` 没有清除（第三步 A/B 对比中发现） | 服务自己写入 `LOTINFO` 的晶圆整数字段（`SIZE`、`STEPX`、`ALIGNDIEX` 等）在 `pre_parse_end` 之后每个 lot 都会触发。挂起的异常被带进下一次无关的 Python 调用：RHEL 上 `pre_test_start` 钩子以 `SystemError` 中断；钩子在 `pre_parse_start` 写入非 str 值时，随后的 `sys.path.append` 静默失败，算法全部导入失败 |

## 5. 对新共享库的能力要求（与业务无关）

| 编号 | 能力 | 覆盖 | 说明 |
|---|---|---|---|
| R1 | 运行时：配置 home、搜索路径、isolated、`write_bytecode` 和 Windows DLL 目录；初始化后释放 GIL，关闭时拒绝新调用，等待已进入库的调用及批量作用域退出 | F1 | 库无法停止 `ProcRes` 或 detach 线程。宿主须先停止提交、排空并 join，释放业务句柄，最后由初始化线程 finalize |
| R2 | 普通 `pyabi_call` 自动管理 GIL；批量时用 `pyabi_gil_lock` 取得同线程令牌，期间的 `pyabi_call` 复用这把锁，最后释放一次 | F2 | 循环内不重复进入/退出解释器；令牌不能跨线程，也不保证整批操作互斥 |
| R3 | 在调用方线程上同步执行，不转发到其他线程 | F2/F5 | ptcapi.dll 的 TLS 要求如此 |
| R4 | 执行源码、求表达式的值；诊断需要独立命名空间时，可通过 Python 内建函数传入显式字典 | F3 | 热路径可缓存已解析的可调用对象，不必每次执行一段源码 |
| R5 | import / getattr / 返回不透明对象句柄；通过通用容器和方法接口维护 `sys.path`、`sys.modules` | F4 | 库管理引用；哪些模块随 lot 卸载、按什么目录筛选，由宿主决定 |
| R6 | 调用：位置参数为原生值或对象句柄；返回值转换为原生值树 | F5–F7 | 不暴露 `PyObject*` |
| R7 | 参数可标记 `PYABI_CAPTURE`：传参不变，在调用结束、离开 GIL 前复制该参数的最终内容；Python 抛错时同时保留异常和已写入的出参 | F5–F8 | `run_py` 在每轮前清空复用的输出列表（`algohandle.cpp:1701–1708`）。异步结果队列应传独立快照，不传下轮可能清空或释放的元组（同文件第 1721 行） |
| R8 | 容器操作：任意对象的 getitem/setitem，方法调用（`get`/`pop`/`clear`/`append`），可拿到嵌套 dict/list 的句柄 | F7/F8 | 覆盖全局字典的全部用法 |
| R9 | Python 业务锁可用通用 RAII 守卫调用 `acquire/release`；对 `threading.Lock`，阻塞等待由 CPython 释放 GIL | F5 | `SYSINFO_LOCK`、`GLOBAL_DATA_LOCK` 保护复合读写，与 GIL 不可互换。业务决定锁保护的范围；C++ 阻塞等待和 join 不放进 GIL 作用域 |
| R10 | 原生值模型：none / bool / int64 / double / utf8 / list / tuple / dict / 对象句柄；输出字符串复制到结果中，不借用 Python 缓冲 | F6/F7 | 消除 B2、B3 |
| R11 | 错误：状态码 + 错误文本（异常类型、消息、traceback）；可选是否同时写入 `sys.stderr`，兼容现有日志行为；C++ 门面把状态码装进返回值 | F10 | 替代 `PyErr_Print` |
| R12 | GC 和诊断：`gc.collect` | F11 | |
| R13 | stdout/stderr 重定向与按行取出可由宿主通过通用接口实现 | F3/F5 | 日志属于哪个算法是业务策略，不由库决定 |
| R14 | ABI 要求：纯 C 接口、不透明句柄、固定宽度值类型、UTF-8 + 长度、配置带 `struct_size`、库分配的内存由库释放、不跨边界抛异常、cdecl | — | C 可直接调用；C++17 用 RAII 自动管理句柄、结果和批量作用域。不要求其他语言绑定 |
| R15 | 未来可另行评估 free-threaded 构建，不属于 v1 验收 | — | v1 面向 CPython 3.13.13 普通 GIL 构建。稳定的是宿主侧的 C ABI，不承诺 CPython `abi3` |

## 6. 第二步计划（独立共享库，不改 TestShellServer）

以仓库现有 `pyabi` 的公开头文件、实现和开发测试为起点；[设计草案](DESIGN.md) 与 [API 手册](API.md) 不代替实测。按以下顺序验收：

1. **冻结 ABI 和所有权。** 对照 R1–R14 核对 `pyabi.h` / `pyabi.hpp`：输入借用到调用结束；对象句柄由库持有 Python 强引用；结果是可跨线程移动的原生快照；错误返回状态码和可复制的 traceback。用不含业务名的示例验证；不把钩子、`FLOW_FLAG`、测量结果解释或 lot 清理策略搬入库。
2. **验证两种 call。** 同一个已解析的函数，普通路径用 `fn.call(args)`；批量路径用一个 `pyabi::Gil` 作用域包住循环，循环内照常 `fn.call(args)`，作用域内的调用自动复用那把锁。无须返回值或捕获出参时用 `fn.call_discard()`。两条路径共用转换和异常语义，在调用方线程执行；测试异常退出会自动释放令牌、错线程令牌被拒绝、输出列表先 append 再抛错且快照仍可跨线程读取。门面不抛业务异常：失败用 `ok()` / `code()` / `error()` 判断，链式调用在链尾检查一次即可。
3. **独立构建、安装和链接。** 在 Windows x64 和 RHEL x86_64 生成 DLL / SO 与 CMake 包。用库外最小 C/C++ 消费者从安装目录 `find_package(pyabi)`，只链接 `pyabi::pyabi`，不包含 `Python.h`、不直接链接 libpython；一并验证运行时及扩展模块可加载。
4. **验证并发、停机和开销。** 覆盖多线程调用、在途批次与 shutdown 竞合、宿主排空后由初始化线程关闭。Release、同进程、同一空函数、预取句柄、丢弃结果，各循环 100000 次，对比原生 `PyObject_Vectorcall`、无令牌的 `pyabi_call`、GIL 作用域内的 `pyabi_call`（只在循环外取一次令牌）。分平台记录每次耗时与相对倍数；沿用设计目标：锁内不超过原生的 2 倍、自动调用不超过 5 倍，未达标单列，不把目标当成已测结果。

第三步再迁移 TestShellServer。届时以服务不再包含 `Python.h`、操作 `PyObject*` / 原生 GIL / 引用计数或直接链接 libpython，同时保持脚本、线程亲和性和业务同步行为为验收条件。
