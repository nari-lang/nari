#include "common.h"

#include <atomic>
#include <climits>
#include <cmath>

namespace chrono = std::chrono;

// eval(source): parse and execute Nari source at runtime, returning the value
// of the expression (or of an explicit return) in the source.
#ifdef NARI_BYTECODE_ONLY
Value ScriptRuntime::builtin_eval(Value *, size_t, const nari::CallExpr *call) {
    return runtime_fatal("eval is unavailable in bytecode-only builds", call);
}
#else
Value ScriptRuntime::builtin_eval(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc != 1 || !argvals[0].is_string()) {
        return runtime_fatal("eval expects a single string argument", call);
    }
    const std::string src = argvals[0].get_string();

    static std::atomic<size_t> eval_counter{0};
    const std::string wrapper_name = "__eval_fn_" + std::to_string(eval_counter.fetch_add(1, std::memory_order_relaxed));
    const std::string eval_toplevel = "__top_level__@<eval>";
    const std::string saved_filename = (call && !call->filename.empty()) ? call->filename : "<eval>";

    auto parse_src = [&](bool wrap, std::vector<Parser::ParseError> &errors) -> FuncList {
        Parser::set_source_filename("<eval>");
        // Eval'd code is user code: it must never resolve module-scoped
        // internal builtins itself (std/* imports inside it still get their
        // own origin via the import path).
        const nari::ModuleOrigin saved_origin = Parser::get_source_origin_module();
        Parser::set_source_origin_module(nari::ModuleOrigin::None);

        Parser::ParseResult result = Parser::parse_program_recovering(wrap ? "func " + wrapper_name + "() {\nreturn (" + src + ");\n}\n" : src, false);

        Parser::set_source_origin_module(saved_origin);
        Parser::set_source_filename(saved_filename);
        if (!result.ok()) {
            errors = std::move(result.errors);
            return {};
        }
        return std::move(result.functions);
    };

    std::vector<Parser::ParseError> errors;
    FuncList funcs = parse_src(/*wrap=*/true, errors);
    if (funcs.empty()) {
        errors.clear();
        funcs = parse_src(/*wrap=*/false, errors);
    }
    if (funcs.empty()) {
        std::string msg = "eval: failed to parse source";
        if (!errors.empty()) {
            msg += ": " + errors.front().message;
            if (errors.front().line > 0) {
                msg += " (line " + std::to_string(errors.front().line) + ")";
            }
        }
        return runtime_fatal(msg, call);
    }

    // Normalize the entry name: expression-form source parses into `wrapper_name`,
    // statement-form arrives as the <eval> top-level, which becomes the entry.
    // Renaming also keeps repeated evals of identical source from colliding.
    bool has_entry = false;
    for (auto &f : funcs) {
        if (!f) {
            continue;
        }
        if (f->name == wrapper_name) {
            has_entry = true;
        } else if (f->name == eval_toplevel) {
            f->name = wrapper_name;
            has_entry = true;
        }
    }

    if (!external_eval_source) {
        return runtime_fatal("eval is unavailable: no active execution tier", call);
    }

    // Compile into the running chunk and execute.
    // Any `__top_level__@` bodies from imports in the eval'd source run first, in source order.
    // No entry yields null.
    return external_eval_source(funcs, has_entry ? wrapper_name : std::string());
}
#endif

Value ScriptRuntime::builtin_print(Value *argvals, size_t argc, const nari::CallExpr *) {
    std::string line;
    size_t next_arg = 0;
    if (argc > 1 && argvals[0].is_string()) {
        const std::string &format = argvals[0].get_string();
        next_arg = 1;
        for (size_t i = 0; i < format.size(); ++i) {
            if (format[i] != '%' || i + 1 >= format.size()) {
                line += format[i];
                continue;
            }

            const char token = format[i + 1];
            if (token == '%') {
                line += '%';
                ++i;
                continue;
            }
            if (next_arg >= argc || std::string_view("sdifjoOc").find(token) == std::string_view::npos) {
                line += format[i];
                continue;
            }

            const Value &value = argvals[next_arg++];
            if (token == 'c') {
                ++i;
                continue;
            }
            if (token == 'd' || token == 'f') {
                line += Value::make_float(value.as_number()).to_string();
            } else if (token == 'i') {
                const double number = value.as_number();
                if (std::isfinite(number) && number >= static_cast<double>(std::numeric_limits<int64_t>::min()) &&
                    number < -static_cast<double>(std::numeric_limits<int64_t>::min())) {
                    line += std::to_string(static_cast<int64_t>(std::trunc(number)));
                } else {
                    line += Value::make_float(number).to_string();
                }
            } else {
                line += value.to_string();
            }
            ++i;
        }
    }
    for (size_t i = next_arg; i < argc; ++i) {
        if (!line.empty() || i > next_arg) {
            line += ' ';
        }
        line += argvals[i].to_string();
    }
    line += '\n';

    if (stdout_writer) {
        stdout_writer(line);
    } else {
        fwrite(line.data(), 1, line.size(), stdout);
        fflush(stdout);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_write_stdout(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc == 0) {
        return Value::none();
    }

    const std::string text = argvals[0].to_string();
    if (stdout_writer) {
        stdout_writer(text);
    } else {
        fwrite(text.data(), 1, text.size(), stdout);
        fflush(stdout);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_write_stderr(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc == 0) {
        return Value::none();
    }

    const std::string text = argvals[0].to_string();
    fwrite(text.data(), 1, text.size(), stderr);
    fflush(stderr);
    return Value::none();
}

// panic(value): raise an uncatchable panic that unwinds to the top of the program.
// this essentially aborts with an error value
Value ScriptRuntime::builtin_panic(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        pending_throw_value = argvals[0];
    } else {
        pending_throw_value = Value::none();
    }
    pending_throw_flag = true;
    return Value::none();
}

// Internal recovery boundary for transpilers and compatibility runtimes.
// Normal panic() calls remain fatal unless they occur inside this callback.
Value ScriptRuntime::builtin_nari_catch(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc != 1 || !argvals[0].is_function()) {
        return runtime_fatal("__nari_catch expects a single function argument", call);
    }

    if (external_catch_function_value) {
        return external_catch_function_value(argvals[0]);
    }

    Value result = call_function_value(argvals[0], {});
    if (Runtime::g_runtime_error_occurred.load()) {
        // Fatal panics stay uncatchable: propagate as none, the VM converts
        // the latched flag into has_error at the builtin boundary.
        return Value::none();
    }
    if (pending_throw_flag) {
        Value error = take_pending_throw();
        return make_err(error);
    }
    return make_ok(result);
}

// Invoke a function value with an explicit `this` receiver plus an argument array.
// Exposed for transpiled JS: its dynamic method-dispatch shims need to bind a
// receiver *without* writing a scratch property onto the receiver object.
Value ScriptRuntime::builtin_nari_invoke_with_this(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 2 || !argvals[0].is_function()) {
        return runtime_fatal("__nari_invoke_with_this expects (function, receiver, args_array)", call);
    }
    Value fn = argvals[0];
    Value receiver = argvals[1];
    GcTempRoot temp_root(*this);
    temp_root.add(&fn);
    temp_root.add(&receiver);
    if (argc < 3 || !argvals[2].is_array()) {
        return call_function_value(fn, nullptr, 0, &receiver);
    }
    Value args_val = argvals[2];
    temp_root.add(&args_val);
    const auto &args = args_val.get_array();
    return call_function_value(fn, args.data(), args.size(), &receiver);
}

Value ScriptRuntime::builtin_setTimeout(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 2) {
        Value callback_val = argvals[0];
        int64_t delay_ms = 0;

        if (argvals[1].is_int()) {
            delay_ms = argvals[1].get_int();
        } else if (argvals[1].is_float()) {
            delay_ms = static_cast<int64_t>((argvals[1].get_float()));
        }

        auto io_op = std::make_shared<IOOperation>(IOOperation::Type::Timer);
        io_op->timer_ms = delay_ms;

        // capture the complete callback Value to keep lambdas alive
        io_op->callback = [this, callback_val, io_op = io_op.get()]() {
            pending_timeouts--;
            if (io_op->success && callback_val.is_function()) {
                call_function_value(callback_val, {});
            }
        };

        if (io_pool) {
            async_root_set(io_op.get(), {callback_val});
            pending_timeouts++;
            io_pool->submit(io_op);
        }
    }
    return Value::none();
}

// Fires every interval whose deadline has passed. A callback may arm or clear timers,
// including its own, so ids are snapshotted and re-looked-up before each call instead
// of holding an iterator across the callback.
void ScriptRuntime::fire_due_intervals() {
    if (active_intervals.empty()) {
        return;
    }
    auto now = chrono::steady_clock::now();
    std::vector<int64_t> due;
    for (const auto &[id, interval] : active_intervals) {
        if (interval.next_fire <= now) {
            due.push_back(id);
        }
    }
    for (int64_t id : due) {
        auto it = active_intervals.find(id);
        if (it == active_intervals.end()) {
            continue; // cleared by an earlier callback in this same batch
        }
        Value callback = it->second.callback;
        int64_t period = it->second.interval_ms;
        if (callback.is_function()) {
            call_function_value(callback, {});
        }
        if (pending_throw_flag || Runtime::g_shutdown_requested.load() || Runtime::g_runtime_error_occurred.load()) {
            return;
        }
        it = active_intervals.find(id);
        if (it != active_intervals.end()) {
            // reschedule from completion, so a callback slower than its period cannot
            // build a backlog of instantly-due firings
            it->second.next_fire = chrono::steady_clock::now() + chrono::milliseconds(period);
        }
    }
}

Value ScriptRuntime::builtin_setInterval(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 2) {
        Value callback_val = argvals[0];
        int64_t delay_ms = 0;

        if (argvals[1].is_int()) {
            delay_ms = argvals[1].get_int();
        } else if (argvals[1].is_float()) {
            delay_ms = static_cast<int64_t>((argvals[1].get_float()));
        }

        IntervalData interval;
        interval.id = next_interval_id++;
        interval.callback = callback_val;
        interval.interval_ms = delay_ms;
        interval.next_fire = chrono::steady_clock::now() + chrono::milliseconds(delay_ms);

        active_intervals[interval.id] = interval;

        return Value::make_int(interval.id);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_clearInterval(Value *argvals, size_t argc, const nari::CallExpr *) {
    if ((argc > 0) && argvals[0].is_int()) {
        int64_t id = argvals[0].get_int();
        active_intervals.erase(id);
    }
    return Value::none();
}

// Math builtins
Value ScriptRuntime::builtin_math_sqrt(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        double num = 0.0;
        if (argvals[0].is_int()) {
            num = static_cast<double>((argvals[0].get_int()));
        } else if (argvals[0].is_float()) {
            num = argvals[0].get_float();
        }
        if (num >= 0.0) {
            return Value::make_float(std::sqrt(num));
        }
    }
    return Value::none();
}

Value ScriptRuntime::builtin_math_rand(Value *argvals, size_t argc, const nari::CallExpr *) {
    thread_local std::random_device rd;
    thread_local std::mt19937 gen(rd());
    thread_local std::uniform_real_distribution<> dis(0.0, 1.0);
    return Value::make_float(dis(gen));
};

Value ScriptRuntime::builtin_math_sin(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        return Value::make_float(std::sin(argvals[0].as_number()));
    }
    return Value::make_float(0.0);
}

Value ScriptRuntime::builtin_math_cos(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        return Value::make_float(std::cos(argvals[0].as_number()));
    }
    return Value::make_float(1.0);
}

Value ScriptRuntime::builtin_math_tan(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        return Value::make_float(std::tan(argvals[0].as_number()));
    }
    return Value::make_float(0.0);
}

Value ScriptRuntime::builtin_math_log(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        return Value::make_float(std::log(argvals[0].as_number()));
    }
    return Value::make_float(0.0);
}

Value ScriptRuntime::builtin_math_exp(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        return Value::make_float(std::exp(argvals[0].as_number()));
    }
    return Value::make_float(1.0);
}

Value ScriptRuntime::builtin_math_atan(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc > 0) {
        return Value::make_float(std::atan(argvals[0].as_number()));
    }
    return Value::make_float(0.0);
}

Value ScriptRuntime::builtin_math_atan2(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 2) {
        return Value::make_float(std::atan2(argvals[0].as_number(), argvals[1].as_number()));
    }
    return Value::make_float(0.0);
}

// File system builtins
Value ScriptRuntime::builtin_fs_readFile(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::FileRead);
        io_op->file_path = path;

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        // submit_handle_io roots the handle until this callback completes.
        io_op->callback = [this, handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            if (io_op->success) {
                handle->result = ScriptRuntime::make_ok(Value::make_string(std::move(io_op->result_string)));
                handle->state = HandleData::Completed;
            } else {
                handle->result = ScriptRuntime::make_error_result(io_op->error_kind.c_str(), io_op->error_msg);
                handle->state = HandleData::Completed;
            }
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_fs_readFileBytes(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::FileRead);
        io_op->file_path = path;

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        // submit_handle_io roots the handle until this callback completes.
        io_op->callback = [this, handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            if (io_op->success) {
                const std::string &raw = io_op->result_string;
                handle->result = ScriptRuntime::make_ok(Value::make_bytes(reinterpret_cast<const uint8_t *>(raw.data()), raw.size()));
                handle->state = HandleData::Completed;
            } else {
                handle->result = ScriptRuntime::make_error_result(io_op->error_kind.c_str(), io_op->error_msg);
                handle->state = HandleData::Completed;
            }
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_fs_writeFile(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 2) {
        std::string path = argvals[0].to_string();
        std::string content;
        if (argvals[1].is_bytes()) {
            const auto &data = argvals[1].get_bytes();
            content.assign(reinterpret_cast<const char *>(data.data()), data.size());
        } else {
            content = argvals[1].to_string();
        }

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::FileWrite);
        io_op->file_path = path;
        io_op->file_content = std::move(content);

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        io_op->callback = [this, handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            if (io_op->success) {
                handle->result = ScriptRuntime::make_ok(Value::none());
                handle->state = HandleData::Completed;
            } else {
                handle->result = ScriptRuntime::make_error_result(io_op->error_kind.c_str(), io_op->error_msg);
                handle->state = HandleData::Completed;
            }
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_fs_appendFile(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 2) {
        std::string path = argvals[0].to_string();
        std::string content;
        if (argvals[1].is_bytes()) {
            const auto &data = argvals[1].get_bytes();
            content.assign(reinterpret_cast<const char *>(data.data()), data.size());
        } else {
            content = argvals[1].to_string();
        }

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::FileAppend);
        io_op->file_path = path;
        io_op->file_content = std::move(content); // avoid copying data unnecessarily

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        io_op->callback = [this, handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            if (io_op->success) {
                handle->result = ScriptRuntime::make_ok(Value::none());
                handle->state = HandleData::Completed;
            } else {
                handle->result = ScriptRuntime::make_error_result(io_op->error_kind.c_str(), io_op->error_msg);
                handle->state = HandleData::Completed;
            }
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_fs_fileExists(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::FileExists);
        io_op->file_path = path;

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        io_op->callback = [handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            handle->result = Value::make_bool(io_op->result_bool);
            handle->state = HandleData::Completed;
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_fs_isDirectory(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();
        std::error_code err;
        bool is_dir = nari::fs::is_directory(nari::fs::Path(path), err);
        return Value::make_bool(!err && is_dir);
    }
    return Value::make_bool(false);
}

Value ScriptRuntime::builtin_fs_isSymlink(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc < 1) {
        return Value::make_bool(false);
    }
    std::error_code error;
    const bool linked = nari::fs::is_symlink(nari::fs::Path(argvals[0].to_string()), error);
    return Value::make_bool(!error && linked);
}

Value ScriptRuntime::builtin_fs_rename(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc < 2) {
        return make_error_result("InvalidInputError", "rename requires source and destination");
    }
    std::error_code error;
    if (!nari::fs::rename(nari::fs::Path(argvals[0].to_string()), nari::fs::Path(argvals[1].to_string()), error)) {
        return make_error_result(std_error_kind(error), "rename: " + error.message());
    }
    return make_ok(Value::none());
}

Value ScriptRuntime::builtin_fs_mkdirAll(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();
        std::error_code err;
        bool created = nari::fs::create_directories(nari::fs::Path(path), err);
        if (err) {
            return Value::make_bool(false);
        }
        if (!created) {
            std::error_code is_dir_err;
            return Value::make_bool(nari::fs::is_directory(nari::fs::Path(path), is_dir_err));
        }
        return Value::make_bool(true);
    }
    return Value::make_bool(false);
}

Value ScriptRuntime::builtin_fs_deleteFile(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::FileDelete);
        io_op->file_path = path;

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        io_op->callback = [this, handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            if (io_op->success) {
                handle->result = ScriptRuntime::make_ok(Value::make_bool(io_op->result_bool));
                handle->state = HandleData::Completed;
            } else {
                handle->result = ScriptRuntime::make_error_result(io_op->error_kind.c_str(), io_op->error_msg);
                handle->state = HandleData::Completed;
            }
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}

Value ScriptRuntime::builtin_fs_listDir(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1) {
        std::string path = argvals[0].to_string();

        auto io_op = std::make_shared<NariFileOperation>(IOOperation::Type::ListDir);
        io_op->file_path = path;

        auto handle = Value::make_handle_ptr();
        handle->state = HandleData::Running;

        io_op->callback = [this, handle, io_op = io_op.get()]() {
            handle->end_time = chrono::steady_clock::now();
            if (io_op->success) {
                std::vector<Value> arr;
                arr.reserve(io_op->result_entries.size());
                for (auto &item : io_op->result_entries) {
                    arr.push_back(Value::make_string(std::move(item)));
                }
                handle->result = ScriptRuntime::make_ok(Value::make_array(std::move(arr)));
                handle->state = HandleData::Completed;
            } else {
                handle->result = ScriptRuntime::make_error_result(io_op->error_kind.c_str(), io_op->error_msg);
                handle->state = HandleData::Completed;
            }
        };

        submit_handle_io(io_op, handle);
        return Value::make_handle(handle);
    }
    return Value::none();
}
