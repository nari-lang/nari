# Standard Library

The Nari standard library provides high-level modules for common tasks. The
prelude globals are always loaded; other modules require explicit imports.

## Implicit globals

Every program gets these prelude globals without an import:

| Global | Purpose |
|---|---|
| `Math` | Numeric functions and constants |
| `Spawn` | Combinators over spawn handles |
| `Object`, `Array`, `String` | Extra helpers for those types |
| `Ok`, `Err`, `Some`, `None` | `Result` and `Option` constructors |
| `Error` | Standard error payload enum for fallible stdlib APIs (`Error::Variant`) |
| `Arch`, `OS`, `Endianness` | Host fact enums returned by `platform` (`OS::Linux`, `Arch::X86_64`, ...) |
| `EntryType` | Archive entry type enum returned by `Archive.list` (`EntryType::FileEntry`, ...) |
| `stdlib_version` | Standard library version string |

```nari
print(stdlib_version); // plain release version, e.g. "0.5.0" (`nari --version` may add a git hash)
```

The remaining modules are imported explicitly:

| Module | Import | Purpose |
|---|---|---|
| `fs` | `import fs from "std/fs";` | Files and directories (async) |
| `http` | `import http from "std/http";` | HTTP requests (async) |
| `net` | `import net from "std/net";` | TCP and UDP sockets |
| `JSON` | `import { JSON } from "std/serialization";` | Parse and serialise JSON |
| `platform` | `import platform from "std/platform";` | Host machine facts |
| `process` | `import process from "std/process";` | Arguments, standard input, exit, shell |
| `ffi` | `import ffi from "std/ffi";` | C foreign function interface |

Domain modules such as `Date`, `Map`/`Set`, `Regex`, `URL`, `Path`, `Random`,
`Hash`, `Archive`, `Hex`/`Base64`, `Logger`, and `uuid` are imported the same
way, for example `import { Date } from "std/date";`. Refer to
[stdlib-reference.md](stdlib-reference.md) for the module APIs.

## Math Module

Mathematical functions and utilities.

### Constants

- `Math.PI` - 3.141592653589793
- `Math.E` - 2.718281828459045

### Math.pow

Raise a number to a power.

```nari
Math.pow(2, 3);      // 8
Math.pow(10, 2);     // 100
```

**Note:** Can also use the `**` operator: `2 ** 3`

### Math.square

Square a number.

```nari
Math.square(5);      // 25
Math.square(10);     // 100
```

### Math.sqrt

Calculate square root.

```nari
Math.sqrt(16);       // 4
Math.sqrt(25);       // 5
Math.sqrt(2);        // 1.414...
```

### Math.abs

Get absolute value.

```nari
Math.abs(-5);        // 5
Math.abs(10);        // 10
Math.abs(-3.14);     // 3.14
```

### Math.min

Get the minimum of two numbers.

```nari
Math.min(5, 10);     // 5
Math.min(-3, 2);     // -3
```

### Math.max

Get the maximum of two numbers.

```nari
Math.max(5, 10);     // 10
Math.max(-3, 2);     // 2
```

### Additional functions

- `Math.clamp(n, lo, hi)` - Constrain `n` to the range `[lo, hi]`.
- `Math.round(n)` - Round to the nearest integer.
- `Math.floor(n)` - Round down to the nearest integer.
- `Math.ceil(n)` - Round up to the nearest integer.
- `Math.rand()` - Random float in `[0, 1)`.
- `Math.sin(x)`, `Math.cos(x)`, `Math.tan(x)` - Trigonometric functions (radians).
- `Math.atan(x)`, `Math.atan2(y, x)` - Inverse tangent functions.
- `Math.exp(x)` - `e` raised to the power `x`.
- `Math.log(x)` - Natural logarithm.
- `Math.log10(x)`, `Math.log2(x)` - Base-10 and base-2 logarithms.

```nari
print(Math.clamp(15, 0, 10));  // 10
print(Math.round(2.6));        // 3
print(Math.floor(2.9));        // 2
print(Math.ceil(2.1));         // 3
print(Math.log2(8));           // 3
```

### Example: Using math module

```nari
func calculateDistance(x1: number, y1: number, x2: number, y2: number) -> number {
    let dx = x2 - x1;
    let dy = y2 - y1;
    return Math.sqrt(Math.pow(dx, 2) + Math.pow(dy, 2));
}

let dist = calculateDistance(0, 0, 3, 4);
print("Distance: " + dist);  // 5
```

## fs Module

File system operations.

> **Important:** Most `fs` operations are **asynchronous**. The call returns an
> IO handle. Write the postfix `.await` to wait for it. Do not
> read `.value`; a handle has no such member and you get `null`.
>
> Most of them then give a `Result`, so call `.unwrap()` to get the value. The
> two exceptions are `fs.file_exists` and `fs.exists`, whose handles resolve
> directly to a plain boolean (not a `Result`); awaiting them is still required.
> `fs.is_directory`, `fs.is_symlink` and `fs.mkdir_all` are synchronous
> and return a boolean directly. `fs.rename` is synchronous and returns a `Result`.

| Call | Waiting gives |
|---|---|
| `fs.read_file(path)` | `Result<string, Error>` |
| `fs.read_file_bytes(path)` | `Result<bytes, Error>` |
| `fs.write_file(path, text)` | `Result<null, Error>` |
| `fs.append_file(path, text)` | `Result<null, Error>` |
| `fs.delete_file(path)` | `Result<bool, Error>` |
| `fs.list_dir(path)` | `Result<string[], Error>` |
| `fs.file_exists(path)` / `fs.exists(path)` | `bool` |
| `fs.is_directory(path)` | `bool`, synchronous |
| `fs.is_symlink(path)` | `bool`, synchronous |
| `fs.rename(source, destination)` | `Result`, synchronous |
| `fs.mkdir_all(path)` | `bool`, synchronous |

Paths containing NUL bytes are rejected before accessing the filesystem.
Operations returning `Result` give `Err`; boolean queries and `mkdir_all`
return `false` for invalid paths.

### fs.read_file

Read entire file contents. An empty file resolves to `Ok("")`. Read errors
resolve to `Err` rather than returning incomplete content. Contents are read
in binary mode, preserving NUL bytes and line endings.

```nari
fs.write_file("data.txt", "hello").await?; // ? is error propagation, .unwrap() also works.

let content = fs.read_file("data.txt").await?;
print(content);
```

**Parameters:** `path` - File path
**Returns:** `Handle<Result<string, Error>>`

### fs.read_file_bytes

Like `fs.read_file`, but resolves to the file's raw bytes as a byte array
instead of a string. `fs.write_file` and `fs.append_file` accept a bytes
content value and write it raw, so binary files round-trip exactly:

```nari
fs.write_file("data.bin", bytes([0, 255, 72])).await.unwrap();
let back = fs.read_file_bytes("data.bin").await.unwrap();  // bytes([0, 255, 72])
```

**Parameters:** `path` - File path
**Returns:** `Handle<Result<bytes, Error>>`

### fs.write_file

Write content to a file (overwrites existing). Open, write, flush, and close
errors resolve to `Err`. Success means the stream was flushed and closed; it
does not guarantee that the operating system has persisted the data to disk.

```nari
fs.write_file("output.txt", "Hello, World!").await.unwrap();
```

**Parameters:**
- `path` - File path
- `content` - Content to write

**Returns:** `Handle<Result<null, Error>>`

### fs.append_file

Append content to a file. Errors are reported in the same way as `fs.write_file`.

```nari
fs.append_file("log.txt", "New log entry\n").await?;
```

**Returns:** `Handle<Result<null, Error>>`

### fs.file_exists / fs.exists

Check if a file exists. `fs.exists` is an alias of `fs.file_exists`. Waiting
gives a plain boolean, not a `Result`.

```nari
if (fs.file_exists("config.json").await) {
    let config = fs.read_file("config.json").await?;
    print("Config loaded");
}
```

**Returns:** `Handle<bool>`

### fs.is_directory

Check if a path is a directory. **Synchronous** (returns a boolean directly).

```nari
if (fs.is_directory("/home/user/")) {
    print("It's a directory");
}
```

**Returns:** Boolean

### fs.is_symlink / fs.rename

`fs.is_symlink(path)` checks the link itself, including a broken link. On the
Windows 7 target it detects reparse points, including directory junctions.

`fs.rename(source, destination)` moves a file or directory and returns a `Result`.
It replaces an existing file where the filesystem permits it. Use paths on the
same filesystem for atomic replacement; cross-filesystem moves can fail.

```nari
fs.write_file("config.tmp", "ready").await.unwrap();
fs.rename("config.tmp", "config.txt").unwrap();
```

### fs.mkdir_all

Recursively create a directory (and any missing parents). **Synchronous.**

```nari
fs.mkdir_all("/tmp/a/b/c");
```

**Returns:** Boolean (success)

### fs.delete_file

Delete a file.

```nari
fs.delete_file("temp.txt").await.unwrap();
```

**Returns:** `Handle<Result<bool, Error>>`

### fs.list_dir

List directory contents.

```nari
let files = fs.list_dir(".").await.unwrap();
for (file in files) {
    print(file);
}
```

**Parameters:** `path` - Directory path
**Returns:** `Handle<Result<string[], Error>>`

## Standard Input

There is no `io` global. Standard input lives on `process.stdin`, and file
operations live on `fs`.

### process.stdin.read

Read everything until end of input.

```nari
let input = process.stdin.read();
print("You entered: " + input);
```

**Returns:** String

### process.stdin.read_line

Read one line, without the newline.

```nari
print("Enter your name: ");
let name = process.stdin.read_line();
print("Hello, " + name + "!");
```

**Returns:** String

### Example: File Processing

```nari
func processLogFile(filename: string) -> void {
    if (!fs.file_exists(filename).await) {
        print("File not found");
        return;
    }

    // read_file gives a Result, so unwrap it before you use the text
    let content = fs.read_file(filename).await.unwrap();
    let lines = content.split("\n");

    print("Processing " + to_string(lines.length()) + " lines");

    for (line in lines) {
        if (line.index_of("ERROR") != -1) {
            fs.append_file("errors.log", line + "\n").await;
        }
    }
}

processLogFile("app.log");
```

## platform Module

Information about the host platform.

- `platform.arch` - CPU `Arch` enum value (e.g. `Arch::X86_64`).
- `platform.os` - Operating system `OS` enum value (e.g. `OS::Linux`).
- `platform.endianness` - `Endianness::LittleEndian` or `Endianness::BigEndian`.
- `platform.jit` - `true` when the JIT is compiled in and usable in this process (also `false` if `NARI_DISABLE_JIT` is set, or the build used `-Ddisable_jit=true` or a bytecode-only target).
- `platform.hostname` - The machine's hostname.

```nari
if (platform.os == OS::Linux) {
    print("running on Linux/" + to_string(platform.arch));
}
```

## process Module

Process-level utilities.

- `process.argc` - Number of command-line arguments.
- `process.argv` - Array of command-line arguments.
- `process.exit(code)` - Terminate the process with an exit code.
- `process.exec(command)` - Run a shell command. The child writes straight to
  this program's output. The return value is the **exit code**, not the output.
- `process.getenv(name)` - Read an environment variable (returns `""` if unset).
- `process.stdin.read()` / `process.stdin.read_line()` - Read standard input.

```nari
let code = process.exec("echo hello");   // prints: hello
print(code);                             // 0
```

```nari
if (process.argc < 2) {
    print("usage: script <arg>");
    process.exit(1);
}
print(process.argv[1]);
```

## http Module

HTTP client functionality.

### http.fetch

Perform an HTTP request. Accepts a URL string and an optional options object
`{ method?, headers?, body?, max_bytes?, timeout_ms?, follow_redirects? }`.

`max_bytes` bounds the response body, including chunked responses. `timeout_ms`
bounds the complete request (0 leaves it unlimited). Both accept nonnegative
whole numbers. `follow_redirects` defaults to true, with at most five redirects;
set it to false for authenticated API calls that must stay on one endpoint.
Only HTTP(S) is supported, and HTTPS redirects cannot downgrade to HTTP.

The call returns a handle. Waiting on it gives a `Result`. Unwrap that to get the
response object, which has `status_code`, `body` and `headers`.

```nari
let result = http.fetch("https://api.example.com/data").await;
if (result.is_err()) {
    print("Request failed: " + to_string(result.unwrap_err()));
    return;
}

let response = result.unwrap();
print("Status: " + to_string(response.status_code));
print("Body: " + response.body);
```

`JSON.stringify` also gives a `Result`, so unwrap it before you use it as a body:

```nari
let posted = http.fetch("https://api.example.com/items", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
        name: "nari"
    }).unwrap()
}).await.unwrap();
```

**Parameters:** `url` - URL string, and an optional options object
**Returns:** `Handle<Result<{ status_code: int, body: string, headers: object }, Error>>`, where the response has:
- `status_code` - HTTP status code
- `body` - Response body as string
- `headers` - Response headers

### Example: API Client

```nari
func fetchUser(userId: number) -> Result<any, Error> {
    let url = "https://api.example.com/users/" + to_string(userId);

    let result = http.fetch(url).await;
    if (result.is_err()) {
        return Err(result.unwrap_err());
    }

    let response = result.unwrap();
    if (response.status_code == 200) {
        return Ok(response.body);
    }
    return Err(Error::InvalidInputError("Failed to fetch user: " + to_string(response.status_code)));
}

let userData = fetchUser(123);
if (userData.is_ok()) {
    print("User data: " + userData.unwrap());
} else {
    print("Error: " + to_string(userData.unwrap_err()));
}
```

## net Module

TCP and UDP networking.

The modern API is non-blocking and handle-based:

**TCP client/server:**
- `net.connect(host, port)` - Connect to a TCP server. Returns
  `Handle<Result<{ fd: int, ip: string, port: int }, Error>>`.
- `net.listen(port)` - Create a TCP listener (pass `null`/`0` for an ephemeral
  port). Returns `Handle<Result<{ fd: int, port: int }, Error>>`.
- `net.accept(server)` - Wait for one inbound connection. Returns
  `Handle<Result<{ fd: int, ip: string, port: int }, Error>>`. Loop to keep accepting.
- `net.read(conn, cb)` - Read one chunk; `cb(err, data)`.
- `net.write(conn, data)` - Write data. Returns `Handle<Result<null, Error>>`;
  await it to be sure the write finished.
- `net.close(conn)` - Close a connection.
- `net.close_server(server)` - Close a listener.

**UDP:**
- `net.udp_socket(port)` - Bind a UDP socket (`null`/`0` for ephemeral). Returns
  `Handle<Result<{ fd: int, port: int }, Error>>`.
- `net.udp_send(sock, host, port, data)` - Send a datagram. Returns
  `Handle<Result<int, Error>>`, the bytes sent.
- `net.udp_recv(sock, timeout_ms)` - Receive one datagram. Returns
  `Handle<Result<{ data: string, ip: string, port: int }, Error>>`. `timeout_ms`
  is optional (`null`/`0` blocks until shutdown).
- `net.udp_close(sock)` - Close a UDP socket.

### net.create_server

Create a TCP server. **Legacy blocking API** - it runs an internal accept and
yield loop on the main task until shutdown is requested. Prefer `net.listen` with
`net.accept` for new code.

Read and write go through the module functions `net.read` and `net.write`. A
connection object is plain data (`{ fd, ip, port }`) and has no methods.

```nari
func handleConnection(conn: object) -> void {
    net.read(conn, func(err, data) {
        if (err != null) {
            print("Read error: " + to_string(err));
            net.close(conn);
            return;
        }

        print("Received: " + data);

        net.write(conn, "Echo: " + data).await;
        net.close(conn);
    });
}

net.create_server(8080, handleConnection);
print("Server listening on port 8080");
```

**Parameters:**
- `port` - Port number to listen on
- `callback` - Function called for each connection

**Connection object:** plain data with `fd`, `ip` and `port`. It has no methods.
Use the module functions `net.read(conn, cb)`, `net.write(conn, data)` and
`net.close(conn)`.

### Example: Echo Server

```nari
func on_connection(conn: object) -> void {
    net.read(conn, func(err, data) {
        if (err != null) {
            print("Read error: " + to_string(err));
            net.close(conn);
            return;
        }

        net.write(conn, "Echo: " + data).await;
        net.close(conn);
    });
}

print("Echo server running on port 3000");
net.create_server(3000, on_connection);
```

## JSON Module

Parse and serialize JSON. Both functions give a `Result`, so unwrap before use.

### JSON.parse

Parse a JSON string into `Result<value, Error>`. `Ok` holds the value (object,
array, string, number, bool or null). Malformed input gives
`Err(Error::ParseError(message))`. It does not throw.

```nari
let obj = JSON.parse("{\"name\": \"Alice\", \"age\": 30}").unwrap();
print(obj.name);  // "Alice"

let bad = JSON.parse("{oops");
print(bad.is_err());       // true
print(bad.unwrap_err().message());   // "SyntaxError: JSON.parse failed: ..."
```

### JSON.stringify

Serialize a Nari value to `Result<string, Error>`. An optional second `indent`
argument (integer) enables pretty-printing.

```nari
print(JSON.stringify({ a: 1, b: [2, 3] }).unwrap());   // {"a":1,"b":[2,3]}
print(JSON.stringify({ a: 1 }, 2).unwrap());           // 2-space indent
```

## Spawn Module

Asynchronous operation utilities. See [Asynchronous Programming](08-async.md) for details.

### Spawn.map

Create spawn handles from an array.

```nari
let urls = ["https://api1.com", "https://api2.com"];
let handles = Spawn.map(urls, func(url) {
    return http.fetch(url);
});
```

### Spawn.all

Wait for every handle and give an array of their results.

```nari
let results = Spawn.all(handles);
```

### Spawn.race

Wait for the first handle to finish, whether it succeeded or failed. The result
is `{ index, duration, handle }`, where `index` points into the array you passed
and `duration` is in milliseconds.

```nari
let urls = ["https://example.com", "https://www.example.com"];
let handles = Spawn.map(urls, func(url) { return http.fetch(url); });

let winner = Spawn.race(handles);
print(urls[winner.index]);
print(winner.duration);                        // milliseconds
print(winner.value.unwrap().status_code);      // resolved value
```

### Spawn.any

Wait for the first handle that succeeds. The result has `index` and `duration`.
It panics if every handle fails.

```nari
let firstSuccess = Spawn.any(handles);
print(urls[firstSuccess.index]);
```

## yield Function

Yield control to the event loop.

```nari
func longTask() -> void {
    for (let i = 0; i < 1000000; i++) {
        if (i % 10000 == 0) {
            yield();  // Allow other tasks to run
        }
        // Do work...
    }
}
```

## Complete Example

```nari
// Math operations
print("sqrt(16) = " + to_string(Math.sqrt(16)));
print("5^2 = " + to_string(Math.pow(5, 2)));

// File I/O. fs calls are async, and most of them give a Result.
if (fs.file_exists("data.txt").await) {
    let data = fs.read_file("data.txt").await.unwrap();
    let lines = data.split("\n");
    print("File has " + to_string(lines.length()) + " lines");
}

// HTTP request (async)
spawn {
    let result = http.fetch("https://api.example.com/status").await;
    if (result.is_ok()) {
        print("API Status: " + to_string(result.unwrap().status_code));
    }
};

// Timers keep the event loop running until they are cleared
set_interval(func() {
    print("Tick...");
}, 5000);
```

## Next Steps

- [Built-in Functions](11-builtins.md) - Core global functions
- [Asynchronous Programming](08-async.md) - Spawn and async patterns
- [Modules](09-modules.md) - Creating your own modules
