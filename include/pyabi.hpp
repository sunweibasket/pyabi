/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: pyabi.hpp
 * Description: Header-only C++17 facade over the pyabi C ABI. Compiled on the consumer side; it is
 *              not part of the binary interface. The facade never throws pyabi errors: every
 *              fallible operation returns an object that carries its own success flag and error.
 *
 ** ############################################################################################# */
#ifndef PYABI_HPP
#define PYABI_HPP

#include "pyabi.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace pyabi {

class Object;
class Gil;
class Result;
class Status;

/* ---------------------------------------------------------------------------------------------
 * Error: a plain value describing one failure
 * ------------------------------------------------------------------------------------------- */

class Error {
public:
    Error() = default;
    Error(int code, std::string type, std::string message, std::string traceback)
        : code_(code), type_(std::move(type)), message_(std::move(message)), traceback_(std::move(traceback)) {}

    int code() const noexcept { return code_; }
    const std::string& type() const noexcept { return type_; }  /* Python exception type, "" for native errors */
    const std::string& message() const noexcept { return message_; }
    const std::string& traceback() const noexcept { return traceback_; }

    /* Python code raised (PYABI_ERR_PYTHON); with Config::print_errors the traceback was already
       printed. */
    bool is_python() const noexcept { return code_ == PYABI_ERR_PYTHON; }
    /* The requested module, attribute, key or method does not exist (PYABI_ERR_NOT_FOUND). */
    bool is_not_found() const noexcept { return code_ == PYABI_ERR_NOT_FOUND; }

    /* A copy of the calling thread's most recent failure (pyabi_last_error). */
    static Error last() {
        const pyabi_error* error = pyabi_last_error();
        return Error(error->code, error->type, error->message, error->traceback);
    }

private:
    int code_ = PYABI_OK;
    std::string type_;
    std::string message_;
    std::string traceback_;
};

namespace detail {
using ErrorPtr = std::shared_ptr<const Error>;

/* Must run right after the failing C call: the next pyabi call on this thread clears the record. */
inline ErrorPtr last_error() { return std::make_shared<const Error>(Error::last()); }

/* Used only when even the error record cannot be copied (out of memory). */
inline ErrorPtr fallback_error(int code) {
    static const Error fixed(code, std::string(), "pyabi operation failed", std::string());
    return std::make_shared<const Error>(fixed);
}

/* Adopts the outcome of a C call without throwing. */
inline ErrorPtr record(int code) noexcept {
    if (code == PYABI_OK) return nullptr;
    try {
        return std::make_shared<const Error>(Error::last());
    }
    catch (...) {
        return fallback_error(code);
    }
}

struct Access;
}  // namespace detail

/* ---------------------------------------------------------------------------------------------
 * Status: outcome of an operation that produces no value
 * ------------------------------------------------------------------------------------------- */

class Status {
public:
    Status() noexcept = default;  /* success */

    bool ok() const noexcept { return !error_; }
    explicit operator bool() const noexcept { return ok(); }
    int code() const noexcept { return error_ ? error_->code() : PYABI_OK; }
    const Error* error() const noexcept { return error_.get(); }  /* nullptr on success */

private:
    friend struct detail::Access;
    detail::ErrorPtr error_;
};

/* ---------------------------------------------------------------------------------------------
 * Value: an owned native value used for arguments
 * ------------------------------------------------------------------------------------------- */

class Value {
public:
    Value() noexcept { v_.type = PYABI_NONE; }
    Value(std::nullptr_t) noexcept : Value() {}
    Value(bool value) noexcept {
        v_.type = PYABI_BOOL;
        v_.i = value ? 1 : 0;
    }
    template <class T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int> = 0>
    Value(T value) noexcept {
        v_.type = PYABI_INT;
        v_.i = static_cast<int64_t>(value);
    }
    template <class T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    Value(T value) noexcept {
        v_.type = PYABI_FLOAT;
        v_.f = static_cast<double>(value);
    }
    Value(const char* text) : text_(text ? text : "") {
        v_.type = PYABI_STR;
        relink();
    }
    Value(char* text) : Value(static_cast<const char*>(text)) {}
    Value(std::string text) : text_(std::move(text)) {
        v_.type = PYABI_STR;
        relink();
    }
    Value(std::string_view text) : text_(text) {
        v_.type = PYABI_STR;
        relink();
    }
    Value(const Object& object) noexcept;
    template <class T>
    Value(T*) = delete;  /* pointers would silently become bool */

    static Value list(std::vector<Value> items = {}) { return sequence(PYABI_LIST, std::move(items)); }
    static Value tuple(std::vector<Value> items = {}) { return sequence(PYABI_TUPLE, std::move(items)); }
    static Value dict(std::vector<std::pair<Value, Value>> pairs = {}) {
        std::vector<Value> items;
        items.reserve(pairs.size() * 2);
        for (auto& pair : pairs) {
            items.push_back(std::move(pair.first));
            items.push_back(std::move(pair.second));
        }
        return sequence(PYABI_DICT, std::move(items));
    }

    /* Marks the value as an output argument: its content after the call is returned in the
       result (see Result::arg). */
    Value& capture() & noexcept {
        v_.flags |= PYABI_CAPTURE;
        return *this;
    }
    Value&& capture() && noexcept {
        v_.flags |= PYABI_CAPTURE;
        return std::move(*this);
    }

    const pyabi_value& native() const noexcept { return v_; }

    Value(const Value& other) : v_(other.v_), text_(other.text_), items_(other.items_) { link(); }
    Value(Value&& other) noexcept
        : v_(other.v_), text_(std::move(other.text_)), items_(std::move(other.items_)), views_(std::move(other.views_)) {
        relink();
    }
    Value& operator=(const Value& other) {
        if (this != &other) {
            v_ = other.v_;
            text_ = other.text_;
            items_ = other.items_;
            link();
        }
        return *this;
    }
    Value& operator=(Value&& other) noexcept {
        if (this != &other) {
            v_ = other.v_;
            text_ = std::move(other.text_);
            items_ = std::move(other.items_);
            views_ = std::move(other.views_);
            relink();
        }
        return *this;
    }

private:
    static Value sequence(int32_t type, std::vector<Value> items) {
        Value value;
        value.v_.type = type;
        value.items_ = std::move(items);
        value.link();
        return value;
    }
    bool is_sequence() const noexcept {
        return v_.type == PYABI_LIST || v_.type == PYABI_TUPLE || v_.type == PYABI_DICT;
    }
    /* Rebuilds the descriptor array after the children changed. */
    void link() {
        if (is_sequence()) {
            views_.clear();
            views_.reserve(items_.size());
            for (const auto& item : items_) views_.push_back(item.v_);
        }
        relink();
    }
    /* Repoints the descriptor at storage that may have moved (strings, the descriptor array). */
    void relink() noexcept {
        if (v_.type == PYABI_STR) {
            v_.str.data = text_.data();
            v_.str.size = static_cast<int64_t>(text_.size());
        }
        else if (is_sequence()) {
            v_.seq.items = views_.empty() ? nullptr : views_.data();
            v_.seq.count = static_cast<int64_t>(v_.type == PYABI_DICT ? views_.size() / 2 : views_.size());
        }
    }

    pyabi_value v_{};
    std::string text_;
    std::vector<Value> items_;
    std::vector<pyabi_value> views_;
};

/* An empty list marked as an output argument. */
inline Value out() { return Value::list().capture(); }

/* ---------------------------------------------------------------------------------------------
 * View: a read-only value inside a Result. Accessors never fail: a value of another type yields
 * the fallback, and an invalid position yields a NONE view.
 * ------------------------------------------------------------------------------------------- */

class View {
public:
    View() noexcept = default;
    explicit View(const pyabi_value* value) noexcept : v_(value) {}

    int type() const noexcept { return v_ ? v_->type : PYABI_NONE; }
    uint32_t flags() const noexcept { return v_ ? v_->flags : 0u; }
    const pyabi_value* native() const noexcept { return v_; }

    /* False for a default view and for the NONE view of an invalid position, which tells them
       apart from a real None. */
    bool valid() const noexcept { return v_ != nullptr; }

    /* One test per result type. BOOL is not INT: as_int() reads both, so test is_int() || is_bool(). */
    bool is_none() const noexcept { return type() == PYABI_NONE; }
    bool is_bool() const noexcept { return type() == PYABI_BOOL; }
    bool is_int() const noexcept { return type() == PYABI_INT; }
    bool is_float() const noexcept { return type() == PYABI_FLOAT; }
    bool is_str() const noexcept { return type() == PYABI_STR; }
    bool is_list() const noexcept { return type() == PYABI_LIST; }
    bool is_tuple() const noexcept { return type() == PYABI_TUPLE; }
    bool is_dict() const noexcept { return type() == PYABI_DICT; }
    bool is_other() const noexcept { return type() == PYABI_OTHER; }
    /* Like PyNumber_Check: BOOL / INT / FLOAT, or an OTHER marked PYABI_NUMERIC (multi-element
       ndarray, complex, int beyond int64, ...) that has no native value. */
    bool is_numeric() const noexcept {
        return is_bool() || is_int() || is_float() || (is_other() && (flags() & PYABI_NUMERIC) != 0);
    }

    /* BOOL / INT */
    bool as_bool(bool fallback = false) const noexcept {
        return is_bool() || is_int() ? v_->i != 0 : fallback;
    }
    /* BOOL / INT */
    int64_t as_int(int64_t fallback = 0) const noexcept {
        return is_bool() || is_int() ? v_->i : fallback;
    }
    /* BOOL / INT / FLOAT */
    double as_float(double fallback = 0.0) const noexcept {
        if (is_float()) return v_->f;
        if (is_bool() || is_int()) return static_cast<double>(v_->i);
        return fallback;
    }
    /* STR / OTHER (the type name) */
    std::string_view as_str(std::string_view fallback = {}) const noexcept {
        if (is_str() || is_other()) {
            return std::string_view(v_->str.data, static_cast<size_t>(v_->str.size));
        }
        return fallback;
    }
    std::string str(std::string_view fallback = {}) const { return std::string(as_str(fallback)); }

    /* Number of items (LIST/TUPLE) or key/value pairs (DICT); 0 for any other type. */
    size_t size() const noexcept { return is_container() ? static_cast<size_t>(v_->seq.count) : 0; }
    /* LIST/TUPLE item; a NONE view for any other type or an index out of range. */
    View operator[](size_t index) const noexcept {
        if (!is_sequence() || index >= size()) return View();
        return View(&v_->seq.items[index]);
    }
    /* DICT: the index-th key and value; NONE views for any other type or an index out of range. */
    std::pair<View, View> item(size_t index) const noexcept {
        if (!is_dict() || index >= size()) return {View(), View()};
        return {View(&v_->seq.items[index * 2]), View(&v_->seq.items[index * 2 + 1])};
    }
    /* DICT: the value stored under a str key; nullopt when missing or not a dict. */
    std::optional<View> find(std::string_view key) const noexcept {
        if (!is_dict()) return std::nullopt;
        for (int64_t index = 0; index < v_->seq.count; ++index) {
            const pyabi_value& candidate = v_->seq.items[index * 2];
            if (candidate.type == PYABI_STR &&
                std::string_view(candidate.str.data, static_cast<size_t>(candidate.str.size)) == key) {
                return View(&v_->seq.items[index * 2 + 1]);
            }
        }
        return std::nullopt;
    }

    /* Deep copy into an owned Value that can be passed back to Python; nullopt when the tree
       contains a value that has no native form (OTHER). */
    std::optional<Value> copy() const {
        switch (type()) {
        case PYABI_NONE: return Value();
        case PYABI_BOOL: return Value(v_->i != 0);
        case PYABI_INT: return Value(v_->i);
        case PYABI_FLOAT: return Value(v_->f);
        case PYABI_STR: return Value(std::string(as_str()));
        case PYABI_LIST:
        case PYABI_TUPLE: {
            std::vector<Value> items;
            items.reserve(size());
            for (size_t index = 0; index < size(); ++index) {
                auto item = (*this)[index].copy();
                if (!item) return std::nullopt;
                items.push_back(std::move(*item));
            }
            return is_list() ? Value::list(std::move(items)) : Value::tuple(std::move(items));
        }
        case PYABI_DICT: {
            std::vector<std::pair<Value, Value>> pairs;
            pairs.reserve(size());
            for (size_t index = 0; index < size(); ++index) {
                const auto entry = item(index);
                auto key = entry.first.copy();
                auto value = entry.second.copy();
                if (!key || !value) return std::nullopt;
                pairs.emplace_back(std::move(*key), std::move(*value));
            }
            return Value::dict(std::move(pairs));
        }
        default: return std::nullopt;
        }
    }

    /* Iteration over LIST/TUPLE items; an empty range for any other type. */
    class iterator {
    public:
        iterator(const pyabi_value* at) noexcept : at_(at) {}
        View operator*() const noexcept { return View(at_); }
        iterator& operator++() noexcept {
            ++at_;
            return *this;
        }
        bool operator!=(const iterator& other) const noexcept { return at_ != other.at_; }

    private:
        const pyabi_value* at_;
    };
    iterator begin() const noexcept { return iterator(is_sequence() ? v_->seq.items : nullptr); }
    iterator end() const noexcept { return iterator(is_sequence() ? v_->seq.items + v_->seq.count : nullptr); }

private:
    bool is_sequence() const noexcept { return is_list() || is_tuple(); }
    bool is_container() const noexcept { return is_sequence() || is_dict(); }

    const pyabi_value* v_ = nullptr;
};

/* ---------------------------------------------------------------------------------------------
 * Result: owns a pyabi_result; movable to any thread, no GIL needed
 * ------------------------------------------------------------------------------------------- */

class Result {
public:
    Result() noexcept = default;
    /* Adopts the outcome of a C call; construct it right after that call. Never throws. */
    Result(pyabi_result* handle, int status) noexcept : r_(handle), error_(detail::record(status)) {}
    ~Result() { pyabi_result_free(r_); }
    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;
    Result(Result&& other) noexcept : r_(std::exchange(other.r_, nullptr)), error_(std::move(other.error_)) {}
    Result& operator=(Result&& other) noexcept {
        if (this != &other) {
            pyabi_result_free(r_);
            r_ = std::exchange(other.r_, nullptr);
            error_ = std::move(other.error_);
        }
        return *this;
    }

    /* True when the call ran and did not raise. */
    bool ok() const noexcept { return !error_; }
    explicit operator bool() const noexcept { return ok(); }
    int code() const noexcept { return error_ ? error_->code() : PYABI_OK; }
    const Error* error() const noexcept { return error_.get(); }  /* nullptr on success */

    /* Views stay valid while this Result lives. Calling these on a temporary Result does not
       compile, because the views would dangle; name the Result or use the shorthands below.
       When Python raised, value() is NONE and arg() still holds the captured content. */
    View value() const& noexcept { return View(r_ ? pyabi_result_value(r_) : nullptr); }
    View arg(size_t index) const& noexcept {
        return View(r_ ? pyabi_result_arg(r_, static_cast<int64_t>(index)) : nullptr);
    }
    View value() const&& = delete;
    View arg(size_t) const&& = delete;

    /* Shorthands for the return value: the fallback when the call failed or the value has
       another type; is_none() is false when the call failed. */
    bool is_none() const noexcept { return ok() && value().is_none(); }
    bool as_bool(bool fallback = false) const noexcept { return ok() ? value().as_bool(fallback) : fallback; }
    int64_t as_int(int64_t fallback = 0) const noexcept { return ok() ? value().as_int(fallback) : fallback; }
    double as_float(double fallback = 0.0) const noexcept { return ok() ? value().as_float(fallback) : fallback; }
    std::string str(std::string_view fallback = {}) const { return ok() ? value().str(fallback) : std::string(fallback); }

private:
    friend struct detail::Access;

    pyabi_result* r_ = nullptr;
    detail::ErrorPtr error_;
};

/* ---------------------------------------------------------------------------------------------
 * Gil: holds the GIL for a scope so that a sequence of calls on this thread locks only once
 * ------------------------------------------------------------------------------------------- */

class Gil {
public:
    /* Every pyabi call made on this thread while the Gil lives reuses the lock, and no other thread
       runs Python between two of those calls (it still can while Python code inside a call runs).
       Optional: each call locks by itself without it. Never wait for another thread that may call
       pyabi while a Gil lives. When locking fails ok() is false, the destructor does nothing and
       the calls in the scope simply lock by themselves (and report the same state error). */
    Gil() noexcept { error_ = detail::record(pyabi_gil_lock(&gil_)); }
    ~Gil() {
        if (gil_) pyabi_gil_unlock(gil_);
    }
    Gil(const Gil&) = delete;
    Gil& operator=(const Gil&) = delete;

    bool ok() const noexcept { return gil_ != nullptr; }
    explicit operator bool() const noexcept { return ok(); }
    int code() const noexcept { return error_ ? error_->code() : PYABI_OK; }
    const Error* error() const noexcept { return error_.get(); }

private:
    pyabi_gil* gil_ = nullptr;
    detail::ErrorPtr error_;
};

/* ---------------------------------------------------------------------------------------------
 * Object: owns one reference to a Python object
 * ------------------------------------------------------------------------------------------- */

class Object {
public:
    Object() noexcept = default;
    explicit Object(pyabi_object* handle) noexcept : h_(handle) {}
    ~Object() { pyabi_release(h_); }
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;
    Object(Object&& other) noexcept : h_(std::exchange(other.h_, nullptr)), error_(std::move(other.error_)) {}
    Object& operator=(Object&& other) noexcept {
        if (this != &other) {
            pyabi_release(h_);
            h_ = std::exchange(other.h_, nullptr);
            error_ = std::move(other.error_);
        }
        return *this;
    }

    /* True when the object is held. An empty Object returned by a failed operation carries that
       operation's error; a default-constructed, moved-from or released Object has none. */
    bool ok() const noexcept { return h_ != nullptr; }
    explicit operator bool() const noexcept { return ok(); }
    int code() const noexcept { return error_ ? error_->code() : PYABI_OK; }
    const Error* error() const noexcept { return error_.get(); }

    pyabi_object* handle() const noexcept { return h_; }
    pyabi_object* release() noexcept { return std::exchange(h_, nullptr); }

    /* getattr(object, name); AttributeError is PYABI_ERR_NOT_FOUND (Error::is_not_found). */
    Object attr(const char* name) const;
    Object attr(const std::string& name) const { return attr(name.c_str()); }
    /* object[key]; KeyError/IndexError is PYABI_ERR_NOT_FOUND (Error::is_not_found). */
    Object item(const Value& key) const;
    /* object[key] = value */
    Status set(const Value& key, const Value& value) const;
    /* dict.get(key): None when the key is missing. */
    Result get(const Value& key) const { return method("get", {key}); }
    /* Snapshot of the current content. */
    Result read() const;

    /* function(*args). Inside a Gil scope the call reuses that lock. */
    Result call(std::initializer_list<Value> args = {}) const { return invoke(nullptr, args.begin(), args.size(), true); }
    Result call(const std::vector<Value>& args) const { return invoke(nullptr, args.begin(), args.size(), true); }
    /* Same as call(), without converting the return value or captured arguments. */
    Result call_discard(std::initializer_list<Value> args = {}) const { return invoke(nullptr, args.begin(), args.size(), false); }
    Result call_discard(const std::vector<Value>& args) const { return invoke(nullptr, args.begin(), args.size(), false); }

    /* object.<name>(*args); a missing method is PYABI_ERR_NOT_FOUND (Error::is_not_found). */
    Result method(const char* name, std::initializer_list<Value> args = {}) const {
        return invoke(name, args.begin(), args.size(), true);
    }
    Result method(const char* name, const std::vector<Value>& args) const { return invoke(name, args.begin(), args.size(), true); }

private:
    friend struct detail::Access;

    template <class Iterator>
    Result invoke(const char* method, Iterator first, size_t count, bool keep) const;

    pyabi_object* h_ = nullptr;
    detail::ErrorPtr error_;
};

inline Value::Value(const Object& object) noexcept {
    v_.type = PYABI_OBJECT;
    v_.object = object.handle();
}

/* ---------------------------------------------------------------------------------------------
 * Outcome plumbing
 * ------------------------------------------------------------------------------------------- */

namespace detail {
struct Access {
    static Status status(int code) {
        Status status;
        status.error_ = record(code);
        return status;
    }
    static Status status(const ErrorPtr& error) {
        Status status;
        status.error_ = error;
        return status;
    }
    static Object object(pyabi_object* handle, int code) {
        Object object;
        object.error_ = record(code);
        if (object.error_) {
            pyabi_release(handle);
            return object;
        }
        object.h_ = handle;
        return object;
    }
    static Object object(const ErrorPtr& error) {
        Object object;
        object.error_ = error;
        return object;
    }
    static Result result(const ErrorPtr& error) {
        Result result;
        result.error_ = error;
        return result;
    }
    static const ErrorPtr& error(const Object& object) noexcept { return object.error_; }
    static const ErrorPtr& error(const Result& result) noexcept { return result.error_; }
};
}  // namespace detail

/* An empty Object that carries an error passes it on without calling the library, so a chain such
   as import(...).attr(...).call() reports the first failure. */
inline Object Object::attr(const char* name) const {
    if (!h_ && error_) return detail::Access::object(error_);
    pyabi_object* out = nullptr;
    const int code = pyabi_getattr(h_, name, &out);
    return detail::Access::object(out, code);
}

inline Object Object::item(const Value& key) const {
    if (!h_ && error_) return detail::Access::object(error_);
    pyabi_object* out = nullptr;
    const int code = pyabi_getitem(h_, &key.native(), &out);
    return detail::Access::object(out, code);
}

inline Status Object::set(const Value& key, const Value& value) const {
    if (!h_ && error_) return detail::Access::status(error_);
    return detail::Access::status(pyabi_setitem(h_, &key.native(), &value.native()));
}

inline Result Object::read() const {
    if (!h_ && error_) return detail::Access::result(error_);
    pyabi_result* out = nullptr;
    const int code = pyabi_read(h_, &out);
    return Result(out, code);
}

template <class Iterator>
Result Object::invoke(const char* method, Iterator first, size_t count, bool keep) const {
    if (!h_ && error_) return detail::Access::result(error_);

    constexpr size_t kInline = 8;
    pyabi_value inline_args[kInline];
    std::vector<pyabi_value> heap_args;
    pyabi_value* args = inline_args;
    if (count > kInline) {
        heap_args.resize(count);
        args = heap_args.data();
    }
    for (size_t index = 0; index < count; ++index, ++first) args[index] = first->native();

    pyabi_result* result = nullptr;
    pyabi_result** out = keep ? &result : nullptr;
    const int code = method ? pyabi_call_method(h_, method, args, static_cast<int64_t>(count), out)
                            : pyabi_call(h_, args, static_cast<int64_t>(count), out);
    return Result(result, code);
}

/* ---------------------------------------------------------------------------------------------
 * PyLock: holds a Python threading.Lock / RLock
 * ------------------------------------------------------------------------------------------- */

class PyLock {
public:
    /* lock.acquire(); waiting does not hold the GIL. Check ok() before relying on the lock: when
       acquire fails nothing is held and the destructor does not call release(). */
    explicit PyLock(const Object& lock) : lock_(lock) {
        const Result acquired = lock_.method("acquire");
        if (acquired) acquired_ = true;
        else error_ = detail::Access::error(acquired);
    }
    ~PyLock() {
        if (acquired_) lock_.method("release");
    }
    PyLock(const PyLock&) = delete;
    PyLock& operator=(const PyLock&) = delete;

    bool ok() const noexcept { return acquired_; }
    explicit operator bool() const noexcept { return ok(); }
    int code() const noexcept { return error_ ? error_->code() : PYABI_OK; }
    const Error* error() const noexcept { return error_.get(); }

private:
    const Object& lock_;
    bool acquired_ = false;
    detail::ErrorPtr error_;
};

/* ---------------------------------------------------------------------------------------------
 * Lifecycle, code and objects
 * ------------------------------------------------------------------------------------------- */

struct Config {
    std::string home;                /* empty: CPython default */
    std::string executable;          /* empty: CPython default */
    std::vector<std::string> paths;  /* empty: derived from home */
    bool print_errors = false;
    bool write_bytecode = false;
};

inline Status init(const Config& config = Config()) {
    std::vector<const char*> paths;
    paths.reserve(config.paths.size());
    for (const auto& path : config.paths) paths.push_back(path.c_str());
    pyabi_config native{};
    native.struct_size = sizeof(pyabi_config);
    native.flags = (config.print_errors ? PYABI_PRINT_ERRORS : 0u) | (config.write_bytecode ? PYABI_WRITE_BYTECODE : 0u);
    native.home = config.home.empty() ? nullptr : config.home.c_str();
    native.executable = config.executable.empty() ? nullptr : config.executable.c_str();
    native.paths = paths.empty() ? nullptr : paths.data();
    native.path_count = static_cast<int64_t>(paths.size());
    return detail::Access::status(pyabi_init(&native));
}

inline Status shutdown() { return detail::Access::status(pyabi_shutdown()); }
inline Status thread_detach() { return detail::Access::status(pyabi_thread_detach()); }

inline Status exec(const char* code) { return detail::Access::status(pyabi_exec(code)); }
inline Status exec(const std::string& code) { return exec(code.c_str()); }

inline Result eval(const char* expression) {
    pyabi_result* out = nullptr;
    const int code = pyabi_eval(expression, &out);
    return Result(out, code);
}
inline Result eval(const std::string& expression) { return eval(expression.c_str()); }

/* PYABI_ERR_NOT_FOUND (Error::is_not_found) only when the module itself or a parent package is
   missing. */
inline Object import(const char* module) {
    pyabi_object* out = nullptr;
    const int code = pyabi_import(module, &out);
    return detail::Access::object(out, code);
}
inline Object import(const std::string& module) { return import(module.c_str()); }

/* Creates a Python object from a native value (pyabi_new). */
inline Object make(const Value& value) {
    pyabi_object* out = nullptr;
    const int code = pyabi_new(&value.native(), &out);
    return detail::Access::object(out, code);
}

}  // namespace pyabi

#endif /* PYABI_HPP */
