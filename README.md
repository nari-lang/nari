
<div align="center">
  <img src="./assets/wordmark-light.svg#gh-light-mode-only" />
  <img src="./assets/wordmark-dark.svg#gh-dark-mode-only" />
</div>

---

Nari is a statically typed scripting language designed for rapid development with support for asynchronous programming, first-class functions, and easy C interop through FFI. Nari is highly specialized and is most suitable for rapid prototyping.

> [!NOTE]
> Nari is in beta!
> Expect bugs, and expect features to be reworked or removed while I work to get it to 1.0.

<div align="center">
  <img src="https://img.shields.io/github/commit-activity/w/nari-lang/nari?style=flat" />
  <img src="https://img.shields.io/github/stars/nari-lang/nari?style=flat" />
</div>

---

## Installation

### Linux and macOS

The easiest way to install Nari is through [nariup](https://github.com/nari-lang/nariup), the toolchain manager for Nari.
```bash
curl -fsSL https://nari-lang.org/install-nariup.sh | sh
nariup # opens the menu
```

### Windows (manual)

There's no Windows installer yet, so install from the release archive:

1. Download `nari-<version>-windows-x86_64.zip` (or `-arm64.zip` on ARM) from
   the [Releases page](https://github.com/nari-lang/nari/releases).
2. Extract it somewhere stable, e.g. `C:\Program Files\Nari`.
3. Add that folder's `bin\` directory to your `PATH` so `nari` and `naric` are
   available from any terminal.

## Running Programs

Execute a Nari script file:

```bash
nari script.nari
```

Compile a script to bytecode:

```bash
naric script.nari -o script.naric
nari script.naric
```

On Linux (x86-64 and aarch64), Windows (x86-64 and arm64), and macOS
(x86-64 and arm64), compile a script directly to a native executable with
`naric --aot`:

```bash
naric --aot script.nari -o script
./script
```

The executable statically links the AOT runtime archives installed with `naric`.
On nariup installations, select the optional LLVM AOT backend during
install or run `nariup install --with-llvm` to enable `naric --aot`.
On Linux, `naric --aot` prefers `mold` when available, then falls back to
`ld.lld` and GNU `ld`. Set `NARI_AOT_LINKER` to `mold`, `lld`, or `ld`
(or a linker path) to force a specific linker.
On macOS, `naric --aot` loads LLVM 18+ from `NARI_LLVM_DYLIB`, the install
prefix, or Homebrew/MacPorts locations, and links directly with the macOS SDK
linker. Xcode Command Line Tools are required. Set `NARI_AOT_SDKROOT` or
`NARI_AOT_LINKER` to override the SDK or linker.
Fully native programs that do not reference runtime `eval()` link the smaller
interpreter-free runtime, while programs with interpreter fallbacks or `eval()`
link the full runtime. Use `--strict-aot` to reject interpreter fallbacks and `--verbose` to list them.
Pure-native AOT binaries embed compact static metadata, delete unreachable stdlib
and prelude code, and link only the builtins the program uses. 
Linux builds against libc++ also link without libc++ or libc++abi, depending only on libc and libm if used.

## Editor Support

See [EDITOR_SUPPORT.md](EDITOR_SUPPORT.md) for information on the VSCode extension, `nari-lsp`, debugging, syntax highlighting, and other editor integration.
For GDB breakpoints, see [docs/gdb-debugging.md](docs/gdb-debugging.md).

## Documentation

Comprehensive documentation is available in the [docs/](docs/) directory:

* [Language Overview](docs/01-overview.md): Introduction to Nari and its design philosophy
* [Syntax Basics](docs/02-syntax-basics.md): Variables, comments, and fundamental syntax
* [Data Types](docs/03-data-types.md): Primitives, arrays, objects, and type checking
* [Operators](docs/04-operators.md): Arithmetic, logical, comparison, and special operators
* [Control Flow](docs/05-control-flow.md): Conditionals, loops, and flow control
* [Functions](docs/06-functions.md): Function declarations, closures, and advanced patterns
* [Custom Types](docs/07-custom-types.md): Type declarations and annotations
* [Asynchronous Programming](docs/08-async.md): Spawn blocks and event loop usage
* [Modules](docs/09-modules.md): Import system and code organization
* [Error Handling](docs/10-error-handling.md): Value-based error handling with Result/Option
* [Built-in Functions](docs/11-builtins.md): Core globally available functions
* [Standard Library](docs/12-stdlib.md): System, math, I/O, HTTP, and networking modules
* [String Methods](docs/13-string-methods.md): String manipulation operations
* [Array Methods](docs/14-array-methods.md): Array utilities and transformations
* [Object Methods](docs/15-object-methods.md): Working with objects and maps
* [Generics and Enums](docs/16-generics-enums.md): Generic types and algebraic data types
* [C FFI](docs/17-ffi.md): Foreign function interface for calling C libraries
* [Classes](docs/18-classes.md): Object-oriented programming with classes
* [Bytecode](docs/19-bytecode.md): `.naric` files, verifier guarantees, and compiled module imports
* [Package Management](docs/19-package-management.md): `nari.toml` manifests, lockfiles, the shared store, and the separate `npkg` tool
* [Code Formatter](docs/20-formatter.md): `nari fmt` usage and style rules

## Examples

The [examples/](examples/) directory contains sample programs demonstrating various language features:

* `class_character.nari`: Character class implementation
* `class_library.nari`: Library management system using classes
* `generics_enums_example.nari`: Generic types and enum usage
* `http_client.nari`: HTTP client example
* `http_server.nari`: Simple HTTP server implementation
* `raylib_bouncing_ball.nari`: Graphics demo using Raylib via FFI
* `winapi_showcase.nari`: Windows API integration examples

## Development 

### Linux Build

```bash
./build_deps.sh
./build.sh
```

By default this creates a debug build in `build/debug/`:

* `build/debug/nari`
* `build/debug/naric`
* `build/debug/nari-lsp` when LSP support is enabled

For a release build:

```bash
./build.sh --release
```

Release artifacts are placed in `build/release/`.

#### System Dependencies (Distro Packaging)

To build against distro packages instead of Conan:

```bash
./build.sh --system-deps --release
```

Dependencies are resolved via pkg-config / the default linker paths, and the
build uses the system toolchain and standard library.

Preferred (system) packages:
- `libcurl` >= 7.68 built with its c-ares DNS backend
- `c-ares` >= 1.34
- `mbedtls` 3.x
- `libffi`
- `libarchive`
- `zlib`
- `asmjit`
- `replxx` (plus their headers).

Any dependency not found on the system is fetched and built automatically from
a Meson [wrap](https://mesonbuild.com/Wrap-dependency-system-manual.html) in
`subprojects/` (WrapDB for curl/zlib/libffi/libarchive, pinned Git + CMake for
asmjit/replxx/mbedtls/c-ares). A normal `--system-deps` build therefore succeeds even
on distros that do not package `asmjit` or `replxx`.

`asmjit` and `replxx` are also optional at the feature level: configure with
`-Ddisable_jit=true` / `-Ddisable_repl=true` to drop them entirely.

Packagers who need reproducible, network-isolated builds can control the
fallback with Meson's `--wrap-mode`:
- `--wrap-mode=nofallback`, never build subprojects, require system copies
  (missing `asmjit` errors, missing `replxx` just disables the REPL).
- `--wrap-mode=nodownload`, only use sources already vendored under
  `subprojects/` / `subprojects/packagecache/` (no network fetch).

Packaging scripts can also call Meson directly:

```bash
meson setup build --buildtype=release -Dsystem_deps=true
meson compile -C build
```

Artifacts land in `build/sysdeps-release/` when using `build.sh`.

#### Minimal Build (Embedded Systems)

For reduced binary size and memory usage, you can disable FFI and HTTP networking:

```bash
./build_minimal.sh
```

### Windows Build

Use the PowerShell build script from a normal PowerShell prompt:

```powershell
.\build.ps1  # debug
.\build.ps1 -Release  # release
.\build.ps1 -ClangCl  # clang-cl instead of MSVC
```

See [BUILD_WINDOWS.md](BUILD_WINDOWS.md) for detailed native Windows and Wine-based cross-build instructions.

### Android Build (Termux / Bionic)

Nari cross-compiles for `aarch64-linux-android` (API 24) with the NDK
clang wrappers. First build the static OpenSSL/curl/zlib deps, then configure
with the Android cross file (the bundled pkg-config wrapper keeps host
libraries out of the cross build):

```bash
./scripts/build-android-deps.sh
export PATH="$PWD/scripts:$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
meson setup build/android --cross-file toolchain/android-aarch64.txt \
  --buildtype=release -Dsystem_deps=true -Ddefault_library=static \
  -Dmimalloc=disabled -Db_lto=true -Db_ndebug=true
meson compile -C build/android
```

### WebAssembly Build

```bash
./build.sh --emscripten
```

This creates a WebAssembly build suitable for running in web browsers.

### Running the test suite

```bash
./run_tests.sh  # release build, default bytecode VM path
./run_tests.sh --debug  # debug build
```

## Implementation Details

Nari is implemented in C++20 and includes:

* Custom parser and abstract syntax tree representation
* Tree-walking interpreter and bytecode VM with runtime type checking
* Garbage collector for automatic memory management
* Class system with inheritance and encapsulation (see [Classes](docs/18-classes.md))
* Integration with libffi for dynamic C function calls
* Embedded standard library compiled into the interpreter binary

## License

This project is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE) for details.

However, despite being licensed under the GPL, you are more than welcome to contact me if you're interested in using Nari for a proprietary project. I'm open to discussing alternative licensing arrangements on a case-by-case basis, and I would love to see Nari used in a wide variety of projects, both open source and commercial!
