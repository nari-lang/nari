// Network builtins: TCP/UDP sockets
#include "common.h"

namespace chrono = std::chrono;

#ifndef DISABLE_HTTP
static bool get_socket_fd(Value *argvals, size_t argc, size_t min_argc, int64_t &out_fd) {
    if (argc < min_argc || !argvals[0].is_object()) {
        return false;
    }
    const Value *fd_v = argvals[0].get_obj_ptr()->get_field("fd");
    if (!fd_v || !fd_v->is_int()) {
        return false;
    }
    out_fd = fd_v->get_int();
    return true;
}

template <typename Op>
static Value net_error_result(ScriptRuntime *rt, Op *op) {
    return rt->make_error_result(network_error_kind(op->error_msg), op->error_msg);
}

// Network builtins
Value ScriptRuntime::builtin_net_createServer(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 2 && argvals[1].is_function() && io_pool) {
        int port = static_cast<int>(argvals[0].as_number());
        Value callback_val = argvals[1];

        auto listen_op = std::make_shared<TcpOperation>(IOOperation::Type::TcpListen);
        listen_op->port = port;
        ++active_servers;
        listen_op->callback = [this, callback_val, listen_op = listen_op.get()]() {
            if (!listen_op->success) {
                --active_servers;
                fprintf(stderr, "Failed to create server: %s\n", listen_op->error_msg.c_str());
                return;
            }
            int64_t id = adopt_socket(std::exchange(listen_op->socket_fd, NARI_INVALID_SOCKET));
            queue_server_accept(id, callback_val);
        };

        async_root_set(listen_op.get(), {callback_val});
        io_pool->submit(listen_op);
    }
    return Value::none();
}

// Each completion schedules the next accept on the main thread. Callback Values
// never cross to a second scheduling thread, and shutdown cannot leave one
// spinning on an operation after the workers have stopped.
void ScriptRuntime::queue_server_accept(int64_t id, Value callback) {
    auto socket = find_socket(id);
    if (!socket || !io_pool || io_pool->is_stopped() || Runtime::g_shutdown_requested.load()) {
        --active_servers;
        return;
    }
    auto op = std::make_shared<TcpOperation>(IOOperation::Type::TcpAccept);
    op->socket_owner = socket;
    op->socket_fd = socket->fd;
    op->callback = [this, id, callback, op = op.get()]() {
        if (!op->success) {
            --active_servers;
            close_socket(id);
            return;
        }
        Value conn = build_conn_object(std::exchange(op->client_fd, NARI_INVALID_SOCKET), op->client_ip, op->client_port);
        GcTempRoot root(*this);
        root.add(&conn);
        // Preserve the connection methods exposed by create_server callbacks.
        ObjectObj *obj = conn.get_obj_ptr();
        obj->set_field("read", make_internal_function(static_cast<uint16_t>(InternalBuiltin::builtin_net_conn_read)));
        obj->set_field("write", make_internal_function(static_cast<uint16_t>(InternalBuiltin::builtin_net_conn_write)));
        obj->set_field("close", make_internal_function(static_cast<uint16_t>(InternalBuiltin::builtin_net_conn_close)));
        queue_server_accept(id, callback);
        call_function_value(callback, {conn});
    };
    async_root_set(op.get(), {callback});
    io_pool->submit(op);
}

Value ScriptRuntime::builtin_net_conn_read(Value *argvals, size_t argc, const nari::CallExpr *) {
    int64_t fd = 0;
    if (get_socket_fd(argvals, argc, 2, fd)) {
        auto socket = find_socket(fd);
        Value callback_val = argvals[1];

        auto read_op = std::make_shared<TcpOperation>(IOOperation::Type::TcpRead);
        read_op->socket_owner = socket;
        read_op->socket_fd = socket ? socket->fd : NARI_INVALID_SOCKET;
        // capture the complete callback Value to keep lambdas alive
        read_op->callback = [this, callback_val, read_op = read_op.get()]() {
            if (callback_val.is_function()) {
                if (read_op->success) {
                    call_function_value(callback_val, {Value::none(), Value::make_string(read_op->result_string)});
                } else {
                    call_function_value(
                        callback_val,
                        {make_enum_variant("Error", network_error_kind(read_op->error_msg), {Value::make_string(read_op->error_msg)}), Value::none()}
                    );
                }
            }
        };

        if (io_pool) {
            async_root_set(read_op.get(), {callback_val});
            io_pool->submit(read_op);
        }
    }
    return Value::none();
}

Value ScriptRuntime::builtin_net_conn_write(Value *argvals, size_t argc, const nari::CallExpr *) {
    int64_t fd = 0;
    if (!get_socket_fd(argvals, argc, 2, fd)) {
        return Value::none();
    }
    auto socket = find_socket(fd);
    auto write_op = std::make_shared<TcpOperation>(IOOperation::Type::TcpWrite);
    write_op->socket_owner = socket;
    write_op->socket_fd = socket ? socket->fd : NARI_INVALID_SOCKET;
    write_op->data = argvals[1].to_string();
    return submit_async_result(this, write_op, [](TcpOperation *) { return Value::none(); }, net_error_result<TcpOperation>);
}

Value ScriptRuntime::builtin_net_conn_close(Value *argvals, size_t argc, const nari::CallExpr *) {
    int64_t fd = 0;
    if (get_socket_fd(argvals, argc, 1, fd)) {
        close_socket(fd);
    }
    return Value::none();
}

// Build the raw conn object
// Shared by listen/accept/connect.
Value ScriptRuntime::build_conn_object(nari_socket_t fd, const std::string &remote_ip, int remote_port) {
    auto conn_obj = Value::make_object();
    ObjectObj *obj_ptr = conn_obj.get_obj_ptr();
    obj_ptr->set_field("fd", Value::make_int(adopt_socket(fd)));
    obj_ptr->set_field("ip", Value::make_string(remote_ip));
    obj_ptr->set_field("port", Value::make_int(remote_port));
    return conn_obj;
}

// TCP client: net.connect(host, port) -> Handle<Result<{ fd: int, ip: string, port: int }, Error>>
// resolving to conn { fd, ip, port, read, write, close }.
Value ScriptRuntime::builtin_net_connect(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc < 2) {
        return Value::none();
    }
    std::string host = argvals[0].to_string();
    int port = static_cast<int>(argvals[1].as_number());

    auto connect_op = std::make_shared<TcpOperation>(IOOperation::Type::TcpConnect);
    connect_op->host = host;
    connect_op->port = port;

    return submit_async_result(
        this, connect_op,
        [this, host, port](TcpOperation *op) { return build_conn_object(std::exchange(op->socket_fd, NARI_INVALID_SOCKET), host, port); },
        net_error_result<TcpOperation>
    );
}

// TCP listen:
//  net.listen(port) -> Handle<Result<{ fd: int, port: int }, Error>>
//  resolving to server { fd, port, accept, close }.
//  port == 0 -> kernel-assigned ephemeral port (read back into server.port).
Value ScriptRuntime::builtin_net_listen(Value *argvals, size_t argc, const nari::CallExpr *) {
    int port = 0;
    if (argc >= 1) {
        port = static_cast<int>(argvals[0].as_number());
    }

    auto listen_op = std::make_shared<TcpOperation>(IOOperation::Type::TcpListen);
    listen_op->port = port;

    return submit_async_result(
        this, listen_op,
        [this](TcpOperation *op) {
            auto server_obj = Value::make_object();
            ObjectObj *obj_ptr = server_obj.get_obj_ptr();
            obj_ptr->set_field("fd", Value::make_int(adopt_socket(std::exchange(op->socket_fd, NARI_INVALID_SOCKET))));
            obj_ptr->set_field("port", Value::make_int(op->port));
            return server_obj;
        },
        net_error_result<TcpOperation>
    );
}

// accept a single connection from a server. server.accept() -> Handle<Result<{ fd: int, ip: string, port: int }, Error>>.
Value ScriptRuntime::builtin_net_accept(Value *argvals, size_t argc, const nari::CallExpr *) {
    int64_t fd = 0;
    if (!get_socket_fd(argvals, argc, 1, fd)) {
        return Value::none();
    }
    auto socket = find_socket(fd);

    auto accept_op = std::make_shared<TcpOperation>(IOOperation::Type::TcpAccept);
    accept_op->socket_owner = socket;
    accept_op->socket_fd = socket ? socket->fd : NARI_INVALID_SOCKET;

    return submit_async_result(
        this, accept_op,
        [this](TcpOperation *op) { return build_conn_object(std::exchange(op->client_fd, NARI_INVALID_SOCKET), op->client_ip, op->client_port); },
        net_error_result<TcpOperation>
    );
}

// Close a server socket. server.close() -> none.
Value ScriptRuntime::builtin_net_server_close(Value *argvals, size_t argc, const nari::CallExpr *call) {
    return builtin_net_conn_close(argvals, argc, call);
}

// Build the raw UDP socket data object. Prelude wraps it with closures.
Value ScriptRuntime::build_udp_socket_object(nari_socket_t fd, int port) {
    auto sock_obj = Value::make_object();
    ObjectObj *obj_ptr = sock_obj.get_obj_ptr();
    obj_ptr->set_field("fd", Value::make_int(adopt_socket(fd)));
    obj_ptr->set_field("port", Value::make_int(port));
    return sock_obj;
}

// UDP bind: net.udp_socket(port?) -> Handle<Result<{ fd: int, port: int }, Error>>
// resolving to { fd, port, send, recv, close }.
// port omitted or 0 -> ephemeral.
Value ScriptRuntime::builtin_udp_bind(Value *argvals, size_t argc, const nari::CallExpr *) {
    int port = 0;
    if (argc >= 1 && !argvals[0].is_none()) {
        port = static_cast<int>(argvals[0].as_number());
    }

    auto bind_op = std::make_shared<UdpOperation>(IOOperation::Type::UdpBind);
    bind_op->port = port;

    return submit_async_result(
        this, bind_op, [this](UdpOperation *op) { return build_udp_socket_object(std::exchange(op->socket_fd, NARI_INVALID_SOCKET), op->bound_port); },
        net_error_result<UdpOperation>
    );
}

// UDP send: sock.send(host, port, data) -> Handle<Result<int, Error>> resolving to bytes sent.
// argvals[0] is the socket object, argvals[1]=host, argvals[2]=port, argvals[3]=data.
Value ScriptRuntime::builtin_udp_send(Value *argvals, size_t argc, const nari::CallExpr *) {
    int64_t fd = 0;
    if (!get_socket_fd(argvals, argc, 4, fd)) {
        return Value::none();
    }
    auto socket = find_socket(fd);

    auto send_op = std::make_shared<UdpOperation>(IOOperation::Type::UdpSend);
    send_op->socket_owner = socket;
    send_op->socket_fd = socket ? socket->fd : NARI_INVALID_SOCKET;
    send_op->host = argvals[1].to_string();
    send_op->port = static_cast<int>(argvals[2].as_number());
    send_op->data = argvals[3].to_string();

    return submit_async_result(
        this, send_op, [](UdpOperation *op) { return Value::make_int(static_cast<int64_t>(op->data.size())); }, net_error_result<UdpOperation>
    );
}

// UDP recv: sock.recv(timeout_ms?) -> Handle<Result<{ data: string, ip: string, port: int }, Error>>
// resolving to { data, ip, port }.
// timeout_ms omitted or <0 -> blocks until a datagram is received or shutdown.
Value ScriptRuntime::builtin_udp_recv(Value *argvals, size_t argc, const nari::CallExpr *) {
    int64_t fd = 0;
    if (!get_socket_fd(argvals, argc, 1, fd)) {
        return Value::none();
    }
    auto socket = find_socket(fd);

    int timeout_ms = -1;
    if (argc >= 2 && !argvals[1].is_none()) {
        timeout_ms = static_cast<int>(argvals[1].as_number());
    }

    auto recv_op = std::make_shared<UdpOperation>(IOOperation::Type::UdpRecv);
    recv_op->socket_owner = socket;
    recv_op->socket_fd = socket ? socket->fd : NARI_INVALID_SOCKET;
    recv_op->timeout_ms = timeout_ms;

    return submit_async_result(
        this, recv_op,
        [](UdpOperation *op) {
            auto result = Value::make_object();
            ObjectObj *obj_ptr = result.get_obj_ptr();
            obj_ptr->set_field("data", Value::make_string(op->result_string));
            obj_ptr->set_field("ip", Value::make_string(op->from_ip));
            obj_ptr->set_field("port", Value::make_int(op->from_port));
            return result;
        },
        net_error_result<UdpOperation>
    );
}

// UDP close: sock.close() -> none.
Value ScriptRuntime::builtin_udp_close(Value *argvals, size_t argc, const nari::CallExpr *call) {
    return builtin_net_conn_close(argvals, argc, call);
}
#endif // !DISABLE_HTTP
