/*
 * kwx_ts — QuickJS runtime host implementation (Phase 1/4).
 *
 * Creates a runtime with an 8 MiB stack, a context, the `kwxHost` global object
 * carrying `__kwx_print` plus the generated kwxFFI thunks and the hand-written
 * host helpers, and evaluates the embedded `runtime/host_runtime.js` (which
 * installs `console` and `TextEncoder`) before loading the entry module through
 * the JS global `__kwx_run_main`.
 */

#include "quickjs_host.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include "kwxapp_host.h"
#include "runtime_bindings.h"

/* Embedded runtime/host_runtime.js, produced by kwx_ts_embed_file(). These
 * have external linkage and are defined in the generated embedding translation
 * unit, so they must stay outside the anonymous namespace. */
extern const char kwx_host_runtime[];
extern const unsigned int kwx_host_runtime_len;

namespace {
constexpr std::int64_t KWX_MAX_STACK_SIZE = 8LL * 1024LL * 1024LL;

JSRuntime *kwx_g_runtime = nullptr;
JSContext *kwx_g_context = nullptr;

// One exclusive lock for the whole runtime; see KwxRuntimeGuard in
// quickjs_host.h. std::recursive_mutex is constant-initialized, so it is usable
// regardless of static initialization order.
std::recursive_mutex kwx_g_runtime_mutex;

// Recursion depth of guards that currently hold the lock on this thread (0 while
// every held level has been released for a park). The runtime entry is usually
// nested -- eval_file -> JS -> thunk -> JS -> wait -- so a park must release ALL
// held levels, not just its own; otherwise the outer frame keeps the lock and the
// thread it is waiting for can never enter the runtime. `held_depth_` on the
// guard lets Resume() restore exactly the levels it released.
thread_local int kwx_t_depth = 0;

// The thread whose stack the runtime's overflow guard was sampled from.
// QuickJS tests `frame_pointer - stack_size < stack_limit`, where stack_top is
// captured on the thread that created the runtime. A worker thread whose frame
// sits at a very different address is then misjudged as overflowing -- this is
// the source of the "Maximum call stack size exceeded" that appeared when two
// bodies ran at once. Re-anchoring is safe only while the runtime is held
// exclusively, which KwxRuntimeGuard guarantees.
std::thread::id kwx_g_stack_top_thread;
std::vector<std::string> kwx_g_args;
int kwx_g_exit_code = 0;
bool kwx_g_exit_requested = false;

void KwxTraceMark(const char *label);

// Re-sample rt->stack_top when the calling thread differs from the one the last
// sample came from (see kwx_g_stack_top_thread).
void KwxAnchorStackTop() {
  if (kwx_g_runtime == nullptr) {
    return;
  }

  const std::thread::id current_thread = std::this_thread::get_id();
  if (current_thread == kwx_g_stack_top_thread) {
    return;
  }

  JS_UpdateStackTop(kwx_g_runtime);
  kwx_g_stack_top_thread = current_thread;
}

/* __kwx_trace(label) — emit a startup timing mark; a no-op unless tracing is
 * enabled. Frees every value it creates. */
JSValue kwx_js_trace(JSContext *ctx, JSValueConst /*this_val*/, int argc,
                     JSValueConst *argv) {
  if (argc < 1) {
    return JS_UNDEFINED;
  }

  const char *label = JS_ToCString(ctx, argv[0]);
  if (label == nullptr) {
    return JS_EXCEPTION;
  }

  KwxTraceMark(label);
  JS_FreeCString(ctx, label);
  return JS_UNDEFINED;
}

/* __kwx_print(stream, text) — stdout when stream is 0, stderr otherwise. */
JSValue kwx_js_print(JSContext *ctx, JSValueConst /*this_val*/, int argc,
                     JSValueConst *argv) {
  std::int32_t stream = 0;
  if (argc > 0) {
    std::ignore = JS_ToInt32(ctx, &stream, argv[0]);
  }

  const char *text = nullptr;
  if (argc > 1) {
    text = JS_ToCString(ctx, argv[1]);
  }

  const char *actual_text = (text != nullptr) ? text : "";
  std::FILE *target_stream = (stream == 0) ? stdout : stderr;
  std::fputs(actual_text, target_stream);
  std::fputc('\n', target_stream);
  std::fflush(target_stream);

  if (text != nullptr) {
    JS_FreeCString(ctx, text);
  }

  return JS_UNDEFINED;
}

/* Print the pending exception text plus its `stack` property to stderr. */
void kwx_report_exception(JSContext *ctx) {
  JSValue exception = JS_GetException(ctx);

  const char *message = JS_ToCString(ctx, exception);
  if (message != nullptr) {
    std::fprintf(stderr, "[kwx_ts] Uncaught %s\n", message);
    JS_FreeCString(ctx, message);
  }

  if (JS_IsObject(exception)) {
    JSValue stack = JS_GetPropertyStr(ctx, exception, "stack");
    if (!JS_IsUndefined(stack) && !JS_IsNull(stack)) {
      const char *stack_text = JS_ToCString(ctx, stack);
      if (stack_text != nullptr) {
        std::fprintf(stderr, "%s\n", stack_text);
        JS_FreeCString(ctx, stack_text);
      }
    }
    JS_FreeValue(ctx, stack);
  }

  JS_FreeValue(ctx, exception);
}

/* Evaluate a global-scope script; report and return false on failure. */
bool kwx_evaluate_global(const char *source, std::size_t length,
                         const char *name) {
  JSValue result =
      JS_Eval(kwx_g_context, source, length, name, JS_EVAL_TYPE_GLOBAL);
  const bool script_ok = !JS_IsException(result);
  JS_FreeValue(kwx_g_context, result);
  if (!script_ok) {
    kwx_report_exception(kwx_g_context);
  }
  return script_ok;
}

/* Evaluate precompiled QuickJS bytecode. JS_ReadObject validates the bytecode
 * version and checksum, so bytecode generated by a different QuickJS build
 * fails loudly instead of misbehaving. */
bool kwx_evaluate_bytecode(const std::uint8_t *bytecode,
                           std::uint32_t bytecode_size, const char *name) {
  JSValue compiled = JS_ReadObject(kwx_g_context, bytecode,
                                   static_cast<std::size_t>(bytecode_size),
                                   JS_READ_OBJ_BYTECODE);
  if (JS_IsException(compiled)) {
    kwx_report_exception(kwx_g_context);
    return false;
  }

  // JS_EvalFunction takes ownership of the compiled function object.
  JSValue result = JS_EvalFunction(kwx_g_context, compiled);
  const bool script_ok = !JS_IsException(result);
  JS_FreeValue(kwx_g_context, result);
  if (!script_ok) {
    std::fprintf(stderr, "[kwx_ts] Failed to evaluate bytecode '%s'\n", name);
    kwx_report_exception(kwx_g_context);
  }
  return script_ok;
}

/* True when KWX_TS_TRACE is set to a non-empty value. Resolved once; the
 * disabled path must stay clock- and allocation-free. */
bool kwx_trace_enabled() {
  static const bool trace_enabled = [] {
    const char *trace_value = std::getenv("KWX_TS_TRACE");
    return trace_value != nullptr && trace_value[0] != '\0';
  }();
  return trace_enabled;
}

#if defined(_WIN32)
/* FILETIME counts 100-nanosecond intervals since 1601-01-01 (UTC). */
[[nodiscard]] std::uint64_t KwxFileTimeTo100ns(const FILETIME &file_time) {
  return (static_cast<std::uint64_t>(file_time.dwHighDateTime) << 32U) |
         static_cast<std::uint64_t>(file_time.dwLowDateTime);
}
#endif

/* Emit one `[kwx-trace] <ms> ms  <label>` line to stderr when tracing is on.
 * The first call establishes the time origin (process/runtime init start). */
void KwxTraceMark(const char *label) {
  if (!kwx_trace_enabled()) {
    return;
  }

  static const std::chrono::steady_clock::time_point trace_start =
      std::chrono::steady_clock::now();
  const std::chrono::steady_clock::time_point trace_now =
      std::chrono::steady_clock::now();
  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(trace_now - trace_start)
          .count();
  std::fprintf(stderr, "[kwx-trace] %9.2f ms  %s\n", elapsed_ms, label);
  std::fflush(stderr);
}

} // namespace

KwxRuntimeGuard::KwxRuntimeGuard() {
  kwx_g_runtime_mutex.lock();
  ++kwx_t_depth;
  KwxAnchorStackTop();
}

KwxRuntimeGuard::~KwxRuntimeGuard() {
  if (suspended_depth_ != 0) {
    // An exception unwound through the blocking call without Resume(). Take the
    // released levels back so the accounting below stays balanced.
    for (int level = 0; level < suspended_depth_; ++level) {
      kwx_g_runtime_mutex.lock();
    }
    kwx_t_depth = suspended_depth_;
    suspended_depth_ = 0;
    KwxAnchorStackTop();
  }
  --kwx_t_depth;
  kwx_g_runtime_mutex.unlock();
}

bool KwxRuntimeGuard::SuspendIfBlocking() const {
  if (suspended_depth_ != 0 || kwx_t_depth <= 0) {
    return false;
  }

  // std::recursive_mutex exposes no "release every held level" call, so unlock
  // once per level this thread currently holds and remember the count. The park
  // that follows makes no runtime call, so nothing else observes a half state.
  const int held_depth = kwx_t_depth;
  for (int level = 0; level < held_depth; ++level) {
    kwx_g_runtime_mutex.unlock();
  }
  kwx_t_depth = 0;
  suspended_depth_ = held_depth;
  return true;
}

void KwxRuntimeGuard::Resume() const {
  if (suspended_depth_ == 0) {
    return;
  }

  for (int level = 0; level < suspended_depth_; ++level) {
    kwx_g_runtime_mutex.lock();
  }
  kwx_t_depth = suspended_depth_;
  suspended_depth_ = 0;
  // The thread was inside wxWidgets while the lock was released, so its stack is
  // not where it was; the overflow limit has to be re-sampled.
  KwxAnchorStackTop();
}

/* Post-dispatch drain. The kwxFFI bridge calls this after every dispatched wx
 * event and after every pending-event drain, so pending QuickJS jobs (promises
 * and microtasks) make progress while the GUI event loop is running. The
 * bridge skips the hook while no GUI application exists, so a console run
 * never enters it. */
static void kwx_drain_hook([[maybe_unused]] void *data) { kwx_host_drain_jobs(); }

void kwx_trace_mark(const char *label) { KwxTraceMark(label); }

void kwx_trace_process_start() {
#if defined(_WIN32)
  if (!kwx_trace_enabled()) {
    return;
  }

  FILETIME creation_time{};
  FILETIME exit_time{};
  FILETIME kernel_time{};
  FILETIME user_time{};
  FILETIME now_time{};
  if (GetProcessTimes(GetCurrentProcess(), &creation_time, &exit_time,
                      &kernel_time, &user_time) == 0) {
    return;
  }
  GetSystemTimeAsFileTime(&now_time);

  const std::uint64_t creation_100ns = KwxFileTimeTo100ns(creation_time);
  const std::uint64_t now_100ns = KwxFileTimeTo100ns(now_time);
  const double elapsed_ms =
      static_cast<double>(now_100ns - creation_100ns) / 10000.0;
  std::fprintf(stderr, "[kwx-trace] %9.2f ms  pre-main\n", elapsed_ms);
  std::fflush(stderr);
#endif
}

bool kwx_runtime_init() {
  const KwxRuntimeGuard guard;

  if (kwx_g_context != nullptr) {
    return true;
  }

  kwx_g_runtime = JS_NewRuntime();
  if (kwx_g_runtime == nullptr) {
    std::fprintf(stderr, "[kwx_ts] Failed to create QuickJS runtime\n");
    return false;
  }

  KwxTraceMark("runtime-created");

  JS_SetMaxStackSize(kwx_g_runtime, KWX_MAX_STACK_SIZE);
  // JS_NewRuntime() sampled this thread's stack; record it so the first entry
  // from another thread knows to re-anchor.
  kwx_g_stack_top_thread = std::this_thread::get_id();

  kwx_g_context = JS_NewContext(kwx_g_runtime);
  if (kwx_g_context == nullptr) {
    std::fprintf(stderr, "[kwx_ts] Failed to create QuickJS context\n");
    JS_FreeRuntime(kwx_g_runtime);
    kwx_g_runtime = nullptr;
    return false;
  }

  KwxTraceMark("context-created");

  JSValue global_object = JS_GetGlobalObject(kwx_g_context);

  JSValue native_object = JS_NewObject(kwx_g_context);
  JSValue print_function =
      JS_NewCFunction(kwx_g_context, kwx_js_print, "__kwx_print", 2);
  JS_SetPropertyStr(kwx_g_context, native_object, "__kwx_print",
                    print_function);

  JSValue trace_function =
      JS_NewCFunction(kwx_g_context, kwx_js_trace, "__kwx_trace", 1);
  JS_SetPropertyStr(kwx_g_context, native_object, "__kwx_trace",
                    trace_function);

  KwxTraceMark("native-object-created");

  // Let the active phase mount its native bindings on the same object before it
  // is handed to the global scope (Phase 2: spike bindings).
  kwx_host_register_bindings(kwx_g_context, native_object);

  KwxTraceMark("bindings-registered");

  JS_SetPropertyStr(kwx_g_context, global_object, "kwxHost", native_object);

  JS_FreeValue(kwx_g_context, global_object);

  // The host runtime (runtime/host_runtime.js) is embedded in the executable
  // and evaluated once, after the native object is published and before any
  // user module loads.
  const bool host_runtime_ok = kwx_evaluate_global(
      kwx_host_runtime, static_cast<std::size_t>(kwx_host_runtime_len),
      "<kwx_host_runtime>");
  KwxTraceMark("host-runtime-evaluated");
  if (!host_runtime_ok) {
    kwx_runtime_shutdown();
    return false;
  }

  // Drive the job pump from the bridge: its wxApp subclass invokes the hook
  // after every dispatched event and every pending-event drain. It is a no-op
  // while no GUI application exists, so a console run is unaffected.
  kwxApp_SetPostDispatchHook(kwx_drain_hook, nullptr);

  return true;
}

void kwx_runtime_shutdown() {
  const KwxRuntimeGuard guard;

  // Detach the bridge hook before the context it drains is destroyed.
  kwxApp_ClearPostDispatchHook();

  if (kwx_g_context != nullptr) {
    // Release the callback slots while the context is still alive.
    kwx_host_release_callbacks(kwx_g_context);
    JS_FreeContext(kwx_g_context);
    kwx_g_context = nullptr;
  }

  if (kwx_g_runtime != nullptr) {
    JS_FreeRuntime(kwx_g_runtime);
    kwx_g_runtime = nullptr;
    kwx_g_stack_top_thread = std::thread::id();
  }
}

JSContext *kwx_runtime_context() { return kwx_g_context; }

JSRuntime *kwx_runtime_jsruntime() { return kwx_g_runtime; }

void kwx_host_drain_jobs() {
  const KwxRuntimeGuard guard;

  if (kwx_g_runtime == nullptr) {
    return;
  }

  JSContext *job_context = nullptr;
  int status = 0;
  do {
    status = JS_ExecutePendingJob(kwx_g_runtime, &job_context);
  } while (status > 0);

  if (status < 0 && job_context != nullptr) {
    kwx_report_exception(job_context);
  }
}

bool kwx_runtime_eval_file(const std::string &path, int &exit_code) {
  // The module body and main() are JS, so this entry must be serialized like any
  // other. It stays held across `run()` only until the run() thunk itself calls
  // SuspendIfBlocking() (see KWX_BLOCKING_ENTRIES in gen_bindings.cpp), which is
  // what lets worker bodies execute while the GUI thread is parked in the loop.
  const KwxRuntimeGuard guard;

  KwxTraceMark("run-main-begin");

  exit_code = 0;

  if (kwx_g_context == nullptr) {
    std::fprintf(stderr, "[kwx_ts] Runtime is not initialized\n");
    exit_code = 1;
    return false;
  }

  // The host runtime owns module loading: hand the entry path to
  // __kwx_run_main(), which resolves and evaluates it through the
  // CommonJS-style loader.
  JSValue global_object = JS_GetGlobalObject(kwx_g_context);
  JSValue run_main =
      JS_GetPropertyStr(kwx_g_context, global_object, "__kwx_run_main");
  JS_FreeValue(kwx_g_context, global_object);

  if (!JS_IsFunction(kwx_g_context, run_main)) {
    JS_FreeValue(kwx_g_context, run_main);
    std::fprintf(stderr, "[kwx_ts] __kwx_run_main is unavailable\n");
    exit_code = 1;
    return false;
  }

  JSValue path_value = JS_NewString(kwx_g_context, path.c_str());
  JSValue result =
      JS_Call(kwx_g_context, run_main, JS_UNDEFINED, 1, &path_value);
  KwxTraceMark("run-main-end");
  JS_FreeValue(kwx_g_context, path_value);
  JS_FreeValue(kwx_g_context, run_main);

  const bool eval_ok = !JS_IsException(result);
  JS_FreeValue(kwx_g_context, result);

  if (!eval_ok) {
    if (kwx_host_consume_exit_exception(kwx_g_context)) {
      exit_code = kwx_g_exit_code;
      kwx_host_drain_jobs();
      return true;
    }
    kwx_report_exception(kwx_g_context);
    exit_code = 1;
    return false;
  }

  kwx_host_drain_jobs();
  exit_code = kwx_g_exit_requested ? kwx_g_exit_code : 0;
  return true;
}

void kwx_runtime_set_args(const std::vector<std::string> &args) {
  kwx_g_args = args;
}

const std::vector<std::string> &kwx_runtime_arguments() { return kwx_g_args; }

void kwx_runtime_set_exit_code(int code) {
  // First request wins. A handler's exit(N) is consumed and the event loop
  // unwinds, but the entry module keeps running: its trailing exit(main()) then
  // reports main()'s return value. Overwriting would replace N with that value
  // (usually 0), so the first, deliberate request is the one that counts.
  if (kwx_g_exit_requested) {
    return;
  }
  kwx_g_exit_code = code;
  kwx_g_exit_requested = true;
}

int kwx_runtime_exit_code() { return kwx_g_exit_code; }

bool kwx_host_consume_exit_exception(JSContext *ctx) {
  JSValue exception = JS_GetException(ctx);
  bool is_exit = false;
  if (JS_IsObject(exception)) {
    JSValue flag = JS_GetPropertyStr(ctx, exception, "__kwx_exit");
    if (JS_ToBool(ctx, flag) > 0) {
      is_exit = true;
      // The sentinel may omit `code` (a hand-built sentinel, or an older
      // kwx_platform build). Only overwrite the code already recorded by
      // __kwx_set_exit_code() when the exception actually carries a number;
      // JS_ToInt32 on undefined would write 0 and clobber a real exit code.
      JSValue code = JS_GetPropertyStr(ctx, exception, "code");
      if (JS_IsNumber(code)) {
        std::int32_t value = 0;
        std::ignore = JS_ToInt32(ctx, &value, code);
        kwx_runtime_set_exit_code(value);
      }
      JS_FreeValue(ctx, code);
    }
    JS_FreeValue(ctx, flag);
  }

  if (!is_exit) {
    // Not the exit sentinel: restore the exception so the caller can report it.
    JS_Throw(ctx, exception);
    return false;
  }

  JS_FreeValue(ctx, exception);
  return true;
}

void kwx_host_release_callbacks(JSContext *ctx) {
  kwx_runtime_release_callbacks(ctx);
}

void kwx_host_report_exception(JSContext *ctx) {
  if (ctx != nullptr) {
    kwx_report_exception(ctx);
  }
}
