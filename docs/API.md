# pyabi API 手册（v1 草案）

pyabi 把嵌入式 CPython 封装成一个纯 C 接口的共享库（Windows `pyabi.dll`，Linux `libpyabi.so.1`）。使用者不需要 `Python.h`，不需要管理 GIL，也不需要管理引用计数。

库本身不含任何业务逻辑，只提供 5 个概念：

| 概念 | 是什么 | 对应接口 |
|---|---|---|
| 初始化 | 每个进程一个解释器 | `pyabi_init` / `pyabi_shutdown` |
| 对象 | 指向 Python 对象的句柄（模块、函数、dict、锁……） | `pyabi_import` / `pyabi_getattr` / `pyabi_getitem` / `pyabi_new` / `pyabi_release` |
| 调用 | 调用函数或方法，参数和结果都是原生值 | `pyabi_call` / `pyabi_call_method` |
| 值与结果 | 原生值 `pyabi_value`；结果 `pyabi_result` 是脱离 Python 的只读副本 | `pyabi_result_*` |
| GIL 作用域 | 可选：在一段代码里只加一次锁，期间本线程的所有调用复用它 | `pyabi_gil_lock` / `pyabi_gil_unlock` |

C++ 使用者直接用头文件 `pyabi.hpp`。它是对 C 接口的 RAII 封装，在使用者一侧编译，不属于 ABI。它**不抛异常**：每个可能失败的操作都会返回一个自带成败标志和错误信息的对象，和 C 接口的状态码一脉相承。

---

## 1. 快速上手（C++）

```cpp
#include <pyabi.hpp>

int main() {
    pyabi::Config config;                     // 全默认：pyabi::init() 等价
    config.home = "../Python";
    config.print_errors = true;
    if (!pyabi::init(config)) {               // 失败时带着错误返回，不抛异常
        fprintf(stderr, "init failed: %s\n", pyabi::Error::last().message().c_str());
        return 1;
    }

    pyabi::exec("import sys; sys.path.append('../PyCom')");

    // 1) 普通调用：每次自动上锁
    auto hook = pyabi::import("pre_lot_start").attr("pre_lot_start");
    if (!hook) { ... }                        // 句柄为空就带着错误，看 hook.error()
    hook.call();

    // 2) 带输出列表的调用：算法把结果 append 到 out 参数里
    auto algo = pyabi::import("my_algo").attr("my_algo");
    auto r = algo.call({1.5, "VDD", pyabi::out()});      // 第 3 个参数是输出列表
    if (!r) log(r.error()->message());
    for (auto item : r.arg(2)) printf("%f\n", item.as_float());

    // 3) 连续调用很多次：开一个 Gil 作用域，里面照常调用，只加一次锁
    {
        pyabi::Gil gil;                                   // 上锁
        for (int i = 0; i < 100000; ++i) algo.call({i, "VDD", pyabi::out()});
    }                                                     // 解锁

    // 4) 读写全局字典
    auto sysinfo = pyabi::import("__main__").attr("SYSINFO");
    int64_t flag = sysinfo.get("FLOW_FLAG").as_int(-1);   // 缺失或类型不符时得到 -1
    sysinfo.set("FLOW_FLAG", 0);

    pyabi::shutdown();                                    // 必须在调用 init 的线程上
}
```

使用者只需要记住四条规则：

1. 所有接口都会自动上锁，在任意线程上直接调用即可。
2. `pyabi::Gil` 是可选的：要连续调用很多次时，用它包住这一段，里面照常调用，只会加一次锁（见 4.4）。作用域里不要等待别的线程。
3. 句柄和结果都按 RAII 自动释放；结果不依赖 Python，可以放进队列交给别的线程处理。
4. 不抛异常：失败的操作返回空句柄、失败的 `Result` / `Status`，用 `ok()`、`code()`、`error()` 判断（见 5.2）；值的类型用 `View::is_str()`、`is_list()` 等判断（见 5.3），不需要直接使用 `PYABI_*` 常量。

---

## 2. 基本约定

| 项 | 约定 |
|---|---|
| 返回值 | 除说明外，函数返回 `int` 状态码，`PYABI_OK`(0) 表示成功；失败详情用 `pyabi_last_error()` 读取 |
| 字符串 | 一律 UTF-8。名称类参数（模块名、属性名、代码）是以 NUL 结尾的 `const char*`；值里的字符串带长度，可以包含 NUL |
| 长度和下标 | 一律 `int64_t` |
| 输入 | 所有输入指针只在本次调用期间借用，调用返回后即可释放 |
| 输出 | `out` 指针在进入函数时会先被置为 `NULL`；只要返回时 `*out` 不为 `NULL`，就必须用对应的释放函数释放 |
| 线程 | 所有调用都在调用方线程上同步执行，库不会把工作转发到其他线程 |
| 内存 | 库分配的对象只能用库提供的函数释放 |
| 异常 | 两套接口都不抛业务异常。C 接口用状态码，C++ 门面把状态码装进返回值（见第 5 节）；C++ 门面唯一可能抛出的是 `std::bad_alloc` |

### 2.1 状态码

| 状态码 | 值 | 含义 |
|---|---:|---|
| `PYABI_OK` | 0 | 成功 |
| `PYABI_ERR_ARG` | 1 | 参数非法：空指针、未知类型、非法 UTF-8、`struct_size` 太小 |
| `PYABI_ERR_STATE` | 2 | 状态不对：未初始化、已关闭、重复初始化 |
| `PYABI_ERR_THREAD` | 3 | 线程不对：在别的线程上使用 GIL 令牌，或不在初始化线程上调用 `pyabi_shutdown` |
| `PYABI_ERR_PYTHON` | 4 | Python 代码抛出了异常 |
| `PYABI_ERR_NOT_FOUND` | 5 | 要找的模块或属性本身不存在（见 4.2） |
| `PYABI_ERR_MEMORY` | 6 | 内存不足 |
| `PYABI_ERR_INTERNAL` | 7 | 库内部错误 |

---

## 3. 值与结果

### 3.1 `pyabi_value`

输入和输出都用同一个结构：

```c
typedef struct pyabi_str {          /* STR、OTHER */
    const char* data;
    int64_t     size;               /* 输入时 < 0 表示以 NUL 结尾 */
} pyabi_str;

typedef struct pyabi_seq {          /* LIST、TUPLE、DICT */
    const struct pyabi_value* items;
    int64_t                   count;
} pyabi_seq;

typedef struct pyabi_value {
    int32_t  type;    /* PYABI_NONE ... PYABI_OTHER */
    uint32_t flags;   /* 输入：PYABI_CAPTURE；输出：PYABI_NUMERIC */
    union {
        int64_t       i;       /* BOOL(0/1)、INT */
        double        f;       /* FLOAT */
        pyabi_str     str;     /* STR、OTHER */
        pyabi_seq     seq;     /* LIST、TUPLE、DICT */
        pyabi_object* object;  /* OBJECT */
    };
} pyabi_value;
```

| `type` | Python 类型 | 使用的字段 | 说明 |
|---|---|---|---|
| `PYABI_NONE` | `None` | — | |
| `PYABI_BOOL` | `bool` | `i` | 0 或 1 |
| `PYABI_INT` | `int` | `i` | 输出时超出 int64 范围的整数记为 `OTHER` |
| `PYABI_FLOAT` | `float` | `f` | |
| `PYABI_STR` | `str` | `str` | 输入时 `size < 0` 表示以 NUL 结尾 |
| `PYABI_LIST` | `list` | `seq` | |
| `PYABI_TUPLE` | `tuple` | `seq` | |
| `PYABI_DICT` | `dict` | `seq` | `items` 按 key0, value0, key1, value1… 排列；`count` 是键值对个数，`items` 长度为 `2*count` |
| `PYABI_OBJECT` | 任意对象 | `object` | 仅输入：直接传入一个已有的对象句柄 |
| `PYABI_OTHER` | 无法转换的对象 | `str` | 仅输出：`str` 是该对象的类型名，例如 `"ndarray"` |

输出转换规则，按顺序匹配：

1. `None`、`bool`、`int`、`float`、`str` 以及它们的子类，按上表转换。
2. `list`、`tuple`、`dict` 及其子类，递归转换。
3. 其他实现了 `__index__` 的对象转为 `INT`，实现了 `__float__` 的转为 `FLOAT`，例如 numpy 标量。
4. 其余对象转为 `OTHER`，`str` 字段是去掉模块前缀的类型名（`numpy.ndarray` → `"ndarray"`）。嵌套超过 64 层的容器也记为 `OTHER`。如果该对象实现了数值协议（即 `PyNumber_Check` 为真，例如多元素的 numpy 数组、`complex`、超出 int64 的整数），`flags` 中会带 `PYABI_NUMERIC`，便于消费方把它当作"无法取值的数"处理（C++ 门面里用 `View::is_numeric()` 判断，见 5.3）。

输出转换永远不会让调用失败：调用成功，结果就一定能拿到。

输入转换则是严格的：未知 `type`、非法 UTF-8、`count` 为负、`items` 为空指针、嵌套超过 64 层、不可哈希的 dict 键，都会返回 `PYABI_ERR_ARG`，并且函数不会被执行。

### 3.2 `PYABI_CAPTURE`：输出参数

在输入参数上设置 `flags = PYABI_CAPTURE`，库会照常用这个值创建 Python 对象传给函数；调用结束后，再把该对象的**最终内容**转换进结果。读取方式是 `pyabi_result_arg(result, 参数下标)`。

典型用法：传一个空列表，函数内部执行 `out.append(x)`，调用后从结果里读出 `[x]`。参数类型为 `PYABI_OBJECT` 时同样可以设置 `CAPTURE`。

### 3.3 `pyabi_result`

```c
const pyabi_value* pyabi_result_value(const pyabi_result* r);
const pyabi_value* pyabi_result_arg(const pyabi_result* r, int64_t index);
void               pyabi_result_free(pyabi_result* r);
```

- `pyabi_result_value`：返回值。没有返回值或调用抛出异常时，为 `NONE`。
- `pyabi_result_arg`：第 `index` 个参数在调用后的内容。只有设置了 `CAPTURE` 的参数才有，其他参数返回 `NULL`。
- `pyabi_result_free`：释放结果。`NULL` 安全。

结果是完全脱离 Python 的只读副本：

- 可以在任意线程读取、转交和释放，不需要 GIL；
- 在 `pyabi_shutdown` 之后仍然有效；
- 结果里所有指针的有效期都到 `pyabi_result_free` 为止。

---

## 4. C 接口参考

```c
#include <pyabi.h>
```

### 4.1 版本、错误、初始化

```c
uint32_t pyabi_version(void);
```
返回库的 ABI 版本，可以在初始化之前调用。v1 为 `0x00010000`，与头文件中的 `PYABI_VERSION` 比较即可。

```c
typedef struct pyabi_error {
    int32_t     code;       /* 状态码 */
    const char* type;       /* Python 异常类型名，例如 "ValueError"；非 Python 错误为 "" */
    const char* message;    /* 错误消息 */
    const char* traceback;  /* Python traceback 全文；可能为 "" */
} pyabi_error;

const pyabi_error* pyabi_last_error(void);
```
返回**当前线程**最近一次接口调用的错误信息，永远不返回 `NULL`。每次接口调用开始时都会清空它，所以调用成功后读到的 `code` 为 0。返回的指针在本线程下一次调用 pyabi 接口之前一直有效。

```c
typedef struct pyabi_config {
    uint32_t           struct_size;  /* 必须为 sizeof(pyabi_config) */
    uint32_t           flags;        /* PYABI_PRINT_ERRORS | PYABI_WRITE_BYTECODE */
    const char*        home;         /* Python home；NULL 表示使用 CPython 默认值 */
    const char*        executable;   /* sys.executable；NULL 表示使用默认值 */
    const char* const* paths;        /* 模块搜索路径；为 NULL 或 0 个时由 home 推导 */
    int64_t            path_count;
} pyabi_config;

int pyabi_init(const pyabi_config* config);
```
初始化解释器，每个进程只能调用一次。`config` 可以为 `NULL`，表示全部使用默认值。

- 初始化使用 isolated 配置：忽略 `PYTHON*` 环境变量。默认不写 `.pyc`。
- 库只设置 `config` 中给出的项（home、executable、搜索路径），不做任何推导；Windows 的 DLL 目录（`os.add_dll_directory`）等部署相关设置由使用者在初始化后用 `pyabi_exec` 完成。
- 初始化失败（例如 home 路径错误）返回 `PYABI_ERR_INTERNAL`，错误消息为 CPython 给出的原因；进程不会被终止，但之后也不能再次初始化。
- 返回时 GIL 已经释放，任何线程都可以直接调用其他接口。调用 `init` 的线程称为**初始化线程**。
- 重复调用，或在 `shutdown` 之后再次调用，返回 `PYABI_ERR_STATE`。

| flag | 作用 |
|---|---|
| `PYABI_PRINT_ERRORS` | Python 抛出异常时，除了写入 `pyabi_last_error`，还把 traceback 打印到 `sys.stderr`，效果等同于 `PyErr_Print` |
| `PYABI_WRITE_BYTECODE` | 允许写 `.pyc` 文件 |

```c
int pyabi_shutdown(void);
```
关闭解释器，必须在初始化线程上调用，且该线程此时不能持有 GIL 令牌，否则返回 `PYABI_ERR_THREAD`。执行过程如下：

1. 拒绝新的调用（返回 `PYABI_ERR_STATE`）；
2. 等待所有正在执行的调用和尚未解锁的 GIL 令牌结束；
3. 释放所有句柄持有的 Python 对象，然后 finalize。

`shutdown` 之后，对象句柄仍然可以安全地 `pyabi_release`（此时只释放内存），结果仍然可以读取。

```c
int pyabi_thread_detach(void);
```
可选。库会为每个调用过它的线程缓存一份 Python 线程状态，以加快后续调用。如果线程是短生命周期的（例如每次任务新建一个线程），在线程退出前调用一次本函数即可释放这份缓存。不调用也不会出错，缓存会在 `shutdown` 时统一回收。

### 4.2 代码与对象

```c
int pyabi_exec(const char* code);
```
在 `__main__` 的命名空间中执行一段代码，相当于 `PyRun_SimpleString`。区别是：抛出 `SystemExit` 时不会退出进程，而是返回 `PYABI_ERR_PYTHON`。

```c
int pyabi_eval(const char* expression, pyabi_result** out);
```
在 `__main__` 的命名空间中对一个表达式求值，结果通过 `pyabi_result_value(*out)` 读取。

```c
int pyabi_import(const char* module, pyabi_object** out);
```
导入模块并返回句柄。支持点分名，例如 `"semight.pyptapi"`。

- 只有**请求的模块本身或其父包**不存在时，才返回 `PYABI_ERR_NOT_FOUND`。
- 模块内部 import 其他模块失败，或模块代码运行时抛出异常，返回 `PYABI_ERR_PYTHON`。

重复导入同一模块会走 `sys.modules`，不会再执行模块代码，但每次仍有查找开销。调用频繁的对象应当先取得句柄并保存，不要在热路径里反复 `import`。

这一区分可以用来实现"找不到 A 就用 B"的回退逻辑，同时不会掩盖 A 内部的错误（C++ 写法见 5.2）。

```c
int pyabi_getattr(pyabi_object* object, const char* name, pyabi_object** out);
```
读取属性并返回句柄，相当于 `getattr(object, name)`。属性不存在时返回 `PYABI_ERR_NOT_FOUND`。

```c
int pyabi_getitem(pyabi_object* object, const pyabi_value* key, pyabi_object** out);
```
相当于 `object[key]`，返回句柄，用于拿到嵌套的 dict 或 list。key 不存在（`KeyError`/`IndexError`）时返回 `PYABI_ERR_NOT_FOUND`。

```c
int pyabi_setitem(pyabi_object* object, const pyabi_value* key, const pyabi_value* value);
```
相当于 `object[key] = value`。

```c
int pyabi_new(const pyabi_value* value, pyabi_object** out);
```
用一个原生值创建 Python 对象并返回句柄。用途：

- 提前创建好参数并重复使用，省去每次转换的开销；
- 让同一个 Python 对象同时出现在多个位置，例如既放进 dict，又 append 进 list。

```c
int pyabi_read(pyabi_object* object, pyabi_result** out);
```
把对象的当前内容转换成原生值，通过 `pyabi_result_value(*out)` 读取。

```c
void pyabi_release(pyabi_object* object);
```
释放句柄。`NULL` 安全，可以在任意线程调用，**不会阻塞**：如果当前线程没有持有 GIL，释放动作会推迟到下一次任意线程进入库时执行。同一个句柄只能释放一次，且释放时不能有其他线程正在使用它。

句柄可以在多个线程之间共享使用。

### 4.3 调用

```c
int pyabi_call(pyabi_object* function,
               const pyabi_value* args, int64_t nargs,
               pyabi_result** out);
```
调用 `function(*args)`。本次调用自己加锁、解锁；如果当前线程已经持有 GIL（在 GIL 作用域内，见 4.4，或者处于 Python 回调中），就直接复用，不再加锁。

- `out` 可以为 `NULL`，表示不需要结果；这时库不做任何返回值或参数的转换，开销最小。
- 函数抛出异常时返回 `PYABI_ERR_PYTHON`。只要函数确实被执行了，`*out` 仍然会被设置：返回值为 `NONE`，`CAPTURE` 参数为异常发生时的内容。
- 参数转换失败时函数不会被执行，`*out` 为 `NULL`。

```c
int pyabi_call_method(pyabi_object* object, const char* method,
                      const pyabi_value* args, int64_t nargs,
                      pyabi_result** out);
```
调用对象的方法：`object.method(*args)`，加锁和结果规则与 `pyabi_call` 相同。可以覆盖大部分容器和锁操作：

| 需要 | 写法 |
|---|---|
| 读 dict 的值（不存在时得到 None） | `call_method(d, "get", [key])` |
| 删除 dict 的键 | `call_method(d, "pop", [key, None])` |
| 清空 dict 或 list | `call_method(d, "clear", [])` |
| list 追加 | `call_method(l, "append", [v])` |
| Python 锁 | `call_method(lock, "acquire", [])` / `call_method(lock, "release", [])` |
| sys.path | 先 `getattr(import("sys"), "path")`，再 `call_method(path, "append", [dir])` |

### 4.4 GIL 作用域（可选）

```c
int pyabi_gil_lock(pyabi_gil** out);
int pyabi_gil_unlock(pyabi_gil* gil);
```
在当前线程上加锁并一直持有，直到对应的 `pyabi_gil_unlock`。返回的令牌只用于解锁。**这是可选的**：不用它，每个接口也会自己加锁。

持有期间：

- 本线程调用的**所有**接口都直接复用这把锁，不再加锁、解锁。连续调用很多次时，每次大约省 55–60 ns（见 `VALIDATION.md`）。
- 其他线程不会在两次调用**之间**执行 Python。但一次调用**内部**一旦执行 Python 代码，CPython 仍会定期切换到其他线程。所以它不能当互斥锁用，需要互斥时请用 Python 业务锁（见 6.3）。

规则：

- 令牌只能在创建它的线程上解锁，否则返回 `PYABI_ERR_THREAD`。
- 可以嵌套：每次 `lock` 都必须对应一次 `unlock`，最外层 `unlock` 时才真正释放。
- **持有期间不要等待可能调用 pyabi 的线程**，比如 join 它、等它的条件变量、拿它可能持有的互斥锁。对方要调 pyabi 就得等你释放 GIL，你又在等它，结果双方都卡住。作用域结束后再等待就没有问题，因为每次普通调用一返回 GIL 就已释放。
- Python 代码自身的阻塞操作（`time.sleep`、I/O、`threading.Lock.acquire`、ctypes 调用 C 函数）会临时释放 GIL，所以在 Python 里等待是安全的；危险的只是持有令牌时在 C/C++ 里等待。
- `pyabi_shutdown` 会等待所有令牌解锁；持有令牌时调用 `pyabi_thread_detach` 返回 `PYABI_ERR_THREAD`。

```c
pyabi_gil* gil;
pyabi_gil_lock(&gil);
for (int i = 0; i < 100000; ++i)
    pyabi_call(fn, args, 2, NULL);     /* 复用上面的锁 */
pyabi_gil_unlock(gil);
```

什么时候值得用：

| 场景 | 用不用 |
|---|---|
| 单次调用，或几次互不相关的调用 | 不用 |
| 热路径上连续很多次调用（循环、每个算法都要走的固定序列） | 用 |
| 几次不执行 Python 代码的容器操作（如多次 `setitem`、先 `get` 再 `setitem`），希望别的线程看到的是一次完成的结果 | 用；但更稳妥的做法是用 Python 业务锁 |
| 作用域里要等待别的线程 | 不能用 |

### 4.5 全部接口一览

| 分组 | 函数 |
|---|---|
| 版本、错误 | `pyabi_version`、`pyabi_last_error` |
| 生命周期 | `pyabi_init`、`pyabi_shutdown`、`pyabi_thread_detach` |
| 代码 | `pyabi_exec`、`pyabi_eval` |
| 对象 | `pyabi_import`、`pyabi_getattr`、`pyabi_getitem`、`pyabi_setitem`、`pyabi_new`、`pyabi_read`、`pyabi_release` |
| 调用 | `pyabi_call`、`pyabi_call_method` |
| GIL 作用域 | `pyabi_gil_lock`、`pyabi_gil_unlock` |
| 结果 | `pyabi_result_value`、`pyabi_result_arg`、`pyabi_result_free` |

共 21 个函数。

---

## 5. C++ 封装（`pyabi.hpp`）

只有头文件，需要 C++17。**门面不抛异常**：C 接口返回非 `PYABI_OK` 时，门面把错误装进返回值一起交回来。每个可能失败的操作返回的对象都能回答三个问题：`ok()`（成功了吗）、`code()`（状态码）、`error()`（错误详情，成功时为 `nullptr`）。唯一可能抛出的是 `std::bad_alloc`，和 `std::string`、`std::vector` 一样。

```cpp
namespace pyabi {

struct Config {
    std::string home;                // 空：用 CPython 默认值
    std::string executable;          // 空：用 CPython 默认值
    std::vector<std::string> paths;  // 空：由 home 推导
    bool print_errors = false;
    bool write_bytecode = false;
};
Status init(const Config& config = {});   // 失败时 status.error() 有原因
Status shutdown();
Status thread_detach();

Status exec(const char* code);            // 失败时 code() 是状态码
inline Status exec(const std::string& code);
Result eval(const char* expression);
Object import(const char* module);        // 失败时为空句柄，带错误
Object make(const Value& value);          // pyabi_new：用原生值创建 Python 对象

class Error {                              // 纯值类型，不是异常
public:
    int code() const;
    const std::string& type() const;       // Python 异常类型，原生错误为 ""
    const std::string& message() const;
    const std::string& traceback() const;
    bool is_python() const;                // PYABI_ERR_PYTHON：Python 代码抛出了异常
    bool is_not_found() const;             // PYABI_ERR_NOT_FOUND：模块、属性、键或方法不存在
    static Error last();                   // 本线程最近一次错误（pyabi_last_error）
};

class Status {                             // 没有返回值的操作的结果
public:
    bool ok() const;                       // 默认构造为成功
    explicit operator bool() const;
    int code() const;                      // 成功为 PYABI_OK
    const Error* error() const;            // 成功为 nullptr
};

class Value {                              // 原生值；用于传参（不会失败，保持不变）
public:
    Value();                                      // None
    Value(bool);
    Value(int) / Value(int64_t) / 其他整型;        // INT
    Value(double) / Value(float);                 // FLOAT
    Value(const char*) / Value(std::string) / Value(std::string_view);
    Value(const Object&);                         // 传入已有对象
    static Value list(std::vector<Value> = {});
    static Value tuple(std::vector<Value> = {});
    static Value dict(std::vector<std::pair<Value, Value>> = {});
    Value& capture();                             // 设置 CAPTURE
    const pyabi_value& native() const;            // 直接访问底层描述符
};
Value out();                                      // 等价于 Value::list().capture()

class View {                                      // 结果中的只读值，生命周期依附 Result
public:
    int  type() const;                            // PYABI_* 之一（底层值，一般用下面的 is_*() 判断）
    uint32_t flags() const;                       // 输出标志，例如 PYABI_NUMERIC
    bool valid() const;                           // 默认视图、越界位置为 false，用来区分"没有值"和真正的 None
    bool is_none() const;                         // 类型判断，与 type() 一一对应（见 5.3）
    bool is_bool() const;                         // BOOL 不算 INT
    bool is_int() const;
    bool is_float() const;
    bool is_str() const;
    bool is_list() const;
    bool is_tuple() const;
    bool is_dict() const;
    bool is_other() const;
    bool is_numeric() const;                      // 相当于 PyNumber_Check：BOOL / INT / FLOAT，或带 PYABI_NUMERIC 的 OTHER
    bool             as_bool(bool fallback = false) const;            // BOOL / INT
    int64_t          as_int(int64_t fallback = 0) const;              // BOOL / INT
    double           as_float(double fallback = 0.0) const;           // BOOL / INT / FLOAT
    std::string_view as_str(std::string_view fallback = {}) const;    // STR / OTHER
    std::string      str(std::string_view fallback = {}) const;
    size_t size() const;                          // LIST / TUPLE 元素数，DICT 键值对数，其他类型 0
    View   operator[](size_t i) const;            // LIST / TUPLE；越界或其他类型得到 NONE 视图
    std::pair<View, View> item(size_t i) const;   // DICT 的第 i 组；其他情况是 NONE 视图
    std::optional<View> find(std::string_view key) const;   // DICT 中 key 为 str 的项
    std::optional<Value> copy() const;            // 深拷贝成可以再传回 Python 的 Value；含 OTHER 时 nullopt
    /* 支持范围 for：遍历 LIST / TUPLE 的元素，其他类型是空范围 */
};

class Result {                                    // 只能移动；可以交给任意线程
public:
    bool ok() const;                              // 函数执行且未抛 Python 异常
    explicit operator bool() const;
    int  code() const;                            // 失败时的状态码，成功为 0
    const Error* error() const;                   // 失败时的错误，成功为 nullptr
    View value() const&;                          // 返回值（临时对象上不可调用）
    View arg(size_t index) const&;                // CAPTURE 参数在调用后的内容
    bool        is_none() const;                  // 以下五个是 value() 的简写，可在临时对象上
    bool        as_bool(bool fallback = false) const;      // 直接使用；失败或类型不符时
    int64_t     as_int(int64_t fallback = 0) const;        // 给出 fallback
    double      as_float(double fallback = 0.0) const;
    std::string str(std::string_view fallback = {}) const;
};

class Gil {                                       // 可选的 GIL 作用域（见 4.4）：构造时上锁，析构时解锁
public:                                           // 期间本线程的所有调用复用这把锁；不可复制、不可移动
    Gil();                                        // 上锁失败时 ok() 为 false，析构不解锁，作用域里的调用照常各自加锁
    ~Gil();
    bool ok() const; int code() const; const Error* error() const;
};

class Object {                                    // 只能移动；析构时自动 release
public:
    Object attr(const char* name) const;          // 失败返回空句柄；属性缺失是 PYABI_ERR_NOT_FOUND
    Object item(const Value& key) const;
    Status set(const Value& key, const Value& value) const;
    Result get(const Value& key) const;           // dict.get(key)，缺失得到 None
    Result read() const;                          // 当前内容快照

    Result call(std::initializer_list<Value> args = {}) const;              // 在 Gil 作用域内自动复用那把锁
    Result call(const std::vector<Value>& args) const;
    Result call_discard(std::initializer_list<Value> args = {}) const;      // 不转换结果，最快
    Result call_discard(const std::vector<Value>& args) const;
    Result method(const char* name, std::initializer_list<Value> args = {}) const;
    Result method(const char* name, const std::vector<Value>& args) const;

    bool ok() const;                              // 是否持有对象
    explicit operator bool() const;
    int  code() const;                            // 失败时的状态码，成功为 0
    const Error* error() const;                   // 失败时的错误，默认为 nullptr
    pyabi_object* handle() const;                 // 底层句柄（借用）
    pyabi_object* release();                      // 交出所有权
};

class PyLock {                                    // RAII：持有一个 Python threading.Lock
public:
    explicit PyLock(const Object& lock);           // acquire()，等待期间不占 GIL
    ~PyLock();                                     // release()，只在 acquire 成功时执行
    bool ok() const; int code() const; const Error* error() const;
};

}
```

### 5.1 判断调用是否成功

`call` / `method` / `eval` / `read` / `get` 返回 `Result`。Python 抛出异常时结果里仍然有返回值快照和 `CAPTURE` 参数的内容，只是 `ok()` 为 false：

```cpp
auto r = fn.call({1, 2});
if (!r) log(r.error()->message());                 // 忽略错误继续
int64_t v = r.as_int(-1);                          // 失败或类型不符得到 -1

auto carried = info.get("FLOW_FLAG");              // 缺失时是 None
if (!carried) log(carried.error()->message());
```

`Result::value()` 和 `Result::arg()` 返回的视图只在 `Result` 存活期间有效，因此在临时对象上调用它们被设计为**编译错误**：

```cpp
auto r = fn.call({1, 2});
auto value = r.value();          // 正确：先给 Result 命名
int64_t v = r.value().as_int();

fn.call({1, 2}).value();         // 编译错误：视图会悬空
int64_t w = fn.call({1, 2}).as_int();   // 正确：标量简写可以直接用在临时对象上
```

`Result` 的简写 `as_bool()` / `as_int()` / `as_float()` / `str()` / `is_none()` 内部先看 `ok()`，所以 `d.get("K").as_int(-1)` 在调用失败或类型不符时给出 `-1`，不会抛异常。

### 5.2 错误怎么传

| 情况 | 结果 |
|---|---|
| `init` / `shutdown` / `exec` / `set` | 返回 `Status` |
| `import` / `attr` / `item` / `make` | 返回 `Object`，失败时为空句柄 |
| `call` / `method` / `eval` / `read` / `get` | 返回 `Result` |
| `View` 取值：类型不符 / 越界 / 非容器 | 给出 `fallback` / NONE 视图 / 0 |
| `View::copy()`：树里有 `OTHER` | 返回 `nullopt` |
| `Gil` / `PyLock` 构造失败 | `ok()` 为 false，析构不做任何事 |

三条要点：

- **连续的查找调用**：空句柄会把错误继续往下传，不再调用库。所以 `import("m").attr("x").call()` 在 `import` 失败时，`call` 的结果仍然是 `import` 的错误，链尾检查一次即可。
- **默认构造、移动后或已 `release()` 的空对象**：没有错误（`error()` 为 `nullptr`），在它上面调用接口会得到 `PYABI_ERR_ARG`。
- **读错误的时间**：`error()` 是已经复制下来的值，随时可读。`Error::last()` 读的是线程上的记录，会被本线程的下一次 pyabi 调用清空，所以它只在"刚调用完、还没调别的东西"时有用；用返回值里的 `error()` 更稳妥。

按错误种类分支时用 `Error` 的判断函数，不必和 `PYABI_ERR_*` 比较：

```cpp
auto algo = pyabi::import("site_algo");
if (!algo && algo.error()->is_not_found())         // 模块本身不存在才回退，模块内部出错照常报告
    algo = pyabi::import("default_algo");

auto r = fn.call(args);
if (const pyabi::Error* e = r.error(); e && !e->is_python())
    log(e->message());                             // Python 异常已由 print_errors 打印，这里只记其他失败
```

`is_python()` 对应 `PYABI_ERR_PYTHON`，`is_not_found()` 对应 `PYABI_ERR_NOT_FOUND`；其余状态码都表示用法或环境问题，记录 `code()` 和 `message()` 即可。

需要异常风格的调用方可以自己包一层，库不提供第二套接口：

```cpp
auto must = [](pyabi::Result result) {
    if (!result) throw MyError(result.error()->code(), result.error()->message());
    return result;
};
```

### 5.3 判断值的类型

`View` 为每种结果类型提供一个判断函数，C++ 代码不需要和 `PYABI_*` 常量比较：

| 判断函数 | 为真时的类型 | 对应的取值函数 |
|---|---|---|
| `is_none()` | `NONE` | — |
| `is_bool()` | `BOOL` | `as_bool()` |
| `is_int()` | `INT` | `as_int()` |
| `is_float()` | `FLOAT` | `as_float()` |
| `is_str()` | `STR` | `as_str()` / `str()` |
| `is_list()` / `is_tuple()` | `LIST` / `TUPLE` | `size()` / `operator[]` / 范围 for |
| `is_dict()` | `DICT` | `size()` / `item()` / `find()` |
| `is_other()` | `OTHER` | `as_str()` 得到类型名 |
| `is_numeric()` | `BOOL` / `INT` / `FLOAT`，或带 `PYABI_NUMERIC` 的 `OTHER` | 只有前三种能用 `as_float()` 取值 |
| `valid()` | 视图指向一个值 | 默认构造的视图、越界或非容器上取到的视图为 false |

要点：

- 判断严格对应 `type()`：`BOOL` 不算 `INT`。取值函数更宽松（`as_bool()` / `as_int()` 读 `BOOL` 和 `INT`，`as_float()` 再加上 `FLOAT`），需要同时接受时写 `is_int() || is_bool()`。
- `is_numeric()` 与 `PyNumber_Check` 一致。多元素 ndarray、`complex`、超出 int64 的整数是数，但没有原生值，所以 `is_numeric()` 为真、`as_float()` 仍给出 `fallback`。
- 越界或在非容器上取到的视图读起来和 `None` 一样；要区分"没有这个元素"和"元素就是 None"时用 `valid()`。

```cpp
const auto snapshot = lot_info.read();
const auto info = snapshot.value();
if (snapshot && info.is_dict()) {
    for (size_t i = 0; i < info.size(); ++i) {
        const auto [key, value] = info.item(i);
        if (!key.is_str()) continue;
        if (value.is_int() || value.is_bool()) ints[key.str()] = value.as_int();
        else if (value.is_str()) texts[key.str()] = value.str();
    }
}
```

---

## 6. 常见用法

### 6.1 带输出列表的函数

Python：

```python
def measure(vdd: float, pin: str, r1: list, r2: list):
    r1.append(1.0); r2.append([2.0, 3.0])
```

C++：

```cpp
auto fn = pyabi::import("measure").attr("measure");
auto r  = fn.call({1.2, "P1", pyabi::out(), pyabi::out()});
double a = r.arg(2)[0].as_float();      // 1.0
auto   b = r.arg(3)[0];                 // [2.0, 3.0]
```

结果是独立副本：同一个函数下一次调用时，不会影响已经拿到的结果。

### 6.2 在同一线程上依次调用多个函数

所有调用都在调用方线程上同步执行，所以"设置上下文 → 调用 → 清除上下文"这类依赖线程局部存储的组合，直接按顺序写就一定在同一个 OS 线程上完成。如果这是每次都要走的热路径，再用一个 `Gil` 作用域包起来，三次调用只加一次锁：

```cpp
{
    pyabi::Gil gil;                                  // 可选：只为少加几次锁
    auto bound = bind.call(context);
    pyabi::Result r;
    if (bound) r = algo.call(args);
    clear.call_discard();
}
// 作用域结束后再处理 r，尤其是要等待其他线程的处理
```

注意：`Gil` 作用域**不等于**独占解释器。被调用的 Python 代码执行时，CPython 仍会按 `sys.setswitchinterval` 切换线程，其他线程也能正常调用 pyabi。它只保证两次调用之间不会插进别的线程、不需要反复加锁，不提供互斥语义；需要互斥请用 Python 业务锁（见 6.3）。

### 6.3 在 Python 锁的保护下读改写

```cpp
auto main_ = pyabi::import("__main__");
auto info  = main_.attr("SYSINFO");
auto lock  = main_.attr("SYSINFO_LOCK");
{
    pyabi::PyLock guard(lock);
    int64_t flag = info.get("FLOW_FLAG").as_int(-1);   // 缺失或类型不符得到 -1
    if (flag == 2 || flag == 3) info.set("FLOW_FLAG", 0);
}
```

逻辑比较复杂时，也可以用 `pyabi::exec` 定义一个 Python 辅助函数，再调用它。

### 6.4 让同一个对象出现在两个地方

```cpp
auto row = pyabi::make(pyabi::Value::list({"P", "F", "P"}));   // 失败时为空句柄
results.set("CURR_DIE", row);                         // 放进 dict
results.item("CURR_WAFER").method("append", {row});   // 同时 append 进 list
```

### 6.5 异步处理结果

```cpp
queue.push(fn.call(args));        // Result 只能移动，可以放进队列
// 另一个线程：
auto r = queue.pop();
use(r.arg(2));                     // 读取和释放都不需要 GIL
```

### 6.6 管理 sys.path 和模块

这些属于使用者的策略，库不做任何特殊处理，直接用代码或调用即可：

```cpp
auto path = pyabi::import("sys").attr("path");
path.method("append", {dir});
path.method("remove", {dir});
pyabi::import("sys").attr("modules").method("pop", {"my_algo", pyabi::Value()});
pyabi::exec("import gc; gc.collect()");
```

### 6.7 在消费方管理生命周期

库不规定"资源域"，句柄就是对象引用。需要按 lot、会话等单位成批管理时，在消费方写一个作用域类即可：

```cpp
struct LotScope {                                  // 消费方自己的类，不进库
    LotScope() : main(pyabi::import("__main__")),
                 sysinfo(main.attr("SYSINFO")),
                 sysinfo_lock(main.attr("SYSINFO_LOCK")) {}
    ~LotScope() {                                   // 在所有使用者线程停止之后
        sysinfo.method("clear");                    // 原地清理，保持对象身份
        // 删除自己加的 sys.path 项、pop 自己导入的模块、gc.collect()
    }
    pyabi::Object main, sysinfo, sysinfo_lock;
};
```

要点：

- `pyabi::Object` 析构时自动释放，析构函数里不需要手动处理引用计数；
- 清理全局状态用原地 `clear()`，不要重新赋值，否则其他模块里缓存的引用会失效；
- `sys.path` 和 `sys.modules` 只删除自己添加或导入的项；
- 作用域类的析构必须发生在所有可能使用这些句柄的线程结束之后。

### 6.8 从后台线程调用

在任何线程上都可以直接调用。对于短生命周期的线程，退出前调用一次 `pyabi::thread_detach()`（在 `Gil` 作用域内调用会返回 `PYABI_ERR_THREAD`，所以要放在作用域之外）。`pyabi::shutdown()` 会等待这些线程上正在执行的调用结束。

### 6.9 从 Python 回调进入

Python 代码经 ctypes 等方式调用到 C/C++，后者再调用 pyabi，这种重入是支持的，包括以下情况：

- 外层是 pyabi 调用，内层 ctypes 已经释放了 GIL；
- 回调发生在 Python 自己创建的线程上；
- 回调期间外层还持有 GIL 令牌。

库总是以"当前线程此刻是否真的持有 GIL"为准，必要时自动重新获取。

---

## 7. 注意事项

- 每个进程只能初始化一次；不支持 `shutdown` 之后再次初始化。
- `shutdown` 只等待通过 pyabi 发起的调用。Python 代码自己创建的线程需要由使用者先停止。
- 不要在 GIL 作用域内等待其他线程（见 4.4）。GIL 作用域也不是互斥锁（见 6.2）。
- 同一个句柄只能释放一次；释放时不能有其他线程正在使用它。
- `PYABI_PRINT_ERRORS` 只打印 `PYABI_ERR_PYTHON` 类错误；`PYABI_ERR_NOT_FOUND`（模块、属性、键不存在）属于正常的查找结果，不打印。
- 初始化不会替使用者添加 Windows DLL 搜索目录或推导搜索路径，这些部署相关的设置通过 `Config.paths` 和 `pyabi::exec` 自行完成。
- v1 只支持带 GIL 的 CPython 3.13（Windows x64 / Linux x86_64）。库更换 CPython 次版本后需要重新编译，使用者不需要。
