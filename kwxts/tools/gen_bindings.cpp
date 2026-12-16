/*
 * kwx_ts — build-time binding generator.
 *
 * Parses the FFI declaration corpus (`wx/kwx_ffi_gen.ts` and `src/kwxApp.ts`)
 * and emits `bindings_gen.h` / `bindings_gen.cpp` into the build directory.
 * Each parsed symbol becomes one QuickJS C function, but no thunk is created at
 * startup: kwx_register_generated_bindings() only mounts a resolver, and a
 * thunk is created the first time the corpus asks for it.
 *
 * It also parses the generated hook shape table (`wx/kwx_hook_shapes_gen.ts`)
 * and emits `kwx_hook_thunks_gen.h` / `.cpp`: one native thunk per
 * (shape, callback slot), each declared with the shape's real C parameter
 * spellings. The runtime installs a scripted callback as one of those thunks, so
 * the ABI a hook is called with is a generated fact instead of a hand-written
 * allow-list.
 *
 * This tool runs at build time only; it never ships with the executable and
 * needs no Node, npm, or Python.
 *
 * Usage: kwx_binding_gen <kwx_ffi_gen.ts> <kwxApp.ts> <output_dir> <kwx_hook_shapes_gen.ts>
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace
{

    // A single parsed declaration: its name, its FFI parameter types in order, and
    // its FFI result type.
    struct Symbol
    {
        std::string name;
        std::vector<std::string> parameters;
        std::string result;
        // kwxApp_* entry points are declared with native C types by kwxapp_host.h.
        // Their FFI-typed prototypes must not be emitted as well, or the two
        // declarations conflict in the generated translation unit.
        bool from_host_app = false;
    };

    // Collapse every run of whitespace (including newlines) to a single space so
    // multi-line and single-line entries share one shape.
    std::string NormalizeWhitespace(const std::string& text)
    {
        std::string normalized;
        normalized.reserve(text.size());
        bool in_whitespace = false;
        for (const char character: text)
        {
            const bool is_whitespace =
                (character == ' ' || character == '\t' || character == '\r' || character == '\n');
            if (is_whitespace)
            {
                if (!in_whitespace)
                {
                    normalized.push_back(' ');
                    in_whitespace = true;
                }
            }
            else
            {
                normalized.push_back(character);
                in_whitespace = false;
            }
        }
        return normalized;
    }

    bool ReadFile(const std::string& path, std::string& out_text)
    {
        std::ifstream input(path, std::ios::binary);
        if (!input.is_open())
        {
            return false;
        }
        out_text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        return true;
    }

    std::set<std::string> ParamTypes()
    {
        return { "pointer", "function", "i32",    "u32",     "u8",  "usize",
                 "i64",     "u64",      "c_long", "c_ulong", "f32", "f64" };
    }

    bool IsKnownParamType(const std::string& type)
    {
        static const std::set<std::string> types = ParamTypes();
        return types.contains(type);
    }

    bool IsKnownResultType(const std::string& type)
    {
        return type == "void" || IsKnownParamType(type);
    }

    std::vector<std::string> ExtractParameters(const std::string& raw_parameters)
    {
        std::vector<std::string> parameters;
        static const std::regex quoted(R"rx("([^"]*)")rx");
        std::sregex_iterator iterator(raw_parameters.begin(), raw_parameters.end(), quoted);
        const std::sregex_iterator end_iterator;
        for (; iterator != end_iterator; ++iterator)
        {
            parameters.push_back((*iterator)[1].str());
        }
        return parameters;
    }

    // Parse every `<identifier>: { parameters: [ ... ], result: "<type>" }` entry.
    bool ParseSymbols(const std::string& path, std::vector<Symbol>& out_symbols, bool from_host_app)
    {
        std::string text;
        if (!ReadFile(path, text))
        {
            std::cerr << "gen_bindings: cannot read " << path << "\n";
            return false;
        }

        const std::string normalized = NormalizeWhitespace(text);
        // clang-format off
  static const std::regex entry(
      R"rx(([A-Za-z_][A-Za-z0-9_]*)\s*:\s*\{\s*parameters\s*:\s*\[([^\]]*)\]\s*,?\s*result\s*:\s*"([^"]*)"\s*,?\s*\})rx");
        // clang-format on

        std::sregex_iterator iterator(normalized.begin(), normalized.end(), entry);
        const std::sregex_iterator end_iterator;
        for (; iterator != end_iterator; ++iterator)
        {
            Symbol symbol;
            symbol.name = (*iterator)[1].str();
            symbol.parameters = ExtractParameters((*iterator)[2].str());
            symbol.result = (*iterator)[3].str();
            symbol.from_host_app = from_host_app;

            for (const std::string& parameter: symbol.parameters)
            {
                if (!IsKnownParamType(parameter))
                {
                    std::cerr << "gen_bindings: unknown parameter type \"" << parameter << "\" for "
                              << symbol.name << " in " << path << "\n";
                    return false;
                }
            }
            if (!IsKnownResultType(symbol.result))
            {
                std::cerr << "gen_bindings: unknown result type \"" << symbol.result << "\" for "
                          << symbol.name << " in " << path << "\n";
                return false;
            }
            out_symbols.push_back(symbol);
        }

        if (out_symbols.empty())
        {
            std::cerr << "gen_bindings: no symbols parsed from " << path << "\n";
            return false;
        }
        return true;
    }

    // ------------------------------------------------------- hook shapes ---

    // One distinct hook shape from wx/kwx_hook_shapes_gen.ts. The C spellings are
    // authoritative: a thunk is declared with them, so `long` keeps its 32-bit
    // Win64 width and `size_t` its 64-bit width. `c_result` is never marshalled —
    // every thunk dispatches a void handler and returns the neutral "no callback
    // answered" value, because a hook that must produce a value publishes it with
    // its Set<Hook>Result member before the handler returns.
    struct HookShape
    {
        std::string id;
        std::string c_result;
        std::vector<std::string> c_parameters;
    };

    // A hook parameter crosses the ABI with this exact C spelling, and the
    // spelling is what the thunk is declared with: `long` keeps its 32-bit
    // Win64 width and `size_t` its 64-bit width. A thunk of a different width is
    // undefined behaviour, not a lossy conversion.
    bool IsPointerSpelling(const std::string& spelling)
    {
        return !spelling.empty() && spelling.back() == '*';
    }

    // The neutral result a thunk returns. A value-returning hook reads this only
    // when no result is published, and the documented convention is that an
    // unanswered hook keeps the base answer (0 / nullptr). Declaring the real
    // result type is what makes the call well defined: a thunk declared `void`
    // and called through an `int (*)(...)` pointer leaves the caller reading an
    // undefined register.
    bool AppendNeutralResult(const std::string& c_result, std::ostream& out)
    {
        if (c_result == "void")
        {
            return true;
        }
        if (IsPointerSpelling(c_result))
        {
            out << "nullptr";
            return true;
        }
        if (c_result == "int" || c_result == "unsigned" || c_result == "long" ||
            c_result == "int64_t" || c_result == "uint64_t" || c_result == "intptr_t" ||
            c_result == "uintptr_t" || c_result == "size_t")
        {
            out << '0';
            return true;
        }
        if (c_result == "double" || c_result == "float")
        {
            out << "0.0";
            return true;
        }
        return false;
    }

    // The ret_* converter in kwx_js_marshal.h that turns one native argument
    // into a JSValue of the matching width; empty for a spelling the runtime
    // cannot express, which the caller reports instead of dropping silently.
    std::string HookArgumentToJs(const std::string& spelling, const std::string& argument)
    {
        if (IsPointerSpelling(spelling))
        {
            return "ret_ptr(ctx, " + argument + ")";
        }
        if (spelling == "int")
        {
            return "ret_i32(ctx, " + argument + ")";
        }
        if (spelling == "bool")
        {
            return "ret_i32(ctx, (" + argument + " ? 1 : 0))";
        }
        if (spelling == "unsigned")
        {
            return "ret_u32(ctx, " + argument + ")";
        }
        if (spelling == "long" || spelling == "int64_t" || spelling == "intptr_t")
        {
            return "ret_i64(ctx, " + argument + ")";
        }
        if (spelling == "uint64_t")
        {
            return "ret_u64(ctx, " + argument + ")";
        }
        if (spelling == "size_t" || spelling == "uintptr_t")
        {
            return "ret_usize(ctx, " + argument + ")";
        }
        if (spelling == "double")
        {
            return "ret_f64(ctx, " + argument + ")";
        }
        if (spelling == "float")
        {
            return "ret_f32(ctx, " + argument + ")";
        }
        return {};
    }

    // Parse every `"<id>": { cResult: "...", cParameters: [ ... ] }` record.
    bool ParseHookShapes(const std::string& path, std::vector<HookShape>& out_shapes)
    {
        std::string text;
        if (!ReadFile(path, text))
        {
            std::cerr << "gen_bindings: cannot read " << path << "\n";
            return false;
        }

        const std::string normalized = NormalizeWhitespace(text);
        // clang-format off
  static const std::regex shape(
      R"rx("([^"]+)"\s*:\s*\{\s*cResult\s*:\s*"([^"]*)"\s*,\s*cParameters\s*:\s*\[([^\]]*)\]\s*\})rx");
        // clang-format on

        std::set<std::string> seen;
        std::sregex_iterator iterator(normalized.begin(), normalized.end(), shape);
        const std::sregex_iterator end_iterator;
        for (; iterator != end_iterator; ++iterator)
        {
            HookShape hook_shape;
            hook_shape.id = (*iterator)[1].str();
            hook_shape.c_result = (*iterator)[2].str();
            hook_shape.c_parameters = ExtractParameters((*iterator)[3].str());

            if (!seen.insert(hook_shape.id).second)
            {
                std::cerr << "gen_bindings: duplicate hook shape " << hook_shape.id << " in "
                          << path << "\n";
                return false;
            }
            {
                std::ostringstream neutral;
                if (!AppendNeutralResult(hook_shape.c_result, neutral))
                {
                    std::cerr << "gen_bindings: unknown hook result spelling \""
                              << hook_shape.c_result << "\" in shape " << hook_shape.id << " ("
                              << path << ")\n";
                    return false;
                }
            }
            for (const std::string& spelling: hook_shape.c_parameters)
            {
                if (HookArgumentToJs(spelling, "argument").empty())
                {
                    std::cerr << "gen_bindings: unknown hook parameter spelling \"" << spelling
                              << "\" in shape " << hook_shape.id << " (" << path << ")\n";
                    return false;
                }
            }
            out_shapes.push_back(hook_shape);
        }

        if (out_shapes.empty())
        {
            std::cerr << "gen_bindings: no hook shapes parsed from " << path << "\n";
            return false;
        }
        return true;
    }

    const char* ParameterCType(const std::string& type)
    {
        if (type == "pointer" || type == "function")
        {
            return "void *";
        }
        if (type == "i32")
        {
            return "std::int32_t ";
        }
        if (type == "u32")
        {
            return "std::uint32_t ";
        }
        if (type == "u8")
        {
            return "std::uint8_t ";
        }
        if (type == "usize")
        {
            return "std::size_t ";
        }
        if (type == "i64")
        {
            return "std::int64_t ";
        }
        if (type == "u64")
        {
            return "std::uint64_t ";
        }
        // C's long/unsigned long are ABI-width: 32 bits on Win64, 64 bits on LP64. The
        // corpus spelling keeps the real C type so the prototype and the local both match
        // the callee exactly; declaring int64_t instead read 64 bits of a 32-bit return.
        if (type == "c_long")
        {
            return "long ";
        }
        if (type == "c_ulong")
        {
            return "unsigned long ";
        }
        if (type == "f32")
        {
            return "float ";
        }
        return "double ";
    }

    // Result type for an emitted prototype. "void" is only valid as a result;
    // the trailing space keeps `void name(...)` well formed.
    const char* PrototypeCType(const std::string& type)
    {
        if (type == "void")
        {
            return "void ";
        }
        return ParameterCType(type);
    }

    const char* ArgumentConverter(const std::string& type)
    {
        if (type == "pointer")
        {
            return "arg_ptr";
        }
        if (type == "function")
        {
            return "arg_fnptr";
        }
        if (type == "i32")
        {
            return "arg_i32";
        }
        if (type == "u32")
        {
            return "arg_u32";
        }
        if (type == "u8")
        {
            return "arg_u8";
        }
        if (type == "usize")
        {
            return "arg_usize";
        }
        if (type == "i64")
        {
            return "arg_i64";
        }
        if (type == "u64")
        {
            return "arg_u64";
        }
        if (type == "c_long")
        {
            return "arg_c_long";
        }
        if (type == "c_ulong")
        {
            return "arg_c_ulong";
        }
        if (type == "f32")
        {
            return "arg_f32";
        }
        return "arg_f64";
    }

    bool IsPointerParameter(const std::string& type)
    {
        return type == "pointer" || type == "function";
    }

    bool NeedsScope(const Symbol& symbol)
    {
        for (const std::string& parameter: symbol.parameters)
        {
            if (IsPointerParameter(parameter))
            {
                return true;
            }
        }
        return false;
    }

    std::string CallExpression(const Symbol& symbol)
    {
        std::ostringstream call;
        call << symbol.name << "(";
        for (std::size_t index = 0; index < symbol.parameters.size(); ++index)
        {
            if (index != 0)
            {
                call << ", ";
            }
            if (IsPointerParameter(symbol.parameters[index]))
            {
                // KwxArgPointer bridges the corpus' generic "pointer" to the exact
                // pointer type the kwxFFI prototype declares (object or function).
                call << "KwxArgPointer(p" << index << ")";
            }
            else
            {
                call << "p" << index;
            }
        }
        call << ")";
        return call.str();
    }

    const char* ResultConverter(const std::string& type)
    {
        if (type == "pointer")
        {
            return "ret_ptr";
        }
        if (type == "i32")
        {
            return "ret_i32";
        }
        if (type == "u32")
        {
            return "ret_u32";
        }
        if (type == "u8")
        {
            return "ret_u8";
        }
        if (type == "usize")
        {
            return "ret_usize";
        }
        if (type == "i64")
        {
            return "ret_i64";
        }
        if (type == "u64")
        {
            return "ret_u64";
        }
        // ret_i64/ret_u64 take the widest signed/unsigned type, so a `long` result is
        // sign-extended (or zero-extended) by the implicit conversion at exactly the width
        // the ABI defines.
        if (type == "c_long")
        {
            return "ret_i64";
        }
        if (type == "c_ulong")
        {
            return "ret_u64";
        }
        if (type == "f32")
        {
            return "ret_f32";
        }
        return "ret_f64";
    }

    // Native entries that park the calling thread until some OTHER thread makes
    // progress -- the event loop, a modal dialog's own loop, or a join/wait on a
    // synchronisation object. The runtime lock is released around exactly these
    // calls, because the parked thread makes no runtime call at all until they
    // return, and its live JS values are kept alive by their own non-zero
    // reference counts: QuickJS cycle collection only decrements edges between
    // heap objects, so a running frame's stack-held values and everything they
    // reach survive a collection (the async_func_mark comment in quickjs.c states
    // the same rule).
    //
    // Deliberately NOT listed: sleeps, progress-dialog updates, and every other
    // native call that returns on its own. Releasing the lock around those would
    // let a second thread into the runtime while this thread's JS frame is
    // mid-entry, which is the UB the guard exists to prevent.
    constexpr const char* KWX_BLOCKING_ENTRIES[] = {
        "kwxApp_MainLoop",
        "wxEventLoopBase_Run",
        "wxGUIEventLoop_Run",
        "wxApp_Yield",
        "wxAppConsole_Yield",
        "wxEventLoopBase_Yield",
        "wxGUIEventLoop_Yield",
        "wxDialog_ShowModal",
        "wxMessageDialog_ShowModal",
        "wxMultiChoiceDialog_ShowModal",
        "wxPageSetupDialog_ShowModal",
        "wxGenericAboutDialog_ShowModal",
        "wxFileDialog_ShowModal",
        "wxDirDialog_ShowModal",
        "wxColourDialog_ShowModal",
        "wxFontDialog_ShowModal",
        "wxPropertySheetDialog_ShowModal",
        "wxSingleChoiceDialog_ShowModal",
        "wxTextEntryDialog_ShowModal",
        "wxThread_Wait",
        "wxSemaphore_Wait",
        "wxSemaphore_WaitTimeout",
        "wxCondition_Wait",
        "wxCondition_WaitFor",
        "wxCondition_WaitTimeout",
        "wxMutex_Lock",
        "wxMutex_LockTimeout",
        "wxCriticalSection_Enter",
        "wxMutexGui_Enter",
    };

    bool IsBlockingEntry(const Symbol& symbol)
    {
        for (const char* entry: KWX_BLOCKING_ENTRIES)
        {
            if (symbol.name == entry)
            {
                return true;
            }
        }
        return false;
    }

    void EmitThunk(std::ostream& out, const Symbol& symbol)
    {
        const bool uses_scope = NeedsScope(symbol);
        const bool has_parameters = !symbol.parameters.empty();
        const bool returns_value = symbol.result != "void";

        out << "static JSValue js_" << symbol.name << "(";
        if (uses_scope || has_parameters || returns_value)
        {
            out << "JSContext *ctx";
        }
        else
        {
            out << "[[maybe_unused]] JSContext *ctx";
        }
        out << ", [[maybe_unused]] JSValueConst this_val, ";
        if (has_parameters)
        {
            out << "int argc, JSValueConst *argv";
        }
        else
        {
            out << "[[maybe_unused]] int argc, [[maybe_unused]] JSValueConst *argv";
        }
        out << ")\n{\n";

        // Every entry into the runtime is serialized; see KwxRuntimeGuard.
        out << "    const KwxRuntimeGuard guard;\n\n";

        if (uses_scope)
        {
            out << "    KwxArgScope scope(ctx);\n";
        }

        for (std::size_t index = 0; index < symbol.parameters.size(); ++index)
        {
            out << "    " << ParameterCType(symbol.parameters[index]) << "p" << index
                << (IsPointerParameter(symbol.parameters[index]) ? " = nullptr;\n" : " = 0;\n");
        }

        if (has_parameters)
        {
            out << "    if (argc < " << symbol.parameters.size() << ")\n    {\n"
                << "        return JS_ThrowTypeError(ctx, \"" << symbol.name << " expects "
                << symbol.parameters.size() << " argument(s)\");\n    }\n";

            out << "    if (";
            for (std::size_t index = 0; index < symbol.parameters.size(); ++index)
            {
                if (index != 0)
                {
                    out << " || ";
                }
                out << "!" << ArgumentConverter(symbol.parameters[index]) << "(ctx, argv[" << index
                    << "], &p" << index;
                if (IsPointerParameter(symbol.parameters[index]))
                {
                    out << ", scope";
                }
                out << ")";
            }
            out << ")\n    {\n        return JS_EXCEPTION;\n    }\n";
        }

        if (returns_value)
        {
            if (IsBlockingEntry(symbol))
            {
                // The lock must not be held across the event loop: workers enter
                // through their own guarded thunks. See KWX_BLOCKING_ENTRIES.
                out << "    const bool kwx_suspended = guard.SuspendIfBlocking();\n"
                    << "    " << PrototypeCType(symbol.result)
                    << " kwx_native_result = " << CallExpression(symbol) << ";\n"
                    << "    if (kwx_suspended)\n    {\n        guard.Resume();\n    }\n"
                    << "    return " << ResultConverter(symbol.result)
                    << "(ctx, kwx_native_result);\n";
            }
            else
            {
                out << "    return " << ResultConverter(symbol.result) << "(ctx, "
                    << CallExpression(symbol) << ");\n";
            }
        }
        else
        {
            if (IsBlockingEntry(symbol))
            {
                out << "    const bool kwx_suspended = guard.SuspendIfBlocking();\n"
                    << "    " << CallExpression(symbol) << ";\n"
                    << "    if (kwx_suspended)\n    {\n        guard.Resume();\n    }\n"
                    << "    return JS_UNDEFINED;\n";
            }
            else
            {
                out << "    " << CallExpression(symbol) << ";\n    return JS_UNDEFINED;\n";
            }
        }

        out << "}\n\n";
    }

    bool WriteFile(const std::filesystem::path& path, const std::string& content)
    {
        std::ofstream output(path, std::ios::binary);
        if (!output.is_open())
        {
            std::cerr << "gen_bindings: cannot write " << path.string() << "\n";
            return false;
        }
        output << content;
        return output.good();
    }

    // The kwxFFI declaration headers are a DSL for kwxgen, not a C++ header set:
    // TClassDef/TClassDefExtend expand to nothing, so constructor declarations in
    // the focused headers (kwx_richtext.h, kwx_ribbon_extra.h) have no return
    // type and cannot be compiled. Emitting prototypes from the parsed corpus
    // keeps this translation unit independent of the header syntax, and the
    // corpus types are exactly the ABI the generated thunks marshal.
    void EmitExternPrototypes(std::ostream& out, const std::vector<Symbol>& symbols)
    {
        out << "// kwxFFI prototypes emitted from the parsed corpus (the headers are a "
               "generator DSL).\n"
            << "extern \"C\"\n{\n";

        for (const Symbol& symbol: symbols)
        {
            if (symbol.from_host_app)
            {
                continue;
            }

            if (symbol.name == "kwxConstants_IntTable")
            {
                out << "    const int *kwxConstants_IntTable();\n";
                continue;
            }

            out << "    " << PrototypeCType(symbol.result) << symbol.name << "(";
            if (symbol.parameters.empty())
            {
                out << "void";
            }
            else
            {
                for (std::size_t index = 0; index < symbol.parameters.size(); ++index)
                {
                    if (index != 0)
                    {
                        out << ", ";
                    }
                    out << PrototypeCType(symbol.parameters[index]);
                }
            }
            out << ");\n";
        }

        out << "}\n\n";
    }

    // Slot count the emitted table is sized by. The emitted header defines
    // KWX_CALLBACK_SLOT_COUNT, and runtime_bindings.cpp takes that constant from
    // that header, so the generated table and the runtime slot array cannot
    // disagree.
    constexpr std::size_t KWX_HOOK_SLOT_COUNT = 64U;

    // One thunk per (shape, slot): the slot number is the only per-callback data
    // a thunk carries, so every shape needs its own thunk for every slot. The
    // thunk is declared with the shape's real C result and parameter spellings,
    // so the compiler reads exactly the widths the hook uses — `long` stays
    // 32-bit on Win64 and `size_t` stays 64-bit. A narrower declaration is
    // undefined behaviour, not a lossy conversion.
    void EmitHookThunk(std::ostream& out, const HookShape& hook_shape, std::size_t slot)
    {
        out << "static " << hook_shape.c_result << " kwx_hook_thunk_" << hook_shape.id << '_'
            << slot << '(';
        if (hook_shape.c_parameters.empty())
        {
            out << "void";
        }
        else
        {
            for (std::size_t index = 0; index < hook_shape.c_parameters.size(); ++index)
            {
                if (index != 0)
                {
                    out << ", ";
                }
                out << hook_shape.c_parameters[index] << " argument" << index;
            }
        }
        out << ")\n{\n";

        // The whole thunk -- argument marshalling included -- runs under the
        // runtime guard: a hook is called on whatever thread owns the native
        // object, and the JS values built here are refcounted by the runtime.
        out << "    const KwxRuntimeGuard guard;\n"
            << "    JSContext *ctx = KwxHookSlotContext(" << slot << ");\n"
            << "    if (ctx == nullptr)\n    {\n        return ";
        AppendNeutralResult(hook_shape.c_result, out);
        out << ";\n    }\n\n";

        if (hook_shape.c_parameters.empty())
        {
            out << "    KwxHookDispatchCallback(" << slot << ", 0, nullptr);\n    return ";
            AppendNeutralResult(hook_shape.c_result, out);
            out << ";\n}\n\n";
            return;
        }

        out << "    std::array<JSValue, " << hook_shape.c_parameters.size() << "> arguments {};\n";
        for (std::size_t index = 0; index < hook_shape.c_parameters.size(); ++index)
        {
            out << "    arguments[" << index << "] = "
                << HookArgumentToJs(hook_shape.c_parameters[index],
                                    "argument" + std::to_string(index))
                << ";\n";
        }
        out << "    KwxHookDispatchCallback(" << slot << ", " << hook_shape.c_parameters.size()
            << ", arguments.data());\n"
            << "    for (JSValue &argument: arguments)\n    {\n"
            << "        JS_FreeValue(ctx, argument);\n    }\n"
            << "    return ";
        AppendNeutralResult(hook_shape.c_result, out);
        out << ";\n}\n\n";
    }

    // `kwx_hook_thunks_gen.h` / `.cpp`: the generated thunk table the runtime
    // resolves a scripted callback's shape id against.
    bool WriteHookThunks(const std::filesystem::path& output_dir,
                         const std::vector<HookShape>& hook_shapes)
    {
        std::vector<const HookShape*> sorted_shapes;
        sorted_shapes.reserve(hook_shapes.size());
        for (const HookShape& hook_shape: hook_shapes)
        {
            sorted_shapes.push_back(&hook_shape);
        }
        std::sort(sorted_shapes.begin(), sorted_shapes.end(),
                  [](const HookShape* left, const HookShape* right)
                  {
                      return left->id < right->id;
                  });

        std::ostringstream header;
        header << "// Generated by kwxts/tools/gen_bindings.cpp — do not edit.\n"
               << "#ifndef KWX_TS_HOOK_THUNKS_GEN_H\n"
               << "#define KWX_TS_HOOK_THUNKS_GEN_H\n\n"
               << "#include \"quickjs.h\"\n\n"
               << "#include <cstddef>\n\n"
               << "// One thunk per (shape, slot): the runtime's callback pool, sized once\n"
               << "// so the generated table and the slot array cannot disagree.\n"
               << "constexpr std::size_t KWX_CALLBACK_SLOT_COUNT = " << KWX_HOOK_SLOT_COUNT
               << "U;\n\n"
               << "// A shape is installed by id; whether a particular hook may use it is a\n"
               << "// per-hook fact (kwx_hook_signatures_gen.ts `result`), because one shape\n"
               << "// is shared by supported and unsupported hooks alike.\n"
               << "struct KwxHookShapeEntry\n"
               << "{\n"
               << "    const char *id;\n"
               << "    void *thunks[KWX_CALLBACK_SLOT_COUNT];\n"
               << "};\n\n"
               << "// Provided by kwxts/src/runtime_bindings.cpp.\n"
               << "JSContext *KwxHookSlotContext(std::size_t slot);\n"
               << "void KwxHookDispatchCallback(std::size_t slot, int argc, JSValueConst "
                  "*arguments);\n\n"
               << "// nullptr when `id` is not a generated shape.\n"
               << "const KwxHookShapeEntry *KwxFindHookShape(const char *id);\n\n"
               << "#endif // KWX_TS_HOOK_THUNKS_GEN_H\n";

        std::ostringstream source;
        source << "// Generated by kwxts/tools/gen_bindings.cpp — do not edit.\n"
               << "#include \"kwx_hook_thunks_gen.h\"\n\n"
               << "#include \"kwx_js_marshal.h\"\n"
               << "#include \"quickjs_host.h\"\n\n"
               << "#include <array>\n"
               << "#include <bit>\n"
               << "#include <cstring>\n\n"
               << "namespace\n{\n\n";

        for (const HookShape* hook_shape: sorted_shapes)
        {
            for (std::size_t slot = 0; slot < KWX_HOOK_SLOT_COUNT; ++slot)
            {
                EmitHookThunk(source, *hook_shape, slot);
            }
        }

        source << "// Sorted by id so the resolver can binary-search it.\n"
               << "const KwxHookShapeEntry kwx_hook_shapes[] = {\n";
        for (const HookShape* hook_shape: sorted_shapes)
        {
            source << "    {\"" << hook_shape->id << "\",\n     {\n        ";
            for (std::size_t slot = 0; slot < KWX_HOOK_SLOT_COUNT; ++slot)
            {
                if (slot != 0)
                {
                    source << ",\n        ";
                }
                source << "std::bit_cast<void *>(&kwx_hook_thunk_" << hook_shape->id << '_' << slot
                       << ')';
            }
            source << ",\n     }},\n";
        }
        source << "};\n\n"
               << "} // namespace\n\n"
               << "const KwxHookShapeEntry *KwxFindHookShape(const char *id)\n"
               << "{\n"
               << "    if (id == nullptr)\n    {\n        return nullptr;\n    }\n"
               << "    std::size_t low = 0;\n"
               << "    std::size_t high = sizeof(kwx_hook_shapes) / sizeof(kwx_hook_shapes[0]);\n"
               << "    while (low < high)\n    {\n"
               << "        const std::size_t middle = low + ((high - low) / 2);\n"
               << "        const int order = std::strcmp(kwx_hook_shapes[middle].id, id);\n"
               << "        if (order == 0)\n        {\n"
               << "            return &kwx_hook_shapes[middle];\n        }\n"
               << "        if (order < 0)\n        {\n"
               << "            low = middle + 1;\n        }\n"
               << "        else\n        {\n"
               << "            high = middle;\n        }\n"
               << "    }\n"
               << "    return nullptr;\n"
               << "}\n";

        if (!WriteFile(output_dir / "kwx_hook_thunks_gen.h", header.str()) ||
            !WriteFile(output_dir / "kwx_hook_thunks_gen.cpp", source.str()))
        {
            return false;
        }

        std::cout << "gen_bindings: " << hook_shapes.size() << " hook shapes ("
                  << (hook_shapes.size() * KWX_HOOK_SLOT_COUNT) << " thunks)\n";
        return true;
    }

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 5)
    {
        std::cerr << "usage: kwx_binding_gen <kwx_ffi_gen.ts> <kwxApp.ts> <output_dir> "
                     "<kwx_hook_shapes_gen.ts>\n";
        return 2;
    }

    const std::string ffi_path = argv[1];
    const std::string app_path = argv[2];
    const std::filesystem::path output_dir = argv[3];
    const std::string hook_shapes_path = argv[4];

    std::vector<Symbol> symbols;
    if (!ParseSymbols(ffi_path, symbols, false) || !ParseSymbols(app_path, symbols, true))
    {
        return 1;
    }

    std::vector<HookShape> hook_shapes;
    if (!ParseHookShapes(hook_shapes_path, hook_shapes))
    {
        return 1;
    }

    std::set<std::string> seen;
    for (const Symbol& symbol: symbols)
    {
        if (!seen.insert(symbol.name).second)
        {
            std::cerr << "gen_bindings: duplicate identifier " << symbol.name << "\n";
            return 1;
        }
    }

    // The lookup table is binary-searched at runtime, so emit it sorted by name
    // while keeping thunk definitions in corpus order.
    std::vector<const Symbol*> sorted_symbols;
    sorted_symbols.reserve(symbols.size());
    for (const Symbol& symbol: symbols)
    {
        sorted_symbols.push_back(&symbol);
    }
    std::sort(sorted_symbols.begin(), sorted_symbols.end(),
              [](const Symbol* left, const Symbol* right)
              {
                  return left->name < right->name;
              });

    std::error_code error_code;
    std::filesystem::create_directories(output_dir, error_code);
    if (error_code)
    {
        std::cerr << "gen_bindings: cannot create " << output_dir.string() << ": "
                  << error_code.message() << "\n";
        return 1;
    }

    std::ostringstream header;
    header << "// Generated by kwxts/tools/gen_bindings.cpp — do not edit.\n"
           << "#ifndef KWX_TS_BINDINGS_GEN_H\n"
           << "#define KWX_TS_BINDINGS_GEN_H\n\n"
           << "#include \"quickjs.h\"\n\n"
           << "void kwx_register_generated_bindings(JSContext *ctx, JSValue "
              "native_obj);\n\n"
           << "#endif // KWX_TS_BINDINGS_GEN_H\n";

    std::ostringstream source;
    source << "// Generated by kwxts/tools/gen_bindings.cpp — do not edit.\n"
           << "#include \"bindings_gen.h\"\n\n"
           << "#include \"kwx_js_marshal.h\"\n"
           << "#include \"kwxapp_host.h\"\n"
           << "#include \"quickjs_host.h\"\n\n"
           << "#include <cstddef>\n"
           << "#include <cstdint>\n"
           << "#include <cstring>\n\n";

    EmitExternPrototypes(source, symbols);

    source << "namespace\n{\n\n";
    for (const Symbol& symbol: symbols)
    {
        EmitThunk(source, symbol);
    }

    source << "struct KwxGeneratedSymbol\n"
           << "{\n"
           << "    const char *name;\n"
           << "    JSCFunction *function;\n"
           << "    int length;\n"
           << "};\n\n"
           << "// Sorted by name so the resolver can binary-search it.\n"
           << "static const KwxGeneratedSymbol kwx_generated_symbols[] = {\n";
    for (const Symbol* symbol: sorted_symbols)
    {
        source << "    {\"" << symbol->name << "\", js_" << symbol->name << ", "
               << symbol->parameters.size() << "},\n";
    }
    source << "};\n\n"
           << "const KwxGeneratedSymbol *KwxFindGeneratedSymbol(const char "
              "*name)\n"
           << "{\n"
           << "    std::size_t low = 0;\n"
           << "    std::size_t high =\n"
           << "        sizeof(kwx_generated_symbols) / "
              "sizeof(kwx_generated_symbols[0]);\n"
           << "    while (low < high)\n"
           << "    {\n"
           << "        const std::size_t middle = low + ((high - low) / 2);\n"
           << "        const int order =\n"
           << "            std::strcmp(kwx_generated_symbols[middle].name, "
              "name);\n"
           << "        if (order == 0)\n"
           << "        {\n"
           << "            return &kwx_generated_symbols[middle];\n"
           << "        }\n"
           << "        if (order < 0)\n"
           << "        {\n"
           << "            low = middle + 1;\n"
           << "        }\n"
           << "        else\n"
           << "        {\n"
           << "            high = middle;\n"
           << "        }\n"
           << "    }\n"
           << "    return nullptr;\n"
           << "}\n\n"
           << "// __kwx_resolve_symbol(name) — create the thunk for one corpus "
              "symbol\n"
           << "// on demand. Returns undefined when the name is not in the corpus.\n"
           << "JSValue KwxJsResolveSymbol(JSContext *ctx,\n"
           << "                           [[maybe_unused]] JSValueConst this_val,\n"
           << "                           int argc, JSValueConst *argv)\n"
           << "{\n"
           << "    if (argc < 1)\n"
           << "    {\n"
           << "        return JS_UNDEFINED;\n"
           << "    }\n"
           << "    const char *name = JS_ToCString(ctx, argv[0]);\n"
           << "    if (name == nullptr)\n"
           << "    {\n"
           << "        return JS_EXCEPTION;\n"
           << "    }\n"
           << "    const KwxGeneratedSymbol *entry = "
              "KwxFindGeneratedSymbol(name);\n"
           << "    JS_FreeCString(ctx, name);\n"
           << "    if (entry == nullptr)\n"
           << "    {\n"
           << "        return JS_UNDEFINED;\n"
           << "    }\n"
           << "    return JS_NewCFunction(ctx, entry->function, entry->name, "
              "entry->length);\n"
           << "}\n"
           << "} // namespace\n\n"
           << "void kwx_register_generated_bindings(JSContext *ctx, JSValue "
              "native_obj)\n"
           << "{\n"
           << "    JS_SetPropertyStr(\n"
           << "        ctx, native_obj, \"__kwx_resolve_symbol\",\n"
           << "        JS_NewCFunction(ctx, KwxJsResolveSymbol, "
              "\"__kwx_resolve_symbol\", 1));\n"
           << "}\n";

    if (!WriteFile(output_dir / "bindings_gen.h", header.str()) ||
        !WriteFile(output_dir / "bindings_gen.cpp", source.str()) ||
        !WriteHookThunks(output_dir, hook_shapes))
    {
        return 1;
    }

    std::cout << "gen_bindings: " << symbols.size() << " symbols\n";
    return 0;
}
