/*
 * kwx_ts — QuickJS runtime host.
 *
 * Owns the JSRuntime/JSContext lifecycle, the `kwxHost` global object, and the
 * `console` prelude. The runtime plumbing and native print bridge are owned
 * here; the generated bindings and hand-written helpers are registered on the
 * same `kwxHost` object.
 */

#ifndef KWX_TS_QUICKJS_HOST_H
#define KWX_TS_QUICKJS_HOST_H

#include <string>
#include <vector>

#include "quickjs.h"

// Create the runtime, context, native object, and console prelude.
// Returns false if the runtime or context could not be created.
bool kwx_runtime_init();

// Tear down the context and runtime. Safe to call when not initialized.
void kwx_runtime_shutdown();

// Serializes every entry into the QuickJS runtime.
//
// QuickJS reference counts are plain integers and the runtime keeps mutable
// state (the atom table, the GC object lists, `current_exception`, the stack
// limit) that assumes one thread at a time, so two threads may never be
// executing JS simultaneously. This guard therefore covers the whole entry --
// the marshalling, the JS_Call, and the native calls the script makes -- because
// the runtime is touched across all of it.
//
// It is recursive on purpose: script -> native hook -> script is the same
// thread re-entering the runtime, and a plain mutex would deadlock there.
//
// The event loop is entered from script (`run()`), so a naive whole-entry lock
// would be held by the GUI thread for the rest of the process and no worker could
// ever run. `SuspendIfBlocking()` releases the lock for exactly the calls that
// park the thread until another thread makes progress -- the event loop, a modal
// dialog's loop, a join/wait -- and `Resume()` takes it back when the call
// returns. That is sound because a thread parked in such a call makes no runtime
// call at all until it returns, and its live JS values are kept alive by their own
// non-zero reference counts (QuickJS cycle collection only decrements edges
// between heap objects, never a running frame's stack-held values).
//
// Trade-off (deliberate, see the report): a worker body that blocks while it
// holds the lock -- wxThread_Sleep, a semaphore wait -- keeps it for that whole
// duration, so the GUI thread's own script entries (event handlers, the
// post-dispatch job drain) wait for it and the window does not repaint until the
// body yields. Bodies still all complete, one slice at a time.
class KwxRuntimeGuard
{
public:
    KwxRuntimeGuard();
    ~KwxRuntimeGuard();

    KwxRuntimeGuard(const KwxRuntimeGuard &) = delete;
    KwxRuntimeGuard &operator=(const KwxRuntimeGuard &) = delete;
    KwxRuntimeGuard(KwxRuntimeGuard &&) = delete;
    KwxRuntimeGuard &operator=(KwxRuntimeGuard &&) = delete;

    // Release every lock level this thread holds for a native call that parks the
    // thread until another thread makes progress (`run()`, a modal dialog, a
    // join/wait). Returns true when the lock was actually released, so the caller
    // MUST call Resume() after the call returns. All held levels are released,
    // not just this one: a runtime entry is normally nested
    // (eval_file -> JS -> thunk -> JS -> wait), and leaving an outer level held
    // would keep the very thread being waited for out of the runtime.
    //
    // Only the generated thunks for known blocking entries call this; see
    // KWX_BLOCKING_ENTRIES in kwxts/tools/gen_bindings.cpp. It must never be used
    // around an ordinary native call that returns on its own (a sleep, a progress
    // update): there the thread still owns JS state, and letting another thread
    // into the runtime is exactly the UB this guard prevents.
    [[nodiscard]] bool SuspendIfBlocking() const;

    // Take the lock back after SuspendIfBlocking() returned true.
    void Resume() const;

private:
    // Number of lock levels this guard released for a park; 0 while it holds them.
    mutable int suspended_depth_ = 0;
};

// The active context, or nullptr when the runtime is not initialized.
// The caller must already hold a KwxRuntimeGuard to use the result.
JSContext *kwx_runtime_context();

// The active runtime, or nullptr when the runtime is not initialized.
// The caller must already hold a KwxRuntimeGuard to use the result.
JSRuntime *kwx_runtime_jsruntime();

// Drain all pending JS jobs (promises / module evaluation) to completion.
void kwx_host_drain_jobs();

// Read, evaluate, and drain `path` as a global-scope script.
// Returns false on any failure; `exit_code` receives the process exit code.
// The embedded host runtime is installed and `__kwx_run_main(path)` is invoked
// instead of evaluating the entry directly, so modules load through the loader.
bool kwx_runtime_eval_file(const std::string &path, int &exit_code);

// Record the full argv (program name included) for the runtime to expose later.
void kwx_runtime_set_args(const std::vector<std::string> &args);

// The full argv recorded by kwx_runtime_set_args().
const std::vector<std::string> &kwx_runtime_arguments();

// Record the process exit code requested by JS (kwx/platform exit() /
// __kwx_set_exit_code).
void kwx_runtime_set_exit_code(int code);

// The last exit code recorded by JS; 0 when none was requested.
int kwx_runtime_exit_code();

// Emit a startup timing mark to stderr when KWX_TS_TRACE is set (a no-op
// otherwise). Used by the entry point to bracket process startup.
void kwx_trace_mark(const char *label);

// Emit the `pre-main` trace mark, measuring process creation to entry into
// main(). A no-op unless KWX_TS_TRACE is enabled; on non-Windows platforms it
// is always a no-op. Called as the first statement of main().
void kwx_trace_process_start();

// If the pending exception is the platform exit() sentinel, consume it, record
// its exit code, and return true. Otherwise leave the exception pending and
// return false; the caller must then report it.
bool kwx_host_consume_exit_exception(JSContext *ctx);

// Release every native callback slot while the context is still alive.
// Called from kwx_runtime_shutdown() before the context is freed.
void kwx_host_release_callbacks(JSContext *ctx);

// Extension hook: register additional native functions on the `kwxHost` global
// object. Called once from kwx_runtime_init(), after `__kwx_print` has been
// installed but before the object is published to the global scope.
// Implemented by runtime_bindings.cpp: it registers the generated kwxFFI thunks
// plus the hand-written helpers.
void kwx_host_register_bindings(JSContext *ctx, JSValue native_object);

// Print the pending JS exception (message + `stack` property) to stderr.
void kwx_host_report_exception(JSContext *ctx);

#endif // KWX_TS_QUICKJS_HOST_H
