// Node-API embedding for synchronous calls into a native Wika program.
#include "compile.h"
#include <cmath>
#include <mutex>
#include <node_api.h>

namespace {
std::mutex runtimeMutex;
napi_env owner = nullptr;
bool closed = false;
std::string loadedPath, loadedStd;

napi_value fail(napi_env env, const char* message) {
  napi_throw_error(env, nullptr, message);
  return nullptr;
}

bool stringArg(napi_env env, napi_value value, std::string& result) {
  size_t length;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &length) != napi_ok || !length) return false;
  result.resize(length + 1);
  if (napi_get_value_string_utf8(env, value, result.data(), result.size(), &length) != napi_ok) return false;
  result.resize(length);
  return result.find('\0') == std::string::npos;
}

template<class Call>
bool guardedCall(Call call, std::string& error) {
  jmp_buf jump, *outer = errJmp;
  auto* sink = errSink;
  auto* handler = vm->handler;
  const u32 depth = vm->txn, effect = effEnter();
  errJmp = &jump;
  errSink = &error;
  vm->handler = nullptr;
  bool ok = true;
  if (setjmp(jump)) {
    ok = false;
  } else {
    try { call(); }
    catch (const std::exception& e) { error = e.what(); ok = false; }
  }
  if (!ok) txnUnwind(depth);
  errJmp = outer;
  errSink = sink;
  vm->handler = handler;
  effLeave(effect);
  return ok;
}

void close(void*) {
  std::lock_guard lock(runtimeMutex);
  closed = true;
}

napi_value load(napi_env env, napi_callback_info info) {
  napi_value args[3];
  size_t count = 3;
  std::string path, std, error;
  if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || count != 2 ||
      !stringArg(env, args[0], path) || !stringArg(env, args[1], std))
    return fail(env, "load expects a Wika entry file and a standard library directory");

  std::unique_lock lock(runtimeMutex, std::try_to_lock);
  if (!lock || closed || (owner && owner != env))
    return fail(env, "The native Wika runtime belongs to a single Node environment");
  if (owner) {
    if (loadedPath != path || loadedStd != std) return fail(env, "Only one Wika program can be loaded");
  } else {
    if (napi_add_env_cleanup_hook(env, close, nullptr) != napi_ok)
      return fail(env, "Could not register native Wika cleanup");
    owner = env;
    try {
      stdRoot = canonicalPath(std);
      rtInit();
      auto program = compile(path, false, false);
      if (!program.chunk) return fail(env, "Could not compile the Wika program");
      const bool ok = guardedCall([&] { vmCall(program.chunk); }, error);
      jitRetire((CodeUnit*)program.chunk);
      if (!ok) return fail(env, error.empty() ? "Wika program initialization failed" : error.c_str());
      loadedPath = std::move(path);
      loadedStd = std::move(std);
    } catch (const std::exception& e) {
      return fail(env, e.what());
    }
  }
  napi_value result;
  napi_get_undefined(env, &result);
  return result;
}

napi_value callWithBuffer(napi_env env, napi_callback_info info) {
  napi_value inputs[9];
  size_t count = 9, length;
  void* bytes;
  bool detached;
  std::string name, error;
  if (napi_get_cb_info(env, info, &count, inputs, nullptr, nullptr) != napi_ok ||
      count < 2 || count > 8 || !stringArg(env, inputs[0], name) ||
      napi_get_arraybuffer_info(env, inputs[1], &bytes, &length) != napi_ok ||
      napi_is_detached_arraybuffer(env, inputs[1], &detached) != napi_ok || detached)
    return fail(env, "callWithBuffer expects a function name, a live ArrayBuffer, and up to six numbers");
  V args[8] = {};
  for (size_t i = 2; i < count; ++i) {
    double x;
    if (napi_get_value_double(env, inputs[i], &x) != napi_ok)
      return fail(env, "callWithBuffer scalar arguments must be numbers");
    args[i - 1] = std::isnan(x) ? 0x7ff8000000000000ull : box(x);
  }

  std::unique_lock lock(runtimeMutex, std::try_to_lock);
  if (!lock || closed || owner != env || loadedPath.empty())
    return fail(env, "Load a Wika program in this Node environment before calling it");
  const int sym = symFind(name);
  Global* g = sym < 0 ? nullptr : fnNamed(sym);
  if (!g || !is(box(g->o), K::Fn)) return fail(env, "Wika function not found");
  auto* fn = static_cast<Fn*>(g->o);
  if (fn->rest || static_cast<size_t>(fn->arity) != count - 1)
    return fail(env, "callWithBuffer needs the function's exact number of parameters");

  volatile V loan = NIL;
  V result = NIL;
  const bool ok = guardedCall([&] {
    const V buffer = borrowHostBytes(static_cast<uint8_t*>(bytes), length);
    loan = buffer;
    args[0] = buffer;
    result = vmEnter(fn->code, args);
  }, error);
  if (loan != NIL) releaseHostBytes(loan);
  if (!ok) return fail(env, error.empty() ? "Wika call failed" : error.c_str());
  if (!isNum(result)) return fail(env, "callWithBuffer requires a numeric result");
  napi_value number;
  napi_create_double(env, num(result), &number);
  return number;
}
}  // namespace

NAPI_MODULE_INIT() {
  const napi_property_descriptor methods[] = {
    {"load", nullptr, load},
    {"callWithBuffer", nullptr, callWithBuffer},
  };
  if (napi_define_properties(env, exports, 2, methods) != napi_ok)
    return fail(env, "Could not expose native Wika functions");
  return exports;
}
