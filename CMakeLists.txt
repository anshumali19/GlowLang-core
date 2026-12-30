cmake_minimum_required(VERSION 3.15)
project(GlowLang C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED True)

if(MSVC)
    # The code calls strdup, fileno and the other POSIX names on every
    # system; the MSVC runtime has them but marks them deprecated.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
    # Also disable some specific type conversion warnings to clear the build output
    add_compile_options(/wd4267 /wd4244 /wd4133 /wd4013 /wd4102)
    # Compiled recursion uses native stack frames. The runtime checks how much
    # stack is left and raises a recursion error before it runs out, but a big
    # reservation lets deep recursion reach the 65,500-call limit. Reserve
    # 512 MB (4 MB committed), as scripts/build-windows.ps1 does.
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /STACK:536870912,4194304")
    # Statically link the MSVC C runtime so the shipped .exe has no VCRUNTIME140
    # dependency. Combined with the x64-windows-static vcpkg triplet (OpenSSL +
    # SQLite + zlib as static libs) this produces a single self-contained binary that
    # runs on a clean Windows machine with no external DLLs. Requires CMP0091
    # (NEW as of CMake 3.15) for CMAKE_MSVC_RUNTIME_LIBRARY to take effect.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    # Control Flow Guard: an indirect call may only go to a function start,
    # so an overwritten function pointer cannot jump into the middle of
    # code. The JIT's code needs nothing: Windows makes memory turned
    # executable with VirtualProtect a valid target as a whole. /GS,
    # /DYNAMICBASE, /NXCOMPAT and /HIGHENTROPYVA are on by default.
    add_compile_options(/guard:cf)
    string(APPEND CMAKE_EXE_LINKER_FLAGS " /guard:cf")
    string(APPEND CMAKE_SHARED_LINKER_FLAGS " /guard:cf")
    if(CMAKE_C_COMPILER_ID MATCHES "Clang")
        # clang-cl (the release build, -T ClangCL): its interpreter is 5-16%
        # faster than MSVC's. -fno-ms-tls-guards drops the on-demand init
        # check clang-cl puts on every extern thread-local access (meant for
        # C++ thread_local; C has no dynamic init), which the VM does per call.
        add_compile_options(-fno-strict-aliasing "SHELL:-Xclang -fno-ms-tls-guards")
    endif()
endif()

if(APPLE)
    # The same reason as /STACK above: macOS gives the main thread 8 MB,
    # which deep recursion (tests/regress_recursion.glow, depth 50,000) used
    # up on Intel Macs before the 65,500-call limit. Reserve 64 MB, which is
    # within macOS's default hard stack limit.
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-stack_size,0x4000000")
endif()

# Set common compiler flags like in Makefile (clang-cl keeps MSVC's flags)
if((CMAKE_COMPILER_IS_GNUCC OR CMAKE_C_COMPILER_ID MATCHES "Clang") AND NOT MSVC)
    # Enable optimization by default for release
    set(CMAKE_C_FLAGS_RELEASE "-O2")
    set(CMAKE_C_FLAGS_DEBUG "-O1 -g -fsanitize=address -fno-omit-frame-pointer")
    # No -mavx2: the SIMD tensor kernels are compiled for AVX2+FMA one by one
    # and selected at run time (CPUID), so the binary runs on any x86-64 CPU.

    # Hardening, so a memory bug is harder to turn into an exploit: stack
    # canaries, checked string and memory calls, and on Linux a position-
    # independent binary whose relocations are read-only after loading.
    # Ubuntu's gcc does all of this by default; other compilers (clang,
    # Debian's and Fedora's gcc) do not. A compiler that already defines
    # _FORTIFY_SOURCE keeps its own level, which may be higher than 2.
    set(GLOW_HARDEN "-fstack-protector-strong")
    include(CheckCSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS "-O2")
    check_c_source_compiles("#ifndef _FORTIFY_SOURCE
#error not defined
#endif
int main(void) { return 0; }" GLOW_CC_FORTIFIES)
    unset(CMAKE_REQUIRED_FLAGS)
    if(NOT GLOW_CC_FORTIFIES)
        string(APPEND GLOW_HARDEN " -D_FORTIFY_SOURCE=2")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        string(APPEND GLOW_HARDEN " -fPIE")
        string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " -pie -Wl,-z,relro,-z,now")
        string(APPEND CMAKE_SHARED_LINKER_FLAGS_RELEASE " -Wl,-z,relro,-z,now")
    endif()
    string(APPEND CMAKE_C_FLAGS_RELEASE " ${GLOW_HARDEN}")
endif()

# Find external dependencies
find_package(Threads REQUIRED)
if(APPLE)
    # macOS has no OpenSSL of its own: link it in, so glowlang runs without
    # it and libglowlang.a can carry it for `glowlang build --c`.
    set(OPENSSL_USE_STATIC_LIBS TRUE)
endif()
find_package(OpenSSL REQUIRED)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # FindZLIB only gained ZLIB_USE_STATIC_LIBS in CMake 3.24.
    find_library(ZLIB_LIBRARY NAMES libz.a)
    if(NOT ZLIB_LIBRARY MATCHES "[.]a$")
        message(FATAL_ERROR "Linux builds need libz.a (zlib1g-dev)")
    endif()
endif()
find_package(ZLIB REQUIRED)
# vcpkg's own SQLite package tells its Release and Debug libraries apart.
# CMake's FindSQLite3 finds one file, and with Visual Studio (a multi-config
# generator) vcpkg searches its debug folder first, so Release builds got the
# Debug sqlite3.lib (and its debug C runtime).
find_package(unofficial-sqlite3 CONFIG QUIET)
if(TARGET unofficial::sqlite3::sqlite3)
    set(GLOW_SQLITE unofficial::sqlite3::sqlite3)
else()
    find_package(SQLite3 REQUIRED)
    # CMake 4.1 renamed FindSQLite3's target to SQLite3::SQLite3 and
    # deprecated SQLite::SQLite3, the only name older versions have.
    if(TARGET SQLite3::SQLite3)
        set(GLOW_SQLITE SQLite3::SQLite3)
    else()
        set(GLOW_SQLITE SQLite::SQLite3)
    endif()
endif()
include(CheckLanguage)
check_language(CUDA)
if(CMAKE_CUDA_COMPILER)
    enable_language(CUDA)
    find_package(CUDAToolkit)
endif()

# Find Flex and Bison
find_package(BISON REQUIRED)
find_package(FLEX REQUIRED)

# Generate Lexer and Parser once for the shared runtime library (glowlang_embed);
# both `glowlang` and `embed_test` link against it.
BISON_TARGET(GlowParser src/glowlang.y ${CMAKE_CURRENT_BINARY_DIR}/glowlang.tab.c COMPILE_FLAGS "-Wnone -d")
FLEX_TARGET(GlowLexer src/glowlang.l ${CMAKE_CURRENT_BINARY_DIR}/lex.yy.c)
ADD_FLEX_BISON_DEPENDENCY(GlowLexer GlowParser)

set(GLOW_SOURCES
    ${BISON_GlowParser_OUTPUTS}
    ${FLEX_GlowLexer_OUTPUTS}
    src/lsp.c
    src/arena.c
    src/jit.c
    src/opt.c
    src/compiler.c
    src/vm.c
    src/gc.c
    src/stdlib.c
    src/bigint.c
    src/regex.c
    src/corelib.c
    src/process.c
    src/ffi.c
    src/datetime.c
    src/blake3.c
    src/websocket.c
    src/embed.c
    src/worker.c
    src/perms.c
    src/fswatch.c
    src/cgen.c
    src/buffer.c
    src/excel.c
    src/xlsx.c
    src/xlsx_zip.c
)

if(CUDAToolkit_FOUND)
    add_compile_definitions(GLOW_USE_CUDA)
    list(APPEND GLOW_SOURCES src/cuda/tensor_ops.cu)
endif()

# Output binaries directly into the bin/ folder like the Makefile does
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# Runtime static library (used by both the CLI executable and C/C++ embedders)
add_library(glowlang_embed STATIC ${GLOW_SOURCES})
target_include_directories(glowlang_embed PUBLIC src PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(glowlang_embed PUBLIC
    Threads::Threads
    OpenSSL::SSL   # and OpenSSL::Crypto, which it links after itself
    ${GLOW_SQLITE}
    ZLIB::ZLIB
    ${CMAKE_DL_LIBS}
)
if(CUDAToolkit_FOUND)
    target_link_libraries(glowlang_embed PUBLIC CUDA::cudart CUDA::cublas)
endif()
if(NOT MSVC)
    target_link_libraries(glowlang_embed PUBLIC m)
    # bin/libglowlang.a with glowlang_embed.h beside it, as `make lib` leaves
    # them: `glowlang build --c` looks there, and the releases ship them. On
    # macOS it is made after glowlang (below), with OpenSSL in it.
    if(NOT APPLE)
        set_target_properties(glowlang_embed PROPERTIES OUTPUT_NAME glowlang
            ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)
    endif()
    add_custom_command(TARGET glowlang_embed POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/src/glowlang_embed.h ${CMAKE_SOURCE_DIR}/bin/)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_custom_command(TARGET glowlang_embed POST_BUILD
            COMMAND sh "${CMAKE_SOURCE_DIR}/scripts/embed-zlib.sh" "${CMAKE_AR}"
                    $<TARGET_FILE:glowlang_embed> "${ZLIB_LIBRARY}" VERBATIM)
    endif()
    if(APPLE)
        # fs.watch uses FSEvents.
        target_link_libraries(glowlang_embed PUBLIC "-framework CoreServices")
    endif()
else()
    # Static OpenSSL on Windows requires crypt32 (and ws2_32 for our sockets);
    # dbghelp symbolizes native backtraces in crash reports.
    target_link_libraries(glowlang_embed PUBLIC ws2_32 crypt32 dbghelp)
endif()

# Target: glowlang CLI
add_executable(glowlang src/main.c)
target_link_libraries(glowlang PRIVATE glowlang_embed)
if(MSVC)
    # Windows loads every imported DLL before main. These three are needed
    # only for a crash report (dbghelp), the system's root certificates
    # (crypt32) and OpenSSL's error dialogs (user32), so each is loaded the
    # first time one of its functions is called instead.
    target_link_options(glowlang PRIVATE /DELAYLOAD:dbghelp.dll /DELAYLOAD:crypt32.dll /DELAYLOAD:user32.dll)
    target_link_libraries(glowlang PRIVATE delayimp)
    target_sources(glowlang PRIVATE src/windows.manifest)
    # `glowlang build --c` links libglowlang.lib, found next to glowlang.exe
    # with glowlang_embed.h. It holds OpenSSL, SQLite and zlib as well, so the
    # Windows download can build programs without vcpkg.
    add_custom_command(TARGET glowlang POST_BUILD
        COMMAND ${CMAKE_AR} /NOLOGO /OUT:$<TARGET_FILE_DIR:glowlang>/libglowlang.lib
                $<TARGET_FILE:glowlang_embed> $<TARGET_FILE:OpenSSL::SSL>
                $<TARGET_FILE:OpenSSL::Crypto> $<TARGET_FILE:${GLOW_SQLITE}> $<TARGET_FILE:ZLIB::ZLIB>
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/src/glowlang_embed.h $<TARGET_FILE_DIR:glowlang>)
elseif(APPLE)
    if(ZLIB_LIBRARY MATCHES "[.]a$")
        set(GLOW_MAC_ZLIB "${ZLIB_LIBRARY}")
    endif()
    # The runtime and OpenSSL in one bin/libglowlang.a, as on Windows, so the
    # macOS download builds programs without Homebrew's OpenSSL. SQLite and
    # CoreServices come with macOS.
    add_custom_command(TARGET glowlang POST_BUILD
        COMMAND libtool -static -no_warning_for_no_symbols -o ${CMAKE_SOURCE_DIR}/bin/libglowlang.a
                $<TARGET_FILE:glowlang_embed> $<TARGET_FILE:OpenSSL::SSL> $<TARGET_FILE:OpenSSL::Crypto> ${GLOW_MAC_ZLIB})
endif()

# A small C library tests/ffi_abi_test.glow calls through the FFI, built next
# to glowlang (ffi_testlib.dll / libffi_testlib.so / libffi_testlib.dylib).
add_library(ffi_testlib SHARED tests/ffi/testlib.c)
set_target_properties(ffi_testlib PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# Target: gdu (from tools/gdu)
add_executable(gdu tools/gdu/gdu.c)
target_link_libraries(gdu PRIVATE ${GLOW_SQLITE} OpenSSL::SSL)
if(MSVC)
    # Static OpenSSL/SQLite on Windows require these system libs.
    target_link_libraries(gdu PRIVATE ws2_32 crypt32 advapi32 user32)
    target_sources(gdu PRIVATE src/windows.manifest)
endif()

# Other tools from Makefile
add_executable(glow_profiler tools/profiler/glow_profiler.c)
add_executable(glow_inspector tools/inspector/glow_inspector.c)
add_executable(glow_debugger tools/debugger/glow_debugger.c)

# C embedding API verification executable
add_executable(embed_test tests/embed/embed_test.c)
target_link_libraries(embed_test PRIVATE glowlang_embed)
