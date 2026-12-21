/*
 * PythonModule.cpp - optional CPython bridge, exposed as py.*
 *
 * Links libpython only when this module is built and loaded. havel_core and
 * havel_lang never reference CPython: the interpreter is reached exclusively
 * through this dlopen'd module, mirroring the seam used to keep Qt out of the
 * embeddable core.
 *
 * Every entry point takes the GIL for the duration of the call and converts
 * Python exceptions into std::runtime_error, which is how host modules report
 * script-visible failures.
 *
 * Opaque Python objects (numpy arrays, socket objects, ...) have no direct
 * Havel representation. They are wrapped as an object carrying __py_id,
 * __py_type and __py_repr, with the PyObject kept alive in a side registry
 * keyed by __py_id. Use py.get/py.set/py.method to work with them, and
 * py.release when done. This avoids storing raw PyObject* inside VM-managed
 * values, which have no finalizer hook.
 */

#include "c/ModulePlugin.h"

#ifdef HAVEL_MODULE_PLUGIN

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "havel-lang/compiler/vm/VMApi.hpp"
#include "utils/Logger.hpp"

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace havel::modules::python {

using compiler::Value;
using compiler::VMApi;

namespace {

// ---------------------------------------------------------------------------
// Interpreter lifetime and GIL
// ---------------------------------------------------------------------------

// Defined below; drops bridge-owned references before finalizing.
void shutdownPython();

// CPython's C-extension modules (math, numpy, tensorflow, ...) resolve the
// CPython API against libpython in the GLOBAL namespace. The havel plugin
// itself is loaded RTLD_LOCAL on purpose (so a plugin's symbols never shadow
// the host's), which leaves libpython local too - and the extensions then
// fail with 'undefined symbol: PyLong_AsLongLongAndOverflow'. Promote the
// already-loaded libpython to global scope: dladdr gives the path of the
// copy this plugin is linked against, and re-opening that path with
// RTLD_GLOBAL adds it to the global namespace (the same object, so no
// second interpreter instance).
void promoteLibPythonToGlobal() {
#ifndef _WIN32
  Dl_info info;
  if (dladdr(reinterpret_cast<void *>(&Py_InitializeEx), &info) != 0 &&
      info.dli_fname != nullptr) {
    void *handle = dlopen(info.dli_fname, RTLD_NOW | RTLD_GLOBAL);
    (void)handle; // deliberately leaked: the interpreter lives for the process
  }
#endif
}

// RAII: bring the interpreter up on first use and hold the GIL for the call.
class PyGuard {
public:
  PyGuard() {
    static std::once_flag once;
    std::call_once(once, [] {
      promoteLibPythonToGlobal();
      if (!Py_IsInitialized()) {
        Py_InitializeEx(0);
      }
      // CPython retains most of its allocations until Py_FinalizeEx runs, and
      // references the bridge still owns would survive it. Registered after the
      // sanitizer installs its own exit hook, so atexit's reverse-order
      // execution tears the interpreter down before the leak check runs.
      std::atexit([] { shutdownPython(); });
    });
    gil_ = PyGILState_Ensure();
  }

  ~PyGuard() { PyGILState_Release(gil_); }

  PyGuard(const PyGuard &) = delete;
  PyGuard &operator=(const PyGuard &) = delete;

private:
  PyGILState_STATE gil_{PyGILState_UNLOCKED};
};

// Owning reference to the namespace shared by py.run and py.eval, so a name
// bound by py.run is visible to a later py.eval. File-scope rather than a
// function-local static so shutdownPython() can drop it before finalizing.
PyObject *g_namespace = nullptr;

PyObject *sharedNamespace() {
  static std::once_flag once;
  std::call_once(once, [] {
    g_namespace = PyDict_New();
    if (!g_namespace) return;
    PyObject *builtins = PyEval_GetBuiltins();  // borrowed
    if (builtins) PyDict_SetItemString(g_namespace, "__builtins__", builtins);
    PyObject *name = PyUnicode_FromStringAndSize("__havel__", 8);
    if (name) {
      PyDict_SetItemString(g_namespace, "__name__", name);
      Py_DECREF(name);
    }
  });
  return g_namespace;
}

// ---------------------------------------------------------------------------
// Opaque handle registry
// ---------------------------------------------------------------------------

std::mutex g_handles_mutex;
std::unordered_map<int64_t, PyObject *> g_handles;  // owning references
// Python function values cross back into Python by identity. The key includes
// the VM because host-function indices are only unique within one VM.
std::map<std::pair<uintptr_t, uint32_t>, int64_t> g_callable_handles;
int64_t g_next_handle = 1;

int64_t retainHandle(PyObject *o) {
  Py_INCREF(o);
  std::lock_guard<std::mutex> lock(g_handles_mutex);
  int64_t id = g_next_handle++;
  g_handles.emplace(id, o);
  return id;
}

// Borrowed reference; the caller must hold the GIL.
PyObject *lookupHandle(int64_t id) {
  std::lock_guard<std::mutex> lock(g_handles_mutex);
  auto it = g_handles.find(id);
  return it == g_handles.end() ? nullptr : it->second;
}

// Takes ownership of a borrowed reference and always consumes it.
void releaseHandle(int64_t id) {
  PyObject *o = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    auto it = g_handles.find(id);
    if (it == g_handles.end()) return;
    o = it->second;
    g_handles.erase(it);
  }
  Py_XDECREF(o);
}

size_t liveHandleCount() {
  std::lock_guard<std::mutex> lock(g_handles_mutex);
  return g_handles.size();
}

// Drop every bridge-owned reference, then finalize. Handles the script never
// released would otherwise keep their objects -- and the types those objects
// reference -- alive past Py_FinalizeEx, which ASan reports as leaks.
void shutdownPython() {
  if (!Py_IsInitialized()) return;
  PyGILState_STATE gil = PyGILState_Ensure();
  std::unordered_map<int64_t, PyObject *> handles;
  {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    handles.swap(g_handles);
    g_callable_handles.clear();
  }
  for (auto &entry : handles) {
    Py_XDECREF(entry.second);
  }
  Py_CLEAR(g_namespace);
  // Break the module <-> builtin-function reference cycles BEFORE finalizing.
  //
  // A module's namespace holds its builtin functions, and every builtin
  // function holds a strong reference back to its module (`__self__`). That
  // cycle is exactly what CPython's docs warn about: "Memory tied up in
  // circular references between objects is not freed" by Py_FinalizeEx. The
  // module's dict table, its exec code object and its module state then stay
  // allocated and AddressSanitizer reports them as leaked.
  //
  // Clearing sys.modules drops the interpreter's own roots, and gc.collect()
  // then reclaims the now-unreachable cycles. Both are best-effort: a failure
  // here must not prevent the interpreter from being finalized.
  {
    PyObject *sys = PyImport_ImportModule("sys");
    if (sys) {
      PyObject *mods = PyObject_GetAttrString(sys, "modules");
      if (mods) {
        PyDict_Clear(mods);
        Py_DECREF(mods);
      } else {
        PyErr_Clear();
      }
      Py_DECREF(sys);
    } else {
      PyErr_Clear();
    }
    PyObject *gc = PyImport_ImportModule("gc");
    if (gc) {
      PyObject *collect = PyObject_GetAttrString(gc, "collect");
      if (collect) {
        PyObject *result = PyObject_CallNoArgs(collect);
        Py_XDECREF(result);
        if (!result) PyErr_Clear();
        Py_DECREF(collect);
      } else {
        PyErr_Clear();
      }
      Py_DECREF(gc);
    } else {
      PyErr_Clear();
    }
  }
  // Py_FinalizeEx() must be called with the GIL held: CPython's own
  // _PyObject_DebugMallocStats() asserts on the thread state and aborts
  // with "the function must be called with the GIL held". Releasing the GIL
  // first (as this function used to do) also let the interpreter tear down
  // while the bridge still held references to it.
  //
  // The GIL is deliberately NOT released after the finalization: the
  // thread state is destroyed by Py_FinalizeEx, and releasing a GIL on a
  // dead thread state aborts with "auto-releasing thread-state, but no
  // thread-state for this thread".
  Py_FinalizeEx();
}

// ---------------------------------------------------------------------------
// Error translation
// ---------------------------------------------------------------------------

// Consumes any pending Python error and throws it as a Havel runtime error.
void throwPythonError(const std::string &context) {
  if (!PyErr_Occurred()) {
    throw std::runtime_error(context + ": unknown Python failure");
  }
  PyObject *type = nullptr, *value = nullptr, *traceback = nullptr;
  PyErr_Fetch(&type, &value, &traceback);
  PyErr_NormalizeException(&type, &value, &traceback);

  std::string detail = "unknown";
  if (value) {
    PyObject *text = PyObject_Str(value);
    if (text) {
      const char *utf8 = PyUnicode_AsUTF8(text);
      if (utf8) detail = utf8;
      Py_DECREF(text);
    } else {
      PyErr_Clear();
    }
  }

  std::string typeName = "Exception";
  if (type) {
    PyObject *name = PyObject_GetAttrString(type, "__name__");
    if (name) {
      const char *utf8 = PyUnicode_AsUTF8(name);
      if (utf8) typeName = utf8;
      Py_DECREF(name);
    } else {
      PyErr_Clear();
    }
  }

  Py_XDECREF(type);
  Py_XDECREF(value);
  Py_XDECREF(traceback);
  PyErr_Clear();

  throw std::runtime_error(context + ": " + typeName + ": " + detail);
}

// PyObject_CallObject itself requires the GIL. Do not wrap this invocation in
// Py_BEGIN_ALLOW_THREADS: doing so enters the interpreter with no attached
// thread state and crashes in _PyEvalFramePushAndInit. Python's blocking wait
// primitives release the GIL internally, allowing their worker threads to run
// while this caller remains on its original thread.
PyObject *callPythonObject(PyObject *func, PyObject *tuple) {
  return PyObject_CallObject(func, tuple);
}

Value makeCallableValue(const VMApi &api, const std::string &name, int64_t pyId,
                        std::function<Value(const std::vector<Value> &)> fn) {
  api.registerFunction(name, std::move(fn));
  Value ref = api.makeFunctionRef(name);
  std::lock_guard<std::mutex> lock(g_handles_mutex);
  g_callable_handles[{reinterpret_cast<uintptr_t>(&api.vm()), ref.asHostFuncId()}] = pyId;
  return ref;
}

// ---------------------------------------------------------------------------
// Havel -> Python
// ---------------------------------------------------------------------------

PyObject *toPython(const VMApi &api, const Value &v) {
  if (v.isNull()) {
    Py_RETURN_NONE;
  }
  // A wrapper object (from py.import or py.call) carries its live Python object
  // in __py_id. Unwrap it here so a handle can be passed as an ARGUMENT, not
  // only as a receiver: without this the generic object branch below converts
  // the wrapper to a plain dict, and every "np.dot(a, b)" reached Python as
  // "dict" - the TypeError the callers saw.
  // Only an actual __py_id counts: an ordinary Havel object that happens to have
  // such a field is not a handle, and the id would index an unrelated object.
  if (v.isObjectId() && api.hasField(v, "__py_id")) {
    Value idVal = api.getField(v, "__py_id");
    if (idVal.isInt()) {
      PyObject *target = lookupHandle(idVal.asInt());
      if (target) {
        Py_INCREF(target);
        return target;
      }
      PyErr_Clear();
    }
  }
  if (v.isHostFuncId()) {
    std::lock_guard<std::mutex> lock(g_handles_mutex);
    auto it = g_callable_handles.find({reinterpret_cast<uintptr_t>(&api.vm()), v.asHostFuncId()});
    if (it != g_callable_handles.end()) {
      auto target = g_handles.find(it->second);
      if (target != g_handles.end()) {
        Py_INCREF(target->second);
        return target->second;
      }
    }
  }
  if (v.isBool()) {
    return PyBool_FromLong(v.asBool() ? 1 : 0);
  }
  if (v.isInt()) {
    return PyLong_FromLongLong(static_cast<long long>(v.asInt()));
  }
  if (v.isDouble()) {
    return PyFloat_FromDouble(v.asDouble());
  }
  if (v.isStringValId() || v.isStringId()) {
    std::string s = api.toString(v);
    return PyUnicode_FromStringAndSize(s.data(), static_cast<Py_ssize_t>(s.size()));
  }
  if (v.isArrayId()) {
    const uint32_t n = api.length(v);
    // Frames are the reason for the cap: a 1080p RGBA capture is ~8M
    // numbers, and converting that to Python lists takes minutes. Pass a
    // file path (or build the array in Python) instead.
    static constexpr uint32_t kMaxArrayElements = 65536;
    if (n > kMaxArrayElements) {
      throw std::runtime_error(
          "py: refusing to convert an array of " + std::to_string(n) +
          " elements (limit " + std::to_string(kMaxArrayElements) +
          ") - pass a file path or build the array in Python instead");
    }
    PyObject *list = PyList_New(n);
    if (!list) return nullptr;
    for (uint32_t i = 0; i < n; ++i) {
      PyObject *item = toPython(api, api.getAt(v, i));
      if (!item) {
        Py_DECREF(list);
        return nullptr;
      }
      PyList_SET_ITEM(list, i, item);  // steals item
    }
    return list;
  }
  if (v.isObjectId()) {
    PyObject *dict = PyDict_New();
    if (!dict) return nullptr;
    for (const std::string &key : api.getObjectKeys(v)) {
      PyObject *item = toPython(api, api.getField(v, key));
      if (!item) {
        Py_DECREF(dict);
        return nullptr;
      }
      if (PyDict_SetItemString(dict, key.c_str(), item) != 0) {
        Py_DECREF(item);
        Py_DECREF(dict);
        return nullptr;
      }
      Py_DECREF(item);
    }
    return dict;
  }
  // Enum, function, and any other Havel value: expose its string form.
  std::string s = api.toString(v);
  return PyUnicode_FromStringAndSize(s.data(), static_cast<Py_ssize_t>(s.size()));
}

// ---------------------------------------------------------------------------
// Python -> Havel
// ---------------------------------------------------------------------------

// Wraps an object with no direct Havel representation. Caller holds the GIL.
// Forward declarations: wrapOpaque materializes the wrapped object's
// methods, which needs the argument-tuple and result-conversion helpers
// defined further down.
PyObject *argsToTuple(const VMApi &api, const std::vector<Value> &args, size_t first,
                      const std::string &context);
Value fromPython(const VMApi &api, PyObject *o);

Value wrapOpaque(const VMApi &api, PyObject *o) {
  Value obj = api.makeObject();

  std::string typeName = "object";
  PyObject *name = PyObject_GetAttrString(reinterpret_cast<PyObject *>(Py_TYPE(o)), "__name__");
  if (name) {
    const char *utf8 = PyUnicode_AsUTF8(name);
    if (utf8) typeName = utf8;
    Py_DECREF(name);
  } else {
    PyErr_Clear();
  }

  std::string repr = "<object>";
  PyObject *text = PyObject_Repr(o);
  if (text) {
    const char *utf8 = PyUnicode_AsUTF8(text);
    if (utf8) repr = utf8;
    Py_DECREF(text);
  } else {
    PyErr_Clear();
  }

  const int64_t pyId = retainHandle(o);
  api.setField(obj, "__py_id", Value::makeInt(pyId));
  api.setField(obj, "__py_type", api.makeString(typeName));
  api.setField(obj, "__py_repr", api.makeString(repr));

  // Materialize the object's public callable attributes as fields, so
  // `model.predict(x)` works as a direct method call instead of
  // py.method(handle, "predict", x). Bounded: instances of rich types
  // (numpy arrays, keras models) expose hundreds of names; the cap keeps
  // wrapper creation cheap and the failure mode is falling back to
  // py.method for anything past it.
  static constexpr int kMaxMaterialized = 256;
  PyObject *dirList = nullptr;
  PyObject *dirFunc = nullptr;
  if ((dirFunc = PyObject_GetAttrString(o, "__dir__")) != nullptr) {
    dirList = PyObject_CallNoArgs(dirFunc);
    Py_DECREF(dirFunc);
  }
  if (!dirList && PyErr_Occurred()) PyErr_Clear();
  if (dirList && PyList_Check(dirList)) {
    Py_ssize_t n = PyList_Size(dirList);
    int materialized = 0;
    for (Py_ssize_t i = 0; i < n && materialized < kMaxMaterialized; ++i) {
      PyObject *nameItem = PyList_GetItem(dirList, i); // borrowed
      if (!nameItem || !PyUnicode_Check(nameItem)) continue;
      const char *nameC = PyUnicode_AsUTF8(nameItem);
      if (!nameC || nameC[0] == '_') continue;
      PyObject *attr = PyObject_GetAttrString(o, nameC); // new ref
      if (!attr) { PyErr_Clear(); continue; }
      const bool callable = PyCallable_Check(attr);
      if (!callable) {
        Py_DECREF(attr);
        continue;
      }
      const int64_t callableId = retainHandle(attr);
      Py_DECREF(attr);
      std::string methodName = nameC;
      std::string regName = "py.attr$" + std::to_string(pyId) + "$" + methodName;
      api.setField(obj, methodName, makeCallableValue(api, regName, callableId,
          [api, pyId, methodName](const std::vector<Value> &cargs) {
        PyGuard guard;
        PyObject *target = lookupHandle(pyId);
        if (!target) throw std::runtime_error("py: handle " + std::to_string(pyId) + " was released");
        PyObject *func = PyObject_GetAttrString(target, methodName.c_str());
        if (!func) { PyErr_Clear(); throw std::runtime_error("py: no attribute '" + methodName + "'"); }
        PyObject *tuple = argsToTuple(api, cargs, 0, "py: converting arguments");
        PyObject *result = callPythonObject(func, tuple);
        Py_DECREF(tuple);
        Py_DECREF(func);
        if (!result) throwPythonError("py: calling '" + methodName + "'");
        Value converted = fromPython(api, result);
        Py_DECREF(result);
        return converted;
      }));
      ++materialized;
    }
  }
  Py_XDECREF(dirList);
  return obj;
}

Value fromPython(const VMApi &api, PyObject *o) {
  if (!o || o == Py_None) return Value::makeNull();

  // bool must precede int: PyBool is a subclass of PyLong.
  if (PyBool_Check(o)) return Value::makeBool(o == Py_True);

  if (PyLong_Check(o)) {
    int overflow = 0;
    long long asInt = PyLong_AsLongLongAndOverflow(o, &overflow);
    if (overflow == 0 && !(asInt == -1 && PyErr_Occurred())) {
      return Value::makeInt(static_cast<int64_t>(asInt));
    }
    PyErr_Clear();
    double asDouble = PyFloat_AsDouble(o);
    if (!PyErr_Occurred()) return Value::makeDouble(asDouble);
    PyErr_Clear();
    return wrapOpaque(api, o);
  }

  if (PyFloat_Check(o)) return Value::makeDouble(PyFloat_AsDouble(o));

  if (PyUnicode_Check(o)) {
    Py_ssize_t size = 0;
    const char *utf8 = PyUnicode_AsUTF8AndSize(o, &size);
    if (!utf8) {
      throwPythonError("py: reading string result");
    }
    return api.makeString(std::string(utf8, static_cast<size_t>(size)));
  }

  if (PyBytes_Check(o)) {
    char *data = nullptr;
    Py_ssize_t size = 0;
    if (PyBytes_AsStringAndSize(o, &data, &size) != 0) {
      throwPythonError("py: reading bytes result");
    }
    return api.makeString(std::string(data, static_cast<size_t>(size)));
  }

  if (PyList_Check(o) || PyTuple_Check(o)) {
    Py_ssize_t n = PySequence_Size(o);
    if (n < 0) throwPythonError("py: sizing sequence result");
    Value arr = api.makeArray();
    for (Py_ssize_t i = 0; i < n; ++i) {
      PyObject *item = PySequence_GetItem(o, i);  // new reference
      if (!item) throwPythonError("py: reading sequence element");
      Value converted = fromPython(api, item);
      Py_DECREF(item);
      api.push(arr, converted);
    }
    return arr;
  }

  if (PyDict_Check(o)) {
    Value obj = api.makeObject();
    PyObject *key = nullptr;
    PyObject *item = nullptr;
    Py_ssize_t pos = 0;
    while (PyDict_Next(o, &pos, &key, &item)) {
      PyObject *keyText = PyObject_Str(key);
      if (!keyText) throwPythonError("py: converting dict key to string");
      const char *utf8 = PyUnicode_AsUTF8(keyText);
      if (!utf8) {
        Py_DECREF(keyText);
        throwPythonError("py: reading dict key");
      }
      std::string field(utf8);
      Py_DECREF(keyText);
      api.setField(obj, field, fromPython(api, item));
    }
    return obj;
  }

  if (PyCallable_Check(o)) {
    const int64_t pyId = retainHandle(o);
    std::string regName = "py.callable$" + std::to_string(pyId);
    return makeCallableValue(api, regName, pyId, [api, pyId](const std::vector<Value> &cargs) {
      PyGuard guard;
      PyObject *target = lookupHandle(pyId);
      if (!target) throw std::runtime_error("py: callable handle was released");
      PyObject *tuple = argsToTuple(api, cargs, 0, "py: converting callable arguments");
      PyObject *result = callPythonObject(target, tuple);
      Py_DECREF(tuple);
      if (!result) throwPythonError("py: calling function value");
      Value converted = fromPython(api, result);
      Py_DECREF(result);
      return converted;
    });
  }

  return wrapOpaque(api, o);
}

// ---------------------------------------------------------------------------
// Argument helpers
// ---------------------------------------------------------------------------

// Builds the positional-argument tuple for PyObject_CallObject. Returns a new
// reference, or throws with context on failure.
PyObject *argsToTuple(const VMApi &api, const std::vector<Value> &args, size_t first,
                      const std::string &context) {
  const size_t n = args.size() - first;
  PyObject *tuple = PyTuple_New(static_cast<Py_ssize_t>(n));
  if (!tuple) throwPythonError(context);
  for (size_t i = 0; i < n; ++i) {
    PyObject *item = toPython(api, args[first + i]);
    if (!item) {
      Py_DECREF(tuple);
      throwPythonError(context);
    }
    PyTuple_SET_ITEM(tuple, static_cast<Py_ssize_t>(i), item);  // steals item
  }
  return tuple;
}

// Accepts either the raw __py_id integer or the wrapper object returned by a
// conversion, so callers can pass whichever they have.
int64_t requireHandleId(const VMApi &api, const Value &v) {
  if (v.isInt()) return v.asInt();
  if (v.isObjectId() && api.hasField(v, "__py_id")) {
    Value id = api.getField(v, "__py_id");
    if (id.isInt()) return id.asInt();
  }
  throw std::runtime_error(
      "py: expected a Python handle (the wrapper object or its __py_id)");
}

PyObject *requireHandle(const VMApi &api, const Value &v, const std::string &context) {
  PyObject *o = lookupHandle(requireHandleId(api, v));
  if (!o) {
    throw std::runtime_error(context + ": handle is not live (already released?)");
  }
  return o;
}

// ---------------------------------------------------------------------------
// Entry points
// ---------------------------------------------------------------------------

Value pyVersion(const VMApi &api, const std::vector<Value> &) {
  PyGuard guard;
  const char *raw = Py_GetVersion();
  std::string full = raw ? raw : "";
  size_t space = full.find(' ');
  if (space != std::string::npos) full = full.substr(0, space);
  return api.makeString(full);
}

Value pyAvailable(const VMApi &, const std::vector<Value> &) {
  PyGuard guard;
  return Value::makeBool(Py_IsInitialized() != 0);
}

Value pyRun(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty() || !(args[0].isStringValId() || args[0].isStringId())) {
    throw std::runtime_error("py.run(source) requires a string");
  }
  PyGuard guard;
  PyObject *ns = sharedNamespace();
  if (!ns) throw std::runtime_error("py.run: could not create the Python namespace");

  std::string source = api.toString(args[0]);
  PyObject *result = PyRun_String(source.c_str(), Py_file_input, ns, ns);
  if (!result) throwPythonError("py.run");
  Py_DECREF(result);
  return Value::makeNull();
}

Value pyEval(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) throw std::runtime_error("py.eval(expression) requires an argument");
  PyGuard guard;
  PyObject *ns = sharedNamespace();
  if (!ns) throw std::runtime_error("py.eval: could not create the Python namespace");

  std::string source = api.toString(args[0]);
  PyObject *result = PyRun_String(source.c_str(), Py_eval_input, ns, ns);
  if (!result) throwPythonError("py.eval");
  Value converted = fromPython(api, result);
  Py_DECREF(result);
  return converted;
}

Value pyCall(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) {
    throw std::runtime_error("py.call(callable, args...) or py.call(module, name, args...) requires an argument");
  }
  PyGuard guard;

  size_t first = 1;
  PyObject *func = nullptr;
  PyObject *module = nullptr;
  std::string context = "py.call: calling function value";
  if (args[0].isHostFuncId() ||
      (args[0].isObjectId() && api.hasField(args[0], "__py_id"))) {
    func = toPython(api, args[0]);
    if (!func || !PyCallable_Check(func)) {
      Py_XDECREF(func);
      throw std::runtime_error("py.call: value is not a Python callable");
    }
  } else {
    if (args.size() < 2) {
      throw std::runtime_error("py.call(module, function, args...) requires a module and a name");
    }
    first = 2;
    std::string moduleName = api.toString(args[0]);
    module = PyImport_ImportModule(moduleName.c_str());
    if (!module) throwPythonError("py.call: importing '" + moduleName + "'");
    std::string funcName = api.toString(args[1]);
    func = PyObject_GetAttrString(module, funcName.c_str());
    if (!func) {
      Py_DECREF(module);
      PyErr_Clear();
      throw std::runtime_error("py.call: '" + moduleName + "' has no attribute '" + funcName + "'");
    }
    context = "py.call: calling " + moduleName + "." + funcName;
  }

  PyObject *tuple = argsToTuple(api, args, first, "py.call: converting arguments");
  PyObject *result = callPythonObject(func, tuple);
  Py_DECREF(tuple);
  Py_DECREF(func);
  Py_XDECREF(module);

  if (!result) throwPythonError(context);
  Value converted = fromPython(api, result);
  Py_DECREF(result);
  return converted;
}

// py.import(module) -> module object with every public callable
// materialized as a direct field, so `tf.load_model("f.h5")` is a plain
// CALL_METHOD. Submodules (e.g. tf.keras) are objects, not callables - they
// are wrapped opaque, which recursively materializes THEIR methods.
Value pyImport(const VMApi &api, const std::vector<Value> &args) {
  if (args.empty()) throw std::runtime_error("py.import(module) requires a module name");
  PyGuard guard;
  std::string moduleName = api.toString(args[0]);
  PyObject *module = PyImport_ImportModule(moduleName.c_str());
  if (!module) throwPythonError("py.import: importing '" + moduleName + "'");

  static constexpr int kMaxMaterialized = 512;
  Value obj = api.makeObject();
  api.setField(obj, "__py_module", api.makeString(moduleName));

  PyObject *dict = PyModule_GetDict(module); // borrowed
  if (!dict) {
    Py_DECREF(module);
    throw std::runtime_error("py.import: module has no namespace");
  }
  PyObject *keys = PyDict_Keys(dict); // new ref list
  if (!keys) {
    Py_DECREF(module);
    throwPythonError("py.import: listing namespace");
  }
  // retainHandle() takes its OWN strong reference (Py_INCREF), so the
  // reference PyImport_ImportModule() returned must be released here.
  // Leaving it outstanding gave the module one extra reference for the
  // whole process lifetime: it stayed alive past Py_FinalizeEx together
  // with its namespace, and its namespace holds the builtin functions that
  // reference it back.
  const int64_t moduleHandle = retainHandle(module); // keeps the module alive
  Py_DECREF(module);
  Py_ssize_t n = PyList_Size(keys);
  int materialized = 0;
  for (Py_ssize_t i = 0; i < n && materialized < kMaxMaterialized; ++i) {
    PyObject *nameItem = PyList_GetItem(keys, i); // borrowed
    if (!nameItem || !PyUnicode_Check(nameItem)) continue;
    const char *nameC = PyUnicode_AsUTF8(nameItem);
    if (!nameC || nameC[0] == '_') continue;
    PyObject *attr = PyObject_GetAttrString(module, nameC); // new ref
    if (!attr) { PyErr_Clear(); continue; }
    const bool callable = PyCallable_Check(attr);
    if (callable) {
      const int64_t callableId = retainHandle(attr);
      Py_DECREF(attr);
      std::string fnName = nameC;
      std::string regName = "py.mod$" + std::to_string(moduleHandle) + "$" + fnName;
      api.setField(obj, fnName, makeCallableValue(api, regName, callableId,
          [api, moduleHandle, fnName](const std::vector<Value> &cargs) {
        PyGuard guard;
        PyObject *mod = lookupHandle(moduleHandle);
        if (!mod) throw std::runtime_error("py: module handle was released");
        PyObject *func = PyObject_GetAttrString(mod, fnName.c_str());
        if (!func) { PyErr_Clear(); throw std::runtime_error("py: module '" + fnName + "' attribute was removed"); }
        PyObject *tuple = argsToTuple(api, cargs, 0, "py: converting arguments");
        PyObject *result = callPythonObject(func, tuple);
        Py_DECREF(tuple);
        Py_DECREF(func);
        if (!result) throwPythonError("py: calling '" + fnName + "'");
        Value converted = fromPython(api, result);
        Py_DECREF(result);
        return converted;
      }));
      ++materialized;
    } else {
      // Non-callable attribute: classes, submodules, constants. Objects
      // wrap opaque (methods materialized recursively); plain scalars and
      // strings convert directly.
      Value converted = fromPython(api, attr);
      Py_DECREF(attr);
      api.setField(obj, nameC, converted);
      ++materialized;
    }
  }
  Py_DECREF(keys);
  return obj;
}

Value pyGet(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() != 2) throw std::runtime_error("py.get(handle, attribute) requires two arguments");
  PyGuard guard;
  PyObject *target = requireHandle(api, args[0], "py.get");
  std::string attribute = api.toString(args[1]);

  PyObject *value = PyObject_GetAttrString(target, attribute.c_str());
  if (!value) {
    PyErr_Clear();
    throw std::runtime_error("py.get: no attribute '" + attribute + "'");
  }
  Value converted = fromPython(api, value);
  Py_DECREF(value);
  return converted;
}

Value pySet(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() != 3) {
    throw std::runtime_error("py.set(handle, attribute, value) requires three arguments");
  }
  PyGuard guard;
  PyObject *target = requireHandle(api, args[0], "py.set");
  std::string attribute = api.toString(args[1]);

  PyObject *value = toPython(api, args[2]);
  if (!value) throwPythonError("py.set: converting value");

  int rc = PyObject_SetAttrString(target, attribute.c_str(), value);
  Py_DECREF(value);
  if (rc != 0) throwPythonError("py.set: assigning '" + attribute + "'");
  return Value::makeNull();
}

Value pyMethod(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() < 2) {
    throw std::runtime_error("py.method(handle, name, args...) requires a handle and a method name");
  }
  PyGuard guard;
  PyObject *target = requireHandle(api, args[0], "py.method");
  std::string method = api.toString(args[1]);

  PyObject *func = PyObject_GetAttrString(target, method.c_str());
  if (!func) {
    PyErr_Clear();
    throw std::runtime_error("py.method: no method '" + method + "'");
  }

  PyObject *tuple = argsToTuple(api, args, 2, "py.method: converting arguments");
  PyObject *result = callPythonObject(func, tuple);
  Py_DECREF(tuple);
  Py_DECREF(func);

  if (!result) throwPythonError("py.method: calling '" + method + "'");
  Value converted = fromPython(api, result);
  Py_DECREF(result);
  return converted;
}

Value pyRelease(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() != 1) throw std::runtime_error("py.release(handle) requires one argument");
  PyGuard guard;
  const int64_t pyId = requireHandleId(api, args[0]);
  releaseHandle(pyId);
  std::lock_guard<std::mutex> lock(g_handles_mutex);
  for (auto it = g_callable_handles.begin(); it != g_callable_handles.end();) {
    if (it->second == pyId) it = g_callable_handles.erase(it);
    else ++it;
  }
  return Value::makeNull();
}

Value pyHandles(const VMApi &, const std::vector<Value> &) {
  PyGuard guard;
  return Value::makeInt(static_cast<int64_t>(liveHandleCount()));
}

Value pyStr(const VMApi &api, const std::vector<Value> &args) {
  if (args.size() != 1) throw std::runtime_error("py.str(handle) requires one argument");
  PyGuard guard;
  PyObject *target = requireHandle(api, args[0], "py.str");
  PyObject *text = PyObject_Str(target);
  if (!text) throwPythonError("py.str");
  const char *utf8 = PyUnicode_AsUTF8(text);
  std::string result = utf8 ? utf8 : "";
  Py_DECREF(text);
  return api.makeString(result);
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

void registerPythonModule(const VMApi &api) {
  auto reg = [api](const char *name, auto fn) {
    api.registerFunction(name, [api, fn](const std::vector<Value> &args) mutable {
      return fn(api, args);
    });
  };

  reg("py.version", pyVersion);
  reg("py.available", pyAvailable);
  reg("py.run", pyRun);
  reg("py.eval", pyEval);
  reg("py.call", pyCall);
  reg("py.import", pyImport);
  reg("py.get", pyGet);
  reg("py.set", pySet);
  reg("py.method", pyMethod);
  reg("py.release", pyRelease);
  reg("py.handles", pyHandles);
  reg("py.str", pyStr);

  // Expose the bridge as a global OBJECT named "py" (the http/fs pattern):
  // the compile-time known-globals list is derived from setGlobal() sites, so
  // without this the identifier `py` is unresolved at parse time and
  // py.eval(...) never reaches the runtime registration.
  auto pyObj = api.makeObject();
  for (const char *field : {"version", "available", "run", "eval", "call", "import",
                            "get", "set", "method", "release", "handles", "str"}) {
    api.setField(pyObj, field, api.makeFunctionRef(std::string("py.") + field));
  }
  api.setGlobal("py", pyObj);

  havel::debug("python", "CPython bridge registered");
}

}  // namespace
}  // namespace havel::modules::python

HAVEL_MODULE_PLUGIN_EAGER(python, "1.0.0", "CPython bridge (py.*) for calling Python from Havel",
    havel::modules::python::registerPythonModule(*api);
)

#endif  // HAVEL_MODULE_PLUGIN