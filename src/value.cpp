/* #############################################################################################
 *
 * Copyright (c) 2026, SEMIGHT
 *
 * FileName: value.cpp
 * Description: Native <-> Python value conversion and the result arena.
 *
 ** ############################################################################################# */
#include "internal.hpp"

#include <cstring>
#include <limits>

namespace pyabi {

/* ---------------------------------------------------------------------------------------------
 * Arena
 * ------------------------------------------------------------------------------------------- */

Arena::~Arena() {
    for (unsigned char* block : blocks_) ::operator delete(block);
}

void* Arena::allocate(size_t size, size_t align) {
    size_t offset = (used_ + (align - 1)) & ~(align - 1);
    if (offset + size > capacity_) {
        /* operator new returns memory aligned for any fundamental type, which covers `align`. */
        const size_t block = size > 4096 ? size : 4096;
        unsigned char* memory = static_cast<unsigned char*>(::operator new(block));
        blocks_.push_back(memory);
        cursor_ = memory;
        capacity_ = block;
        offset = 0;
    }
    void* result = cursor_ + offset;
    used_ = offset + size;
    return result;
}

pyabi_value* Arena::values(size_t count) {
    if (count == 0) return nullptr;
    if (count > std::numeric_limits<size_t>::max() / sizeof(pyabi_value)) throw std::bad_alloc();
    auto* items = static_cast<pyabi_value*>(allocate(count * sizeof(pyabi_value), alignof(pyabi_value)));
    std::memset(items, 0, count * sizeof(pyabi_value));
    return items;
}

const char* Arena::copy(const char* data, size_t size) {
    char* text = static_cast<char*>(allocate(size + 1, 1));
    if (size) std::memcpy(text, data, size);
    text[size] = '\0';
    return text;
}

/* ---------------------------------------------------------------------------------------------
 * Python -> native
 * ------------------------------------------------------------------------------------------- */

namespace {

void set_text(pyabi_value& out, int32_t type, const char* data, size_t size, Arena& arena) {
    out.type = type;
    out.str.data = arena.copy(data, size);
    out.str.size = static_cast<int64_t>(size);
}

/* Short type name: "numpy.ndarray" -> "ndarray". */
void set_other(pyabi_value& out, PyObject* object, Arena& arena) {
    const char* name = Py_TYPE(object)->tp_name;
    const char* dot = std::strrchr(name, '.');
    if (dot) name = dot + 1;
    set_text(out, PYABI_OTHER, name, std::strlen(name), arena);
    if (PyNumber_Check(object)) out.flags |= PYABI_NUMERIC;
}

void snapshot_int(PyObject* object, pyabi_value& out, Arena& arena) {
    int overflow = 0;
    const long long value = PyLong_AsLongLongAndOverflow(object, &overflow);
    if (overflow != 0 || (value == -1 && PyErr_Occurred())) {
        PyErr_Clear();
        set_other(out, object, arena);
        return;
    }
    out.type = PYABI_INT;
    out.i = static_cast<int64_t>(value);
}

void snapshot_items(PyObject* const* items, Py_ssize_t count, int32_t type, pyabi_value& out,
                    Arena& arena, int depth) {
    pyabi_value* values = arena.values(static_cast<size_t>(count));
    for (Py_ssize_t index = 0; index < count; ++index) snapshot(items[index], values[index], arena, depth + 1);
    out.type = type;
    out.seq.items = values;
    out.seq.count = static_cast<int64_t>(count);
}

}  // namespace

void snapshot(PyObject* object, pyabi_value& out, Arena& arena, int depth) {
    out.flags = 0;
    if (!object || object == Py_None) {
        out.type = PYABI_NONE;
        return;
    }
    if (PyBool_Check(object)) {
        out.type = PYABI_BOOL;
        out.i = object == Py_True ? 1 : 0;
        return;
    }
    if (PyLong_Check(object)) {
        snapshot_int(object, out, arena);
        return;
    }
    if (PyFloat_Check(object)) {
        out.type = PYABI_FLOAT;
        out.f = PyFloat_AsDouble(object);
        return;
    }
    if (PyUnicode_Check(object)) {
        Py_ssize_t size = 0;
        const char* data = PyUnicode_AsUTF8AndSize(object, &size);
        if (!data) {
            PyErr_Clear();
            set_other(out, object, arena);
            return;
        }
        set_text(out, PYABI_STR, data, static_cast<size_t>(size), arena);
        return;
    }
    const bool container = PyTuple_Check(object) || PyList_Check(object) || PyDict_Check(object);
    if (container && depth >= kMaxDepth) {
        set_other(out, object, arena);
        return;
    }
    if (PyTuple_Check(object)) {
        /* Tuples are immutable and keep their items alive, so the item array can be read directly. */
        snapshot_items(reinterpret_cast<PyTupleObject*>(object)->ob_item, PyTuple_GET_SIZE(object),
                       PYABI_TUPLE, out, arena, depth);
        return;
    }
    if (PyList_Check(object)) {
        /* Hold the items: converting a number may run Python code that mutates the list. */
        std::vector<Ref> held;
        const Py_ssize_t count = PyList_GET_SIZE(object);
        held.reserve(static_cast<size_t>(count));
        for (Py_ssize_t index = 0; index < count && index < PyList_GET_SIZE(object); ++index) {
            held.emplace_back(Py_NewRef(PyList_GET_ITEM(object, index)));
        }
        std::vector<PyObject*> items;
        items.reserve(held.size());
        for (auto& item : held) items.push_back(item.get());
        snapshot_items(items.data(), static_cast<Py_ssize_t>(items.size()), PYABI_LIST, out, arena, depth);
        return;
    }
    if (PyDict_Check(object)) {
        std::vector<Ref> held;
        held.reserve(static_cast<size_t>(PyDict_GET_SIZE(object)) * 2);
        Py_ssize_t position = 0;
        PyObject* key = nullptr;
        PyObject* value = nullptr;
        while (PyDict_Next(object, &position, &key, &value)) {
            held.emplace_back(Py_NewRef(key));
            held.emplace_back(Py_NewRef(value));
        }
        pyabi_value* values = arena.values(held.size());
        for (size_t index = 0; index < held.size(); ++index) snapshot(held[index].get(), values[index], arena, depth + 1);
        out.type = PYABI_DICT;
        out.seq.items = values;
        out.seq.count = static_cast<int64_t>(held.size() / 2);
        return;
    }
    /* Number-like objects (numpy scalars, decimal...): integers first, then floats. */
    if (PyIndex_Check(object)) {
        Ref index(PyNumber_Index(object));
        if (index) {
            snapshot_int(index.get(), out, arena);
            return;
        }
        PyErr_Clear();
    }
    PyNumberMethods* number = Py_TYPE(object)->tp_as_number;
    if (number && number->nb_float) {
        const double value = PyFloat_AsDouble(object);
        if (!(value == -1.0 && PyErr_Occurred())) {
            out.type = PYABI_FLOAT;
            out.f = value;
            return;
        }
        PyErr_Clear();
    }
    set_other(out, object, arena);
}

/* ---------------------------------------------------------------------------------------------
 * Native -> Python
 * ------------------------------------------------------------------------------------------- */

namespace {

Ref checked(PyObject* object) {
    if (!object) raise_pending(PYABI_ERR_MEMORY);
    return Ref(object);
}

size_t sequence_size(const pyabi_value& value, size_t factor) {
    if (value.seq.count < 0) fail(PYABI_ERR_ARG, "sequence count is negative");
    if (value.seq.count > 0 && !value.seq.items) fail(PYABI_ERR_ARG, "sequence items are null");
    const uint64_t count = static_cast<uint64_t>(value.seq.count);
    if (count > static_cast<uint64_t>(PY_SSIZE_T_MAX) / factor) fail(PYABI_ERR_ARG, "sequence is too large");
    return static_cast<size_t>(count);
}

}  // namespace

Ref to_python(const pyabi_value& value, int depth) {
    if (depth >= kMaxDepth) fail(PYABI_ERR_ARG, "value nesting is too deep");
    switch (value.type) {
    case PYABI_NONE:
        return Ref(Py_NewRef(Py_None));
    case PYABI_BOOL:
        return Ref(PyBool_FromLong(value.i != 0));
    case PYABI_INT:
        return checked(PyLong_FromLongLong(static_cast<long long>(value.i)));
    case PYABI_FLOAT:
        return checked(PyFloat_FromDouble(value.f));
    case PYABI_STR: {
        if (!value.str.data && value.str.size != 0) fail(PYABI_ERR_ARG, "string data is null");
        const char* data = value.str.data ? value.str.data : "";
        const size_t size = value.str.size < 0 ? std::strlen(data) : static_cast<size_t>(value.str.size);
        if (size > static_cast<size_t>(PY_SSIZE_T_MAX)) fail(PYABI_ERR_ARG, "string is too large");
        PyObject* text = PyUnicode_DecodeUTF8(data, static_cast<Py_ssize_t>(size), "strict");
        if (!text) {
            PyErr_Clear();
            fail(PYABI_ERR_ARG, "string is not valid UTF-8");
        }
        return Ref(text);
    }
    case PYABI_LIST: {
        const size_t count = sequence_size(value, 1);
        Ref list = checked(PyList_New(static_cast<Py_ssize_t>(count)));
        for (size_t index = 0; index < count; ++index) {
            Ref item = to_python(value.seq.items[index], depth + 1);
            PyList_SET_ITEM(list.get(), static_cast<Py_ssize_t>(index), item.release());
        }
        return list;
    }
    case PYABI_TUPLE: {
        const size_t count = sequence_size(value, 1);
        Ref tuple = checked(PyTuple_New(static_cast<Py_ssize_t>(count)));
        for (size_t index = 0; index < count; ++index) {
            Ref item = to_python(value.seq.items[index], depth + 1);
            PyTuple_SET_ITEM(tuple.get(), static_cast<Py_ssize_t>(index), item.release());
        }
        return tuple;
    }
    case PYABI_DICT: {
        const size_t count = sequence_size(value, 2);
        Ref dict = checked(PyDict_New());
        for (size_t index = 0; index < count; ++index) {
            Ref key = to_python(value.seq.items[index * 2], depth + 1);
            Ref item = to_python(value.seq.items[index * 2 + 1], depth + 1);
            if (PyDict_SetItem(dict.get(), key.get(), item.get()) < 0) raise_pending(PYABI_ERR_ARG);
        }
        return dict;
    }
    case PYABI_OBJECT:
        if (!value.object || !value.object->value) fail(PYABI_ERR_ARG, "object handle is null or released");
        return Ref(Py_NewRef(value.object->value));
    default:
        fail(PYABI_ERR_ARG, "unknown value type");
    }
}

}  // namespace pyabi
