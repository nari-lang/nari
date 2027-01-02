project(
    'nari',
    'cpp',
    'c',
    # The codebase is exception-free. Let Meson select the compiler-specific
    # flags, including /EHs-c- for MSVC and -fno-exceptions for GCC/Clang.
    default_options: ['cpp_std=c++17', 'c_std=c11', 'cpp_eh=none'],
    version: '0.6.2',
)

is_linux = host_machine.system() == 'linux'
is_windows = host_machine.system() == 'windows'
is_emscripten = host_machine.system() == 'emscripten'
is_wasm = is_emscripten or host_machine.cpu_family() == 'wasm32'
is_darwin = host_machine.system() == 'darwin'
macos_min_version = '11.0'

disable_ffi = get_option('disable_ffi')
disable_http = get_option('disable_http')
disable_jit = get_option('disable_jit')
bytecode_only = get_option('bytecode_only')
disable_repl = get_option('disable_repl') or is_emscripten or bytecode_only
disable_lsp = get_option('disable_lsp')
target_mcu = get_option('target_mcu')
windows_win7_compat = is_windows and get_option('windows_win7_compat')

# MCU target: force off everything that needs an OS or POSIX threads.
# Any feature flag already explicitly set is left alone
if target_mcu
    disable_ffi = true
    disable_http = true
    disable_jit = true
    disable_repl = true
endif

if bytecode_only
    disable_ffi = true
    disable_http = true
    disable_jit = true
    disable_repl = true
endif

cc = meson.get_compiler('cpp')
fs = import('fs')
cmake = import('cmake')

# we sometimes need to attempt to use our own wraps if the system doesn't have them and they don't use conan.
_wrap_mode = get_option('wrap_mode')

# conan --deployer=direct_deploy puts each package under:
#  <deploy-root>/<pkg>/{include,lib}
# The default deploy root is build/conan/direct_deploy, but callers can override it via a native/cross file
system_deps = get_option('system_deps')

conan_deploy = meson.get_external_property('conan_deploy_dir', 'build/conan/direct_deploy')
conan_deploy_abs = meson.project_source_root() / conan_deploy

conan_asmjit_libdir = [conan_deploy_abs / 'asmjit' / 'lib']
conan_mbedtls_libdir = [conan_deploy_abs / 'mbedtls' / 'lib']
conan_zlib_libdir = [conan_deploy_abs / 'zlib' / 'lib']
conan_curl_libdir = [conan_deploy_abs / 'libcurl' / 'lib']
conan_cares_libdir = [conan_deploy_abs / 'c-ares' / 'lib']
conan_ffi_libdir = [conan_deploy_abs / 'libffi' / 'lib']
conan_libarchive_libdir = [conan_deploy_abs / 'libarchive' / 'lib']

# Probe for replxx early so we can add -DDISABLE_REPL to cpp_args if it is unavailable
have_replxx = false
_replxx_lib = disabler()
if not disable_repl and system_deps
    _replxx_sys = cc.find_library('replxx', has_headers: 'replxx.hxx', required: false)
    if _replxx_sys.found()
        _replxx_lib = _replxx_sys
        have_replxx = true
    elif _wrap_mode != 'nofallback'
        # No system replxx: build from subprojects/replxx.wrap
        # repl is optional so the build can succeed even if we fail here.
        _replxx_sub = cmake.subproject('replxx')
        _replxx_lib = _replxx_sub.dependency('replxx')
        have_replxx = true
    else
        message('system replxx not found and --wrap-mode=nofallback set; REPL disabled (system_deps build)')
        disable_repl = true
    endif
elif not disable_repl
    replxx_candidates = [
        conan_deploy_abs / 'replxx' / 'lib' / 'replxx.lib',
        conan_deploy_abs / 'replxx' / 'lib' / 'replxx-static.lib',
        conan_deploy_abs / 'replxx' / 'lib' / 'libreplxx.lib',
        conan_deploy_abs / 'replxx' / 'lib' / 'libreplxx.a',
    ]

    foreach replxx_path : replxx_candidates
        if fs.exists(replxx_path)
            message('Using replxx from: ' + replxx_path)
            _replxx_lib = declare_dependency(
                compile_args: is_windows ? ['-DREPLXX_STATIC'] : [],
                link_args: [replxx_path],
            )
            have_replxx = true
            break
        endif
    endforeach

    if not have_replxx
        message('replxx not found in Conan deploy folder! REPL will not work.')
        disable_repl = true
    endif
endif

cpp_args = []
# No dynamic_cast/typeid anywhere in src/ or lsp/.
if cc.get_argument_syntax() == 'msvc'
    cpp_args += ['/GR-']
else
    cpp_args += ['-fno-rtti']
endif
if bytecode_only
    cpp_args += ['-DNARI_BYTECODE_ONLY']
endif
link_args = []
# Whether an LTO flag is already on the link line (release/target_mcu).
lto_enabled = false

# MSVC's standard library has its own exception switch
if cc.get_argument_syntax() == 'msvc' and get_option('cpp_eh') == 'none'
    cpp_args += ['-D_HAS_EXCEPTIONS=0']
endif

# link the libc++ runtime statically so the result depends only on glibc + libgcc_s
if get_option('static_libcxx')
    if not (cc.get_id() == 'clang' and is_linux)
        error('static_libcxx is only supported with clang on Linux')
    endif
    link_args += ['-nostdlib++', '-l:libc++.a', '-l:libc++abi.a', '--unwindlib=libgcc']
endif
if is_wasm and not is_emscripten
    # gex guests are single-process wasm32 programs; the cooperative paths
    # below are smaller and need no pthreads runtime.
    cpp_args += ['-DNO_THREADS']
endif
if is_darwin
    cpp_args += ['-mmacosx-version-min=' + macos_min_version]
    link_args += ['-mmacosx-version-min=' + macos_min_version]
    add_project_arguments(['-mmacosx-version-min=' + macos_min_version], language: 'c')
endif

if target_mcu
    # microcontroller target
    cpp_args += [
        '-DNARI_MCU',
        '-DNO_THREADS',
        '-ffunction-sections',
        '-fdata-sections',
        '-flto',
    ]
    link_args += ['-flto', '-Wl,--gc-sections', '-Wl,-s']
    lto_enabled = true
elif not is_wasm and get_option('buildtype') == 'release'
    if is_linux and cc.get_argument_syntax() != 'msvc'
        cpp_args += [
            '-ffunction-sections',
            '-fdata-sections',
            '-fno-asynchronous-unwind-tables',
            '-fno-unwind-tables',
        ]
        link_args += ['-Wl,--gc-sections', '-Wl,-s']
    elif is_darwin
        cpp_args += [
            '-ffunction-sections',
            '-fdata-sections',
            '-fno-asynchronous-unwind-tables',
            '-fno-unwind-tables',
        ]
        link_args += ['-Wl,-dead_strip']
    endif
endif
if disable_ffi
    cpp_args += ['-DDISABLE_FFI']
elif is_windows
    cpp_args += ['-DFFI_STATIC_BUILD']
endif
if disable_http
    cpp_args += ['-DDISABLE_HTTP']
endif
if disable_jit
    cpp_args += ['-DDISABLE_JIT']
else
    if not is_linux
        cpp_args += ['-DNARI_DISABLE_GDB_JIT']
    endif
endif
if disable_repl
    cpp_args += ['-DDISABLE_REPL']
endif
if windows_win7_compat
    cpp_args += [
        '-DNARI_WINDOWS_WIN7_COMPAT',
        '-DWINVER=0x0601',
        '-D_WIN32_WINNT=0x0601',
        '-DNTDDI_VERSION=0x06010000',
    ]
endif

# Link-time optimization for release builds. ThinLTO is the default: it links
# several times faster than full LTO at equal runtime performance and binary
# size (measured on this repo: nari link 9.9s -> 1.5s, clean build 21.8s ->
# 15.7s). Emscripten and MCU targets manage their own flags and are skipped.
if get_option('lto_mode') != 'none' and not is_wasm and not target_mcu and get_option('buildtype') == 'release'
    if cc.get_id() == 'clang'
        if get_option('lto_mode') == 'thin'
            lto_flag = '-flto=thin'
        else
            lto_flag = '-flto'
        endif
        cpp_args += [lto_flag]
        link_args += [lto_flag]
        lto_enabled = true
    elif cc.get_id() == 'gcc'
        # GCC has no ThinLTO mode; fall back to full LTO.
        message('lto_mode is set to thin/full but the compiler is GCC: using full LTO')
        cpp_args += ['-flto']
        link_args += ['-flto']
        lto_enabled = true
    else
        message('lto_mode is set but the compiler is not clang or GCC: LTO disabled')
    endif
endif

add_project_arguments(cpp_args, language: 'cpp')

# CLI --version gets the git hash when built in a repo.
# stdlib_version stays the plain release version.
cli_version_str = meson.project_version()
git_prog = find_program('git', required: false)
if git_prog.found()
    git_rev = run_command(git_prog, 'rev-parse', '--short', 'HEAD', check: false)
    if git_rev.returncode() == 0 and git_rev.stdout().strip() != ''
        git_status = run_command(git_prog, 'status', '--porcelain', check: false)
        git_suffix = git_rev.stdout().strip()
        if git_status.stdout().strip() != ''
            git_suffix += '+dirty'
        endif
        cli_version_str = cli_version_str + ' (' + git_suffix + ')'
    endif
endif
add_project_arguments('-DNARI_VERSION_STR="' + meson.project_version() + '"',
                      '-DNARI_CLI_VERSION_STR="' + cli_version_str + '"', language: 'cpp')

# TODO: I would be really really happy if someone could make this work with something else instead of python
python3 = find_program('python3', required: true)
embed_script = meson.current_source_dir() / 'tools' / 'embed_resource.py'
embed_std_modules_script = meson.current_source_dir() / 'tools' / 'embed_std_modules.py'
prelude_enums_script = meson.current_source_dir() / 'tools' / 'gen_prelude_enums.py'
stdlib_dir = meson.current_source_dir() / 'src' / 'stdlib'
prelude_input = stdlib_dir / 'std' / 'prelude.nari'
generated_dir = meson.current_build_dir() / 'generated'
generated_cpp_name = 'embedded_std_modules.cpp'
generated_cpp = generated_dir / generated_cpp_name

# Importable std/* modules. Each entry becomes `import { X } from "std/<name>";`.
std_module_names = [
    'archive',
    'collections',
    'date',
    'encoding',
    'hash',
    'http',
    'logger',
    'net',
    'path',
    'random',
    'regex',
    'serialization',
    'url',
    'uuid',
]

std_module_inputs = [prelude_input]
std_module_specs = []
foreach name : std_module_names
    module_path = stdlib_dir / 'std' / (name + '.nari')
    std_module_inputs += module_path
    std_module_specs += name + '=' + module_path
endforeach

# These four are native (see NATIVE_MODULE_* in builtin_lists.h).
# Their .d.nari files are declarations for the LSP only!
foreach name : ['fs', 'platform', 'process', 'ffi']
    decl_input = stdlib_dir / 'std' / (name + '.d.nari')
    std_module_inputs += decl_input
    std_module_specs += name + '=' + decl_input
endforeach

embed_target = custom_target(
    'embed-stdlib',
    input: std_module_inputs,
    output: generated_cpp_name,
    command: [python3, embed_std_modules_script, '@OUTPUT@', prelude_input]
    + std_module_specs,
    build_by_default: true,
)

prelude_enums_target = custom_target(
    'gen-prelude-enums',
    input: prelude_input,
    output: 'prelude_enum_data.cpp',
    command: [python3, prelude_enums_script, '@INPUT@', '@OUTPUT@'],
    build_by_default: true,
)

builtins_decls_input = meson.current_source_dir() / 'lsp' / 'builtins.d.nari'
builtins_decls_cpp_name = 'embedded_builtins.cpp'
builtins_decls_cpp = generated_dir / builtins_decls_cpp_name

embed_builtins_target = custom_target(
    'embed-builtins',
    input: builtins_decls_input,
    output: builtins_decls_cpp_name,
    command: [
        python3,
        embed_script,
        builtins_decls_input,
        '@OUTPUT@',
        'nari_embedded_builtins',
    ],
    build_by_default: not disable_lsp,
)

_nari_runtime_core = [
    'src/runtime.cpp',
    'src/builtins/core.cpp',
    'src/builtins/net.cpp',
    'src/builtins/http.cpp',
    'src/builtins/collections.cpp',
    'src/builtins/arrays.cpp',
    'src/builtins/bytes.cpp',
    'src/builtins/json.cpp',
    'src/builtins/strings.cpp',
    'src/builtins/regex.cpp',
    'src/builtins/modules_io.cpp',
    'src/builtins/ffi.cpp',
    'src/builtins/hash.cpp',
    'src/builtins/archive.cpp',
    'src/builtins/platform_gc.cpp',
    'src/bytecode/bytecode.cpp',
    'src/bytecode/bytecode_vm_exec.cpp',
    'src/bytecode/bytecode_vm_helpers.cpp',
    'src/bytecode/bytecode_vm_call.cpp',
    'src/bytecode/gdb_bridge.cpp',
    'src/fmt/formatter.cpp',
    'src/fmt/fmt_cli.cpp',
    'src/debugger.cpp',
    'src/dap/dap_server.cpp',
]

if bytecode_only
    _filtered = []
    foreach src : _nari_runtime_core
        if src != 'src/repl.cpp' and src != 'src/fmt/fmt_cli.cpp' and src != 'src/dap/dap_server.cpp' and src != 'src/debugger.cpp' and src != 'src/bytecode/gdb_bridge.cpp'
            _filtered += src
        endif
    endforeach
    nari_runtime_sources = _filtered
else
    nari_runtime_sources = ['src/repl.cpp'] + _nari_runtime_core
endif



# we still compile the ffi stub when disable_jit isn't set, because the stub provides ffi_reentry_depth.
if not disable_ffi or not disable_jit
    nari_runtime_sources += ['src/ffi.cpp']
endif

if not disable_jit
    nari_runtime_sources += [
        'src/aot/aot_runtime_helpers.cpp',
        'src/aot/aot_builtin_thunks.cpp',
        'src/jit/jit_helpers.cpp',
        'src/jit/runtime/session.cpp',
        'src/jit/jit_tls.cpp',
        'src/jit/trace/verify.cpp',
        'src/jit/trace/record.cpp',
        'src/jit/trace/lower.cpp',
        'src/jit/trace/opt.cpp',
        'src/jit/asmjit_jit.cpp',
        'src/jit/asmjit_jit_async.cpp',
        'src/jit/ir.cpp',
        'src/jit/ir_build.cpp',
        'src/jit/ir_emit_base.cpp',
        'src/jit/ir_emit_call.cpp',
        'src/jit/ir_emit_reg.cpp',
        'src/jit/ir_emit_stack.cpp',
        'src/jit/ir_emit_lower.cpp',
        'src/jit/ir_opt.cpp',
        'src/jit/ir_opt_blocks.cpp',
        'src/jit/gdb_jit.cpp',
        'src/jit/perf_jitdump.cpp',
    ]
endif

# In system_deps mode the headers come from pkg-config / the compiler's default search path
if not is_wasm and not system_deps
    inc_dirs = include_directories(
        conan_deploy / 'asmjit' / 'include',
        conan_deploy / 'mbedtls' / 'include',
        conan_deploy / 'zlib' / 'include',
        conan_deploy / 'libcurl' / 'include',
        conan_deploy / 'c-ares' / 'include',
        conan_deploy / 'libffi' / 'include',
        conan_deploy / 'replxx' / 'include',
        conan_deploy / 'libarchive' / 'include',
    )
else
    inc_dirs = []
endif

all_deps = []
if not meson.is_subproject() and not is_emscripten and not target_mcu
    all_deps += dependency('threads')
endif

# Optional: override glibc malloc with mimalloc, increases performance slightly
# when available; -Dmimalloc=disabled to opt out.
if get_option('mimalloc') != 'disabled'
    _mimalloc_lib = cc.find_library('mimalloc', static: true, required: false)
    if not _mimalloc_lib.found()
        _mimalloc_lib = cc.find_library('mimalloc', required: get_option('mimalloc') == 'enabled')
    endif
    if _mimalloc_lib.found()
        # Distro mimalloc archives are commonly built with LTO; a non-LTO
        # link then fails in mold ("unable to handle this LTO object file
        # because the -plugin option was not provided"). Keep the LTO
        # plugin enabled on the link line when LTO isn't already on.
        if not lto_enabled and cc.get_argument_syntax() != 'msvc'
            link_args += ['-flto']
        endif
        all_deps += [_mimalloc_lib]
    endif
endif

if not disable_jit
    if system_deps
        # prefer a system asmjit
        # if it is not installed, fall back to building the subproject/asmjit.wrap
        asmjit_dep = dependency('asmjit', required: false, allow_fallback: false)
        if not asmjit_dep.found()
            asmjit_dep = cc.find_library(
                'asmjit',
                has_headers: 'asmjit/asmjit.h',
                required: false,
            )
        endif
        if not asmjit_dep.found()
            if _wrap_mode == 'nofallback'
                error(
                    'system asmjit not found and --wrap-mode=nofallback forbids the '
                    + 'subproject fallback; install asmjit or drop nofallback.',
                )
            endif
            # Build from subprojects/asmjit.wrap
            _asmjit_options = cmake.subproject_options()
            _asmjit_options.add_cmake_defines({
                'ASMJIT_STATIC': 'ON',
                'ASMJIT_TEST': 'OFF',
            })
            _asmjit_sub = cmake.subproject('asmjit', options: _asmjit_options)
            asmjit_dep = _asmjit_sub.dependency('asmjit')
        endif
    else
        _asmjit_lib = cc.find_library('asmjit', dirs: conan_asmjit_libdir, required: false)
        if not _asmjit_lib.found()
            _asmjit_lib = cc.find_library('asmjit', required: true)
        endif

        asmjit_dep = declare_dependency(
            dependencies: [_asmjit_lib],
            compile_args: ['-DASMJIT_STATIC=ON'],
        )
    endif
    all_deps += [asmjit_dep]
endif

if not is_wasm and not disable_http and system_deps
    # system curl carries its own TLS/zlib.
    # prefer pkg-config/system libs and fall back to the WrapDB (curl) / git (mbedtls) subprojects
    _cares_dep = dependency('libcares', version: '>=1.34.0', required: false, allow_fallback: false)
    if not _cares_dep.found()
        if _wrap_mode == 'nofallback'
            error('c-ares >=1.34 is required for asynchronous DNS; install libcares or drop nofallback.')
        endif
        _cares_options = cmake.subproject_options()
        _cares_options.add_cmake_defines({
            'CARES_SHARED': 'OFF',
            'CARES_STATIC': 'ON',
            'CARES_BUILD_TOOLS': 'OFF',
            'CARES_BUILD_TESTS': 'OFF',
        })
        _cares_sub = cmake.subproject('c-ares', options: _cares_options)
        _cares_dep = _cares_sub.dependency('c-ares')
        meson.override_dependency('libcares', _cares_dep)
    endif
    # Probe separately from the subproject's dependency override: an installed
    # libcurl may use a blocking DNS backend and need the configured fallback.
    _libcurl_dep = dependency('libcurl', version: '>=7.68.0', method: 'pkg-config', required: false, allow_fallback: false)
    _curl_compatible = _libcurl_dep.found()
    if _curl_compatible and meson.can_run_host_binaries()
        _curl_dns_check = cc.run(
            '#include <curl/curl.h>\nint main() { auto *v = curl_version_info(CURLVERSION_NOW); return v && v->ares ? 0 : 1; }',
            dependencies: _libcurl_dep,
            name: 'system libcurl c-ares backend',
        )
        _curl_compatible = _curl_dns_check.compiled() and _curl_dns_check.returncode() == 0
    endif
    if not _curl_compatible
        if _wrap_mode == 'nofallback'
            error('libcurl >=7.68 with c-ares is required. Install a compatible libcurl or allow the configured fallback.')
        endif
        # The WrapDB build needs POSIX declarations hidden by strict C11 on
        # Unix (including getaddrinfo/EAI_MEMORY). Keep MSVC on its C11 mode.
        _curl_c_std = is_windows ? 'c11' : 'gnu11'
        _curl_sub = subproject('curl', default_options: [
            'c_std=' + _curl_c_std,
            'asynchdns=enabled',
            'asynchdns-resolver=ares',
            'tool=disabled',
            'tests=disabled',
            'unittests=disabled',
        ])
        _libcurl_dep = _curl_sub.get_variable('curl_dep')
    endif
    _sys_http = [_libcurl_dep, _cares_dep]
    # Probe the three mbedtls libs individually (pkg-config, then plain lib).
    _mbed_libs = []
    _mbed_missing = false
    foreach mbedlib : ['mbedtls', 'mbedx509', 'mbedcrypto']
        _mbed_pc = dependency(mbedlib, version: ['>=3.0', '<4.0'], required: false, allow_fallback: false)
        if not _mbed_pc.found()
            _mbed_pc = cc.find_library(mbedlib, has_headers: ['mbedtls/sha1.h', 'mbedtls/sha256.h'], required: false)
        endif
        if _mbed_pc.found()
            _mbed_libs += [_mbed_pc]
        else
            _mbed_missing = true
        endif
    endforeach
    if not _mbed_missing
        _sys_http += _mbed_libs
    else
        # At least one mbedtls lib is missing, build all three from subprojects/mbedtls.wrap (CMake).
        if _wrap_mode == 'nofallback'
            error(
                'system mbedtls (mbedtls/mbedx509/mbedcrypto) not found and '
                + '--wrap-mode=nofallback forbids the subproject fallback; '
                + 'install mbedtls or drop nofallback.',
            )
        endif
        _mbed_sub = cmake.subproject('mbedtls')
        _sys_http += [
            _mbed_sub.dependency('mbedtls'),
            _mbed_sub.dependency('mbedx509'),
            _mbed_sub.dependency('mbedcrypto'),
        ]
    endif
    http_dep = declare_dependency(dependencies: _sys_http)
    all_deps += [http_dep]
elif not is_wasm and not disable_http
    curl_lib = cc.find_library('curl', dirs: conan_curl_libdir, required: true)
    cares_lib = cc.find_library('cares', dirs: conan_cares_libdir, required: true)
    mbedtls_lib = cc.find_library('mbedtls', dirs: conan_mbedtls_libdir, required: true)
    mbedx509_lib = cc.find_library('mbedx509', dirs: conan_mbedtls_libdir, required: true)
    mbedcrypto_lib = cc.find_library('mbedcrypto', dirs: conan_mbedtls_libdir, required: true)
    zlib_name = is_windows ? 'zlib' : 'z'
    zlib_lib = cc.find_library(zlib_name, dirs: conan_zlib_libdir, required: true)
    http_sys = [zlib_lib]
    http_compile_args = []
    if is_windows
        http_compile_args += ['-DCURL_STATICLIB', '-DCARES_STATICLIB']
        foreach syslib : [
            'ws2_32',
            'wldap32',
            'crypt32',
            'normaliz',
            'advapi32',
            'user32',
            'bcrypt',
            'iphlpapi',
        ]
            http_sys += [cc.find_library(syslib, required: true)]
        endforeach
    elif is_darwin
        http_sys += cc.find_library('resolv', required: true)
        http_sys += dependency(
            'appleframeworks',
            modules: ['CoreFoundation', 'SystemConfiguration', 'Security'],
        )
    elif is_linux
        http_sys += cc.find_library('rt', required: true)
    endif
    http_dep = declare_dependency(
        dependencies: [curl_lib, cares_lib, mbedtls_lib, mbedx509_lib, mbedcrypto_lib] + http_sys,
        compile_args: http_compile_args,
    )
    all_deps += [http_dep]
endif

if not is_wasm and not disable_ffi
    if system_deps
        ffi_dep = dependency('libffi', required: false, allow_fallback: false)
        if not ffi_dep.found()
            ffi_dep = cc.find_library('ffi', has_headers: 'ffi.h', required: false)
        endif
        if not ffi_dep.found()
            # build from subprojects/libffi.wrap.
            ffi_dep = dependency('libffi', required: true)
        endif
    else
        ffi_dep = cc.find_library('ffi', dirs: conan_ffi_libdir, required: false)
        if not ffi_dep.found()
            ffi_dep = cc.find_library('ffi', required: true)
        endif
    endif
    all_deps += [ffi_dep]
endif

# libarchive (read + write, tar/gzip/zip).
if not is_wasm and system_deps
    # shared system libarchive links its own zlib
    libarchive_dep = dependency('libarchive', required: false, allow_fallback: false)
    if not libarchive_dep.found()
        libarchive_dep = cc.find_library('archive', has_headers: 'archive.h', required: false)
    endif
    if not libarchive_dep.found()
        # build from subprojects/libarchive.wrap.
        libarchive_dep = dependency('libarchive', required: true)
    endif
    all_deps += [libarchive_dep]
elif not is_wasm
    libarchive_lib = cc.find_library('archive', dirs: conan_libarchive_libdir, required: true)
    archive_extra = []
    archive_compile_args = []
    if disable_http
        archive_zlib_name = is_windows ? 'zlib' : 'z'
        archive_extra += [
            cc.find_library(archive_zlib_name, dirs: conan_zlib_libdir, required: true),
        ]
    endif
    if is_windows
        archive_compile_args += ['-DLIBARCHIVE_STATIC']
        foreach syslib : ['xmllite', 'bcrypt']
            archive_extra += [cc.find_library(syslib, required: false)]
        endforeach
    endif
    libarchive_dep = declare_dependency(
        dependencies: [libarchive_lib] + archive_extra,
        compile_args: archive_compile_args,
    )
    all_deps += [libarchive_dep]
endif

if have_replxx
    all_deps += [_replxx_lib]
endif

if is_wasm or is_windows
    platform_deps = []
elif is_darwin
    # macOS: dl is part of libSystem, libc++ is the default stdlib.
    platform_deps = []
else
    # libdl was merged into libc in glibc 2.34 (and is a stub on Bionic),
    # so treat it as optional where the platform no longer ships it.
    dl_dep = cc.find_library('dl', required: false)
    platform_deps = dl_dep.found() ? [dl_dep] : []
    if cc.has_header_symbol('version', '_LIBCPP_VERSION')
        _cxx_lib = cc.find_library('c++', required: true)
        platform_deps += [_cxx_lib]
    endif
endif

all_deps += platform_deps

if is_emscripten
    tests_dir = meson.project_source_root() / 'tests'
    shell_file = meson.project_source_root() / 'shell.html'
    link_args += [
        '--preload-file', tests_dir + '@/tests/',
        '--shell-file', shell_file,
        '-o', 'nari.html',
    ]
endif

# Shared frontend objects
nari_common_sources = [
    'src/nari_fs.cpp',
    'src/file_io.cpp',
    'src/io_pool.cpp',
    'src/io_event_loop.cpp',
    'src/parser.cpp',
    'src/parser/parse_core.cpp',
    'src/parser/parse_types.cpp',
    'src/parser/parse_function.cpp',
    'src/parser/parse_opt.cpp',
    'src/parser/parse_expr.cpp',
    'src/parser/parse_stmt.cpp',
    'src/parser/module_registry.cpp',
    'src/parser/parse_interp.cpp',
    'src/parser/parse_util.cpp',
    'src/parser/type_registry.cpp',
    'src/parser/module_resolver.cpp',
    'src/parser/lexer.cpp',
    'src/core_types.cpp',
    'src/gc.cpp',
    'src/json_dom.cpp',
    'src/type_checker/checker.cpp',
    'src/type_checker/types.cpp',
    'src/type_checker/builtins.cpp',
    'src/type_checker/generics.cpp',
    'src/type_checker/flow.cpp',
    'src/type_checker/expr.cpp',
    'src/bytecode/bytecode_compiler.cpp',
]

nari_common_sources += [prelude_enums_target]

if not target_mcu and not bytecode_only
    nari_common_sources += [
        'src/bytecode/bytecode_verify.cpp',
        'src/bytecode/bytecode_dump.cpp',
        embed_target,
    ]
endif

aot_msvc_libs = is_windows and cc.get_argument_syntax() == 'msvc'
# AOT runtime archives are linked directly by naric, not by Meson's LTCG
# link step. Keeping MSVC /GL objects would make the shipped archives huge.
# macOS also disables LTO here so direct ld64 linking does not need libLTO.
aot_lto_override = (aot_msvc_libs or is_darwin) ? ['b_lto=false'] : []

nari_common = static_library(
    'nari_common',
    nari_common_sources,
    include_directories: [
        inc_dirs,
        include_directories('src', 'src/bytecode', 'src/jit'),
    ],
    dependencies: all_deps,
    cpp_pch: aot_msvc_libs ? [] : 'src/nari_common_pch.h',
    override_options: aot_lto_override,
    install: is_linux or is_darwin,
)

nari_runtime = static_library(
    'nari_runtime',
    nari_runtime_sources,
    include_directories: [
        inc_dirs,
        include_directories('src', 'src/dap', 'src/bytecode', 'src/jit'),
    ],
    link_with: nari_common,
    cpp_pch: aot_msvc_libs ? [] : 'src/nari_pch.h',
    dependencies: all_deps,
    override_options: aot_lto_override,
    install: is_linux or is_darwin,
)

aot_supported_arch = host_machine.cpu_family() == 'x86_64' or host_machine.cpu_family() == 'aarch64'
# AOT runtime archives are linked directly by naric without sanitizer runtimes so i can't use asan
aot_sanitized = get_option('b_sanitize') != 'none'
aot_supported = (
    is_linux or is_darwin or aot_msvc_libs
) and aot_supported_arch and not disable_jit and not is_wasm and not aot_sanitized
if aot_supported
    # self-contained static AOT runtime libraries
    aot_uses_msvc_flags = aot_msvc_libs
    aot_uses_libcxx_shim = is_linux and cc.has_header_symbol('version', '_LIBCPP_VERSION')
    aot_no_libcxx_args = []
    if aot_uses_libcxx_shim
        aot_no_libcxx_args = [
            '-DNARI_AOT_NO_LIBCXX',
            '-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE',
            '-fno-stack-protector',
            '-fno-ident',
            '-fmerge-all-constants',
            '-fno-math-errno',
            '-fno-c++-static-destructors',
            '-include',
            meson.current_source_dir() / 'src/aot/aot_no_libcxx_extern.h',
        ]
    endif
    if aot_uses_msvc_flags
        aot_section_args = ['/Gy', '/Gw', '/GS-']
        nari_aot_min_cpp_args = [
            '/DNARI_AOT_NO_INTERPRETER',
            '/DDISABLE_HTTP',
            '/O1',
        ] + aot_section_args
        nari_aot_min_cold_cpp_args = nari_aot_min_cpp_args
        nari_aot_opt_cpp_args = [
            '/DNARI_AOT_NO_INTERPRETER',
            '/O2',
        ] + aot_section_args
        nari_aot_opt_cold_cpp_args = [
            '/DNARI_AOT_NO_INTERPRETER',
            '/O1',
        ] + aot_section_args
        nari_aot_opt_tiny_cpp_args = nari_aot_opt_cold_cpp_args
    else
        aot_pic_args = is_darwin ? ['-fPIC'] : ['-fno-pic', '-fno-pie']
        nari_aot_min_cpp_args = [
            '-DNARI_AOT_NO_INTERPRETER',
            '-DDISABLE_HTTP',
            '-ffunction-sections',
            '-fdata-sections',
            '-fno-asynchronous-unwind-tables',
            '-fno-unwind-tables',
            '-Oz',
        ] + aot_pic_args + aot_no_libcxx_args
        nari_aot_min_cold_cpp_args = nari_aot_min_cpp_args + ['-Oz']
        nari_aot_opt_cpp_args = [
            '-DNARI_AOT_NO_INTERPRETER',
            '-ffunction-sections',
            '-fdata-sections',
            '-fno-asynchronous-unwind-tables',
            '-fno-unwind-tables',
            '-Os',
        ] + aot_pic_args + aot_no_libcxx_args
        nari_aot_opt_cold_cpp_args = nari_aot_opt_cpp_args + ['-Oz']
        nari_aot_opt_tiny_cpp_args = nari_aot_opt_cpp_args + ['-Oz']
    endif
    # Pure AOT runtime never parses source, so only the type/module registries
    # and JSON DOM helpers are needed from the frontend/common layer.
    nari_common_min_cold_sources = [
        'src/nari_fs.cpp',
        'src/file_io.cpp',
        'src/parser/type_registry.cpp',
        'src/parser/module_registry.cpp',
        'src/json_dom.cpp',
    ]
    nari_common_min_hot_sources = [
        'src/core_types.cpp',
        'src/gc.cpp',
    ]
    nari_runtime_min_cold_sources = [
        'src/runtime.cpp',
        'src/builtins/core.cpp',
        'src/bytecode/bytecode.cpp',
        'src/bytecode/bytecode_vm_exec.cpp',
        'src/bytecode/bytecode_vm_helpers.cpp',
        'src/bytecode/bytecode_vm_call.cpp',
    ]
    nari_runtime_min_tiny_sources = [
        'src/aot/aot_runtime.cpp',
        'src/aot/aot_builtin_thunks.cpp',
        'src/builtins/net.cpp',
        'src/builtins/bytes.cpp',
        'src/builtins/modules_io.cpp',
        'src/builtins/platform_gc.cpp',
        'src/jit/runtime/session.cpp',
        'src/jit/jit_tls.cpp',
    ]
    if is_linux or is_darwin
        nari_runtime_min_tiny_sources += ['src/aot/aot_weak_stubs.cpp']
        if aot_uses_libcxx_shim
            nari_runtime_min_tiny_sources += ['src/aot/aot_cxx_shim.cpp']
        endif
    endif
    nari_runtime_min_hot_sources = [
        'src/aot/aot_runtime_helpers.cpp',
        'src/builtins/collections.cpp',
        'src/builtins/arrays.cpp',
        'src/builtins/json.cpp',
        'src/builtins/strings.cpp',
        'src/jit/jit_helpers.cpp',
    ]
    nari_aot_inc = [
        inc_dirs,
        include_directories('src', 'src/dap', 'src/bytecode', 'src/jit'),
    ]
    nari_common_min_cold = static_library(
        'nari_common_min_cold',
        nari_common_min_cold_sources,
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        cpp_pch: aot_msvc_libs ? [] : 'src/nari_common_pch.h',
        override_options: aot_lto_override,
        cpp_args: nari_aot_min_cold_cpp_args,
    )
    nari_common_min = static_library(
        'nari_common_min',
        nari_common_min_hot_sources,
        objects: nari_common_min_cold.extract_all_objects(recursive: false),
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        cpp_pch: aot_msvc_libs ? [] : 'src/nari_common_pch.h',
        override_options: aot_lto_override,
        cpp_args: nari_aot_min_cpp_args,
        install: is_linux or is_darwin,
    )
    nari_runtime_min_cold = static_library(
        'nari_runtime_min_cold',
        nari_runtime_min_cold_sources,
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        cpp_pch: aot_msvc_libs ? [] : 'src/nari_pch.h',
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_cold_cpp_args,
    )
    nari_runtime_min_tiny = static_library(
        'nari_runtime_min_tiny',
        nari_runtime_min_tiny_sources,
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        cpp_pch: aot_msvc_libs ? [] : 'src/nari_pch.h',
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_tiny_cpp_args,
    )
    aot_weak_stub_objects = []
    if is_windows
        aot_weak_stub_specs = [
            ['nari_aot_stub_io', 'src/aot/aot_weak_stubs_io.cpp'],
            ['nari_aot_stub_ffi', 'src/aot/aot_weak_stubs_ffi.cpp'],
            ['nari_aot_stub_http', 'src/aot/aot_weak_stubs_http.cpp'],
            ['nari_aot_stub_regex', 'src/aot/aot_weak_stubs_regex.cpp'],
            ['nari_aot_stub_archive', 'src/aot/aot_weak_stubs_archive.cpp'],
            ['nari_aot_stub_hash', 'src/aot/aot_weak_stubs_hash.cpp'],
        ]
        foreach stub_spec : aot_weak_stub_specs
            aot_stub_lib = static_library(
                stub_spec[0],
                [stub_spec[1]],
                include_directories: nari_aot_inc,
                dependencies: all_deps,
                override_options: aot_lto_override,
                cpp_args: nari_aot_opt_tiny_cpp_args,
            )
            aot_weak_stub_objects += aot_stub_lib.extract_all_objects(recursive: false)
        endforeach
    endif
    nari_runtime_min = static_library(
        'nari_runtime_min',
        nari_runtime_min_hot_sources,
        objects: [
            nari_runtime_min_cold.extract_all_objects(recursive: false),
            nari_runtime_min_tiny.extract_all_objects(recursive: false),
        ] + aot_weak_stub_objects,
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        cpp_pch: aot_msvc_libs ? [] : 'src/nari_pch.h',
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_cpp_args,
        install: is_linux or is_darwin,
    )
    nari_aot_opt_regex = static_library(
        'nari_aot_opt_regex',
        ['src/builtins/regex.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_cpp_args,
        install: is_linux or is_darwin,
    )
    aot_opt_http_args = nari_aot_opt_cold_cpp_args
    if is_windows
        aot_opt_http_args += ['-DCURL_STATICLIB', '-DCARES_STATICLIB']
    endif
    aot_opt_archive_args = nari_aot_opt_cpp_args
    if is_windows
        aot_opt_archive_args += ['-DLIBARCHIVE_STATIC']
    endif
    nari_aot_opt_archive = static_library(
        'nari_aot_opt_archive',
        ['src/builtins/archive.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: aot_opt_archive_args,
        install: is_linux or is_darwin,
    )
    nari_aot_opt_ffi = static_library(
        'nari_aot_opt_ffi',
        ['src/builtins/ffi.cpp', 'src/ffi.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_cpp_args,
        install: is_linux or is_darwin,
    )
    nari_aot_opt_hash = static_library(
        'nari_aot_opt_hash',
        ['src/builtins/hash.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_cpp_args,
        install: is_linux or is_darwin,
    )
    nari_aot_opt_http = static_library(
        'nari_aot_opt_http',
        ['src/builtins/http.cpp', 'src/aot/aot_io_bridge.cpp', 'src/io_pool.cpp', 'src/io_event_loop.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: aot_opt_http_args,
        install: is_linux or is_darwin,
    )
    nari_aot_opt_io = static_library(
        'nari_aot_opt_io',
        ['src/aot/aot_io_bridge.cpp', 'src/io_pool.cpp', 'src/io_event_loop.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: nari_aot_opt_cold_cpp_args + ['-DDISABLE_HTTP'],
        install: is_linux or is_darwin,
    )
    aot_full_entry_cpp_args = aot_uses_msvc_flags ? ['/Gy', '/Gw'] : ['-ffunction-sections', '-fdata-sections']
    nari_aot_full_entry = static_library(
        'nari_aot_full_entry',
        ['src/aot/aot_runtime.cpp'],
        include_directories: nari_aot_inc,
        dependencies: all_deps,
        override_options: aot_lto_override,
        cpp_args: aot_full_entry_cpp_args,
        install: is_linux or is_darwin,
    )
endif

nari_embedded_dep = declare_dependency(
    link_with: [nari_runtime, nari_common],
    include_directories: [
        inc_dirs,
        include_directories('src', 'src/dap', 'src/bytecode', 'src/jit'),
    ],
    dependencies: all_deps,
    compile_args: cpp_args,
)

if not meson.is_subproject()
executable(
    'nari',
    ['src/interpreter.cpp'],
    include_directories: [
        inc_dirs,
        include_directories('src', 'src/dap', 'src/bytecode', 'src/jit'),
    ],
    link_with: [nari_runtime, nari_common],
    cpp_pch: 'src/nari_pch.h',
    dependencies: all_deps,
    link_args: link_args,
    install: true,
)
endif

if not meson.is_subproject() and not is_emscripten and not target_mcu
    # Optimize naric and nari-lsp for size on release builds; nari_common stays at -O3.
    tool_size_args = []
    if get_option('buildtype') == 'release'
        if cc.get_id() == 'clang'
            tool_size_args = ['-Oz']
        elif cc.get_argument_syntax() == 'msvc'
            tool_size_args = ['/O1']
        else
            tool_size_args = ['-Os']
        endif
    endif

    naric_sources = [
        'src/naric.cpp',
    ]
    if aot_supported
        naric_sources += [
            'src/aot/aot_compiler.cpp',
            'src/aot/llvm/dyn.cpp',
            'src/aot/llvm/emitter/emitter.cpp',
            'src/aot/llvm/emitter/analysis.cpp',
            'src/aot/llvm/emitter/function_analysis.cpp',
            'src/aot/llvm/emitter/json_analysis.cpp',
            'src/aot/llvm/emitter/preamble.cpp',
            'src/aot/llvm/emitter/leaf.cpp',
            'src/aot/llvm/emitter/metadata.cpp',
            'src/aot/llvm/emitter/module.cpp',
            'src/aot/llvm/emitter/delegate.cpp',
            'src/aot/llvm/emitter/cases/arith.cpp',
            'src/aot/llvm/emitter/cases/call.cpp',
            'src/aot/llvm/emitter/cases/dynamic.cpp',
            'src/aot/llvm/emitter/cases/index.cpp',
            'src/aot/llvm/emitter/cases/object.cpp',
            'src/aot/llvm/emitter/cases/property.cpp',
            'src/aot/llvm/emitter/cases/string.cpp',
            'src/aot/llvm/emitter/cases/type.cpp',
        ]
    endif

    naric_deps = []
    if not is_windows
        naric_deps += platform_deps
    endif

    naric_link_with = [nari_common]
    naric_deps_all = naric_deps
    naric_cpp_args = []
    if aot_supported
        naric_link_with += [nari_runtime]
        naric_deps_all += all_deps
        naric_aot_build_dir = meson.current_build_dir().replace('\\', '/')
        naric_aot_conan_dir = ''
        if not is_wasm and not system_deps
            naric_aot_conan_dir = conan_deploy_abs
        endif
        naric_aot_conan_dir = naric_aot_conan_dir.replace('\\', '/')
        naric_cpp_args += [
            '-DNARI_HAVE_AOT',
            '-DNARI_AOT_BUILD_DIR="' + naric_aot_build_dir + '"',
            '-DNARI_AOT_CONAN_DIR="' + naric_aot_conan_dir + '"',
        ]
        if is_linux
            if aot_uses_libcxx_shim
                naric_cpp_args += ['-DNARI_AOT_LINK_LIBCXX=1']
            else
                naric_cpp_args += ['-DNARI_AOT_LINK_STDCXX=1']
            endif
        endif
    endif

    executable(
        'naric',
        naric_sources,
        include_directories: [inc_dirs, include_directories('src', 'src/bytecode', 'src/jit')],
        link_with: naric_link_with,
        dependencies: naric_deps_all,
        cpp_args: naric_cpp_args + tool_size_args,
        link_args: link_args + tool_size_args,
        install: true,
    )

    if not disable_lsp
        lsp_sources = [
            'lsp/lsp_server.cpp',
            'lsp/lsp_analysis.cpp',
            'lsp/lsp_handlers.cpp',
            'lsp/lsp_parse.cpp',
            'lsp/lsp_resolve.cpp',
            embed_builtins_target,
        ]

        lsp_deps = []
        if not is_windows
            lsp_deps += platform_deps
        endif

        lsp_inc_dirs = [include_directories('src', 'src/bytecode', 'src/jit')]
        if not is_emscripten
            lsp_inc_dirs += [inc_dirs]
        endif

        executable(
            'nari-lsp',
            lsp_sources,
            include_directories: lsp_inc_dirs,
            link_with: nari_common,
            cpp_args: tool_size_args,
            cpp_pch: 'src/nari_common_pch.h',
            dependencies: lsp_deps,
            link_args: link_args + tool_size_args,
            install: true,
        )
    endif
endif
