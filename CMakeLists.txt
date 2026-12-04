cmake_minimum_required(VERSION 3.15)
project(GlowLang C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED True)

if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    # Also disable some specific type conversion warnings to clear the build output
    add_compile_options(/wd4267 /wd4244 /wd4133 /wd4013 /wd4102)
    # Compiled recursion uses native stack frames. The runtime checks how much
    # stack is left and raises a recursion error before it runs out, but a big
    # reservation lets deep recursion reach the 65,500-call limit. Reserve
    # 512 MB (4 MB committed), as scripts/build-windows.ps1 does.
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /STACK:536870912,4194304")
    # Statically link the MSVC C runtime so the shipped .exe has no VCRUNTIME140
    # dependency. Combined with the x64-windows-static vcpkg triplet (OpenSSL +
    # SQLite as static libs) this produces a single self-contained binary that
    # runs on a clean Windows machine with no external DLLs. Requires CMP0091
    # (NEW as of CMake 3.15) for CMAKE_MSVC_RUNTIME_LIBRARY to take effect.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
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
endif()

# Find external dependencies
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
include(CheckLanguage)
check_language(CUDA)
if(CMAKE_CUDA_COMPILER)
    enable_language(CUDA)
    find_package(CUDAToolkit)
endif()

# Find Flex and Bison
find_package(BISON REQUIRED)
find_package(FLEX REQUIRED)

# Generate Lexer and Parser (separate output directory for glowlang_embed so
# parallel MSBuild/Ninja builds never run Bison or Flex on the same file).
BISON_TARGET(GlowParser src/glowlang.y ${CMAKE_CURRENT_BINARY_DIR}/glowlang.tab.c COMPILE_FLAGS "-Wnone -d")
FLEX_TARGET(GlowLexer src/glowlang.l ${CMAKE_CURRENT_BINARY_DIR}/lex.yy.c)
ADD_FLEX_BISON_DEPENDENCY(GlowLexer GlowParser)

file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/embed_gen)
BISON_TARGET(GlowEmbedParser src/glowlang.y ${CMAKE_CURRENT_BINARY_DIR}/embed_gen/glowlang.tab.c COMPILE_FLAGS "-Wnone -d")
FLEX_TARGET(GlowEmbedLexer src/glowlang.l ${CMAKE_CURRENT_BINARY_DIR}/embed_gen/lex.yy.c)
ADD_FLEX_BISON_DEPENDENCY(GlowEmbedLexer GlowEmbedParser)

# Hand-written runtime sources shared by glowlang and glowlang_embed
set(GLOW_RUNTIME_SOURCES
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
)

if(CUDAToolkit_FOUND)
    add_compile_definitions(GLOW_USE_CUDA)
    list(APPEND GLOW_RUNTIME_SOURCES src/cuda/tensor_ops.cu)
endif()

set(GLOW_SOURCES
    ${BISON_GlowParser_OUTPUTS}
    ${FLEX_GlowLexer_OUTPUTS}
    ${GLOW_RUNTIME_SOURCES}
)

set(GLOW_EMBED_SOURCES
    ${BISON_GlowEmbedParser_OUTPUTS}
    ${FLEX_GlowEmbedLexer_OUTPUTS}
    ${GLOW_RUNTIME_SOURCES}
)

# Output binaries directly into the bin/ folder like the Makefile does
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# Target: glowlang
add_executable(glowlang ${GLOW_SOURCES})

# Include directories
target_include_directories(glowlang PRIVATE src ${CMAKE_CURRENT_BINARY_DIR})

# Libraries to link
target_link_libraries(glowlang PRIVATE
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    SQLite::SQLite3
    ${CMAKE_DL_LIBS}
)

if(CUDAToolkit_FOUND)
    target_link_libraries(glowlang PRIVATE CUDA::cudart CUDA::cublas)
endif()

if(NOT MSVC)
    target_link_libraries(glowlang PRIVATE m)
else()
    # Static OpenSSL on Windows requires crypt32 (and ws2_32 for our sockets);
    # dbghelp symbolizes native backtraces in crash reports.
    target_link_libraries(glowlang PRIVATE ws2_32 crypt32 dbghelp)
endif()

# A small C library tests/ffi_abi_test.glow calls through the FFI, built next
# to glowlang (ffi_testlib.dll / libffi_testlib.so / libffi_testlib.dylib).
add_library(ffi_testlib SHARED tests/ffi/testlib.c)
set_target_properties(ffi_testlib PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# Target: gdu (from tools/gdu)
add_executable(gdu tools/gdu/gdu.c)
target_link_libraries(gdu PRIVATE SQLite::SQLite3 OpenSSL::Crypto OpenSSL::SSL)
if(MSVC)
    # Static OpenSSL/SQLite on Windows require these system libs.
    target_link_libraries(gdu PRIVATE ws2_32 crypt32)
endif()

# Other tools from Makefile
add_executable(glow_profiler tools/profiler/glow_profiler.c)
add_executable(glow_inspector tools/inspector/glow_inspector.c)
add_executable(glow_debugger tools/debugger/glow_debugger.c)

# Static library for C/C++ embedding (src/glowlang_embed.h) and its test
add_library(glowlang_embed STATIC ${GLOW_EMBED_SOURCES})
target_compile_definitions(glowlang_embed PRIVATE GLOW_EMBED)
target_include_directories(glowlang_embed PUBLIC src PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/embed_gen)
target_link_libraries(glowlang_embed PUBLIC
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    SQLite::SQLite3
    ${CMAKE_DL_LIBS}
)
if(CUDAToolkit_FOUND)
    target_link_libraries(glowlang_embed PUBLIC CUDA::cudart CUDA::cublas)
endif()
if(NOT MSVC)
    target_link_libraries(glowlang_embed PUBLIC m)
    set_target_properties(glowlang_embed PROPERTIES OUTPUT_NAME glowlang)
else()
    target_link_libraries(glowlang_embed PUBLIC ws2_32 crypt32 dbghelp)
endif()

add_executable(embed_test tests/embed/embed_test.c)
target_link_libraries(embed_test PRIVATE glowlang_embed)
