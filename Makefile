CC = gcc
NVCC := $(shell command -v nvcc 2> /dev/null)

# No -mavx2/-msse4.2: the SIMD tensor kernels are compiled for AVX2+FMA
# individually and chosen at run time (CPUID), so one binary runs on any
# x86-64 CPU, and the same flags work on ARM64.
#
# Hardening, as in CMakeLists.txt: stack canaries, checked string and memory
# calls, and on Linux a position-independent binary with read-only
# relocations. A compiler that already defines _FORTIFY_SOURCE keeps its
# own level.
HARDEN_CC = -fstack-protector-strong
ifeq ($(shell echo | $(CC) -O2 -dM -E - 2>/dev/null | grep -c _FORTIFY_SOURCE),0)
HARDEN_CC += -D_FORTIFY_SOURCE=2
endif
HARDEN_LD =
ifeq ($(shell uname),Linux)
HARDEN_CC += -fPIE
HARDEN_LD = -pie -Wl,-z,relro,-z,now
endif
CFLAGS = -O2 $(HARDEN_CC) $(HARDEN_LD) -lm -pthread -lssl -lcrypto
CFLAGS_ASAN = -O1 -g -lm -pthread -lssl -lcrypto -fsanitize=address -fno-omit-frame-pointer
CFLAGS_TSAN = -O1 -g -lm -pthread -lssl -lcrypto -fsanitize=thread -fno-omit-frame-pointer

FLEX = flex
BISON = bison

SRC_DIR = src
TOOLS_DIR = tools/gdu
BIN_DIR = bin

GLOWLANG_BIN = $(BIN_DIR)/glowlang
GDU_BIN = $(BIN_DIR)/gdu

# Hand-written runtime sources (the lexer and parser are generated; main.c holds main()).
RUNTIME_SRC = $(SRC_DIR)/lsp.c $(SRC_DIR)/arena.c $(SRC_DIR)/jit.c $(SRC_DIR)/opt.c $(SRC_DIR)/compiler.c \
              $(SRC_DIR)/vm.c $(SRC_DIR)/gc.c $(SRC_DIR)/stdlib.c $(SRC_DIR)/bigint.c $(SRC_DIR)/regex.c \
              $(SRC_DIR)/corelib.c $(SRC_DIR)/process.c $(SRC_DIR)/ffi.c $(SRC_DIR)/datetime.c \
              $(SRC_DIR)/blake3.c $(SRC_DIR)/websocket.c $(SRC_DIR)/embed.c $(SRC_DIR)/worker.c $(SRC_DIR)/perms.c \
              $(SRC_DIR)/fswatch.c $(SRC_DIR)/cgen.c $(SRC_DIR)/buffer.c $(SRC_DIR)/excel.c $(SRC_DIR)/xlsx.c $(SRC_DIR)/xlsx_zip.c
GENERATED_SRC = $(SRC_DIR)/lex.yy.c $(SRC_DIR)/glowlang.tab.c
LIB_SRC = $(GENERATED_SRC) $(RUNTIME_SRC)
ALL_SRC = $(SRC_DIR)/main.c $(LIB_SRC)
DEPS = $(SRC_DIR)/glowlang.l $(SRC_DIR)/glowlang.y $(SRC_DIR)/main.c $(RUNTIME_SRC) $(wildcard $(SRC_DIR)/*.h)

# A small C library tests/ffi_abi_test.glow calls through the FFI.
ifeq ($(shell uname),Darwin)
FFI_TESTLIB = $(BIN_DIR)/libffi_testlib.dylib
FFI_SHARED = -dynamiclib
else
FFI_TESTLIB = $(BIN_DIR)/libffi_testlib.so
FFI_SHARED = -shared -fPIC
endif

all: $(GLOWLANG_BIN) $(GDU_BIN) $(FFI_TESTLIB)

$(FFI_TESTLIB): tests/ffi/testlib.c
	mkdir -p $(BIN_DIR)
	$(CC) $(FFI_SHARED) -O1 tests/ffi/testlib.c -o $(FFI_TESTLIB)

LDFLAGS = -lsqlite3 -lz -ldl
ifeq ($(shell uname),Darwin)
LDFLAGS += -framework CoreServices   # fs.watch uses FSEvents
endif
CUDA_OBJ =

ifdef NVCC
CFLAGS += -DGLOW_USE_CUDA
LDFLAGS += -lcudart -lcublas
CUDA_OBJ = $(SRC_DIR)/cuda/tensor_ops.o

$(SRC_DIR)/cuda/tensor_ops.o: $(SRC_DIR)/cuda/tensor_ops.cu
	mkdir -p $(SRC_DIR)/cuda
	$(NVCC) -c $(SRC_DIR)/cuda/tensor_ops.cu -o $(SRC_DIR)/cuda/tensor_ops.o -O2
endif

define generate
	$(FLEX) -o $(SRC_DIR)/lex.yy.c $(SRC_DIR)/glowlang.l
	$(BISON) -Wnone -d -o $(SRC_DIR)/glowlang.tab.c $(SRC_DIR)/glowlang.y
endef

define clean-generated
	rm -f $(SRC_DIR)/lex.yy.c $(SRC_DIR)/glowlang.tab.c $(SRC_DIR)/glowlang.tab.h
endef

$(GLOWLANG_BIN): $(DEPS) $(CUDA_OBJ)
	mkdir -p $(BIN_DIR)
	$(generate)
	$(CC) $(ALL_SRC) $(CUDA_OBJ) -o $(GLOWLANG_BIN) $(CFLAGS) $(LDFLAGS)
	$(clean-generated)

# The test runner compares each test's output with tests/expected/.
test: $(GLOWLANG_BIN) $(FFI_TESTLIB)
	GLOWLANG_BIN=./$(GLOWLANG_BIN) ./scripts/run-tests.sh

test-sanitized: $(DEPS) $(FFI_TESTLIB)
	mkdir -p $(BIN_DIR)
	@echo "Building with AddressSanitizer..."
	$(generate)
	$(CC) $(ALL_SRC) -o $(BIN_DIR)/glowlang_asan $(CFLAGS_ASAN) $(LDFLAGS)
	@echo "Running tests with ASan..."
	ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_return=0 GLOWLANG_BIN=./$(BIN_DIR)/glowlang_asan ./scripts/run-tests.sh
	@echo "Building with ThreadSanitizer..."
	$(CC) $(ALL_SRC) -o $(BIN_DIR)/glowlang_tsan $(CFLAGS_TSAN) $(LDFLAGS)
	@echo "Running tests with TSan..."
	GLOWLANG_BIN=./$(BIN_DIR)/glowlang_tsan ./scripts/run-tests.sh
	$(clean-generated)

fuzz-parser: $(DEPS)
	mkdir -p $(BIN_DIR)
	$(generate)
	$(CC) tests/c_harness/fuzz_parser.c $(LIB_SRC) -o $(BIN_DIR)/fuzz_parser $(CFLAGS_ASAN) -DFUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION $(LDFLAGS)
	./$(BIN_DIR)/fuzz_parser
	$(clean-generated)

$(GDU_BIN): $(TOOLS_DIR)/gdu.c
	mkdir -p $(BIN_DIR)
	$(CC) $(TOOLS_DIR)/gdu.c -o $(GDU_BIN) $(CFLAGS) -lsqlite3

# Build and run a fuzz harness (call: $(call build-fuzz,harness_name))
define build-fuzz
	mkdir -p $(BIN_DIR)
	$(generate)
	$(CC) tests/c_harness/$(1).c $(LIB_SRC) -o $(BIN_DIR)/$(1) $(CFLAGS_ASAN) -DFUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION $(LDFLAGS)
	ASAN_OPTIONS=detect_leaks=0 ./$(BIN_DIR)/$(1)
	$(clean-generated)
endef

fuzz-string:
	$(call build-fuzz,fuzz_string)

fuzz-inputs:
	$(call build-fuzz,fuzz_inputs)

# Built without FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION, which leaves the
# network modules out so that fuzzed programs cannot open sockets: this
# harness runs no program text and needs http and ws_native.
fuzz-net:
	mkdir -p $(BIN_DIR)
	$(generate)
	$(CC) tests/c_harness/fuzz_net.c $(LIB_SRC) -o $(BIN_DIR)/fuzz_net $(CFLAGS_ASAN) $(LDFLAGS)
	ASAN_OPTIONS=detect_leaks=0 ./$(BIN_DIR)/fuzz_net
	$(clean-generated)

# Coverage-guided fuzzing of whole programs (clang's libFuzzer), seeded with
# the tests, for FUZZ_SECONDS. New inputs that reach new code are kept in
# fuzz-corpus/; a crash is saved as crash-<hash> and fails the run. Programs
# that loop or allocate without end are counted but do not fail it.
FUZZ_SECONDS ?= 300
fuzz-program: $(DEPS)
	mkdir -p $(BIN_DIR) fuzz-corpus
	$(generate)
	clang tests/c_harness/fuzz_program.c $(LIB_SRC) -o $(BIN_DIR)/fuzz_program -O1 -g -fsanitize=fuzzer,address -fno-omit-frame-pointer -pthread -lm -lssl -lcrypto $(LDFLAGS)
	$(clean-generated)
	cp tests/*.glow fuzz-corpus/
	rm -f crash-*
	# Fork mode exits with the code of the last program it skipped: 70 for
	# a timeout, 71 for running out of memory. What fails the run is a
	# crash-* file, or any other code (the fuzzer itself did not work).
	# A request for too much memory gives NULL, as it does outside ASan, so
	# the error a program gets for it is what runs.
	ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_return=0:allocator_may_return_null=1 ./$(BIN_DIR)/fuzz_program fuzz-corpus \
		-fork=2 -ignore_timeouts=1 -ignore_ooms=1 -timeout=5 -max_len=8192 -close_fd_mask=1 -max_total_time=$(FUZZ_SECONDS); \
	code=$$?; \
	if ls crash-* >/dev/null 2>&1; then echo "fuzz-program: found a crash, saved as $$(ls crash-*)"; exit 1; fi; \
	case $$code in 0|70|71) ;; *) echo "fuzz-program: the fuzzer exited with $$code"; exit $$code;; esac

# The TOML, YAML, CSV and INI readers in lib/, given valid files changed at
# random for FORMAT_SECONDS. A failing input is saved as
# fuzz-formats-<format>.txt and fails the run.
FORMAT_SECONDS ?= 120
fuzz-formats: $(GLOWLANG_BIN)
	./$(GLOWLANG_BIN) tools/fuzz/formats.glow $(FORMAT_SECONDS)

# Reports memory errors and undefined behaviour, and makes the fast copy of a
# loop at once instead of after 10,000 rounds.
$(BIN_DIR)/glowlang_ubsan: $(DEPS)
	mkdir -p $(BIN_DIR)
	$(generate)
	$(CC) $(ALL_SRC) -o $@ $(CFLAGS_ASAN) -DLOOP_HOT_ROUNDS=1 -fsanitize=undefined -fno-sanitize=alignment $(LDFLAGS)
	$(clean-generated)

# Random programs, compiled and interpreted, for JIT_SECONDS. One whose output
# differs is saved as fuzz-jit-SEED.glow and fails the run.
JIT_SECONDS ?= 60
fuzz-jit: $(BIN_DIR)/glowlang_ubsan
	python3 tools/fuzz/jit.py --glow $(BIN_DIR)/glowlang_ubsan --seconds $(JIT_SECONDS)

# Every built-in function and method with odd arguments. The seed is printed;
# give it again (BUILTINS_SEED=...) to repeat a run.
BUILTINS_SEED ?= $(shell date +%s)
fuzz-builtins: $(BIN_DIR)/glowlang_ubsan
	python3 tools/fuzz/builtins.py --glow $(BIN_DIR)/glowlang_ubsan --seed $(BUILTINS_SEED)

GZIP_SECONDS ?= 600
fuzz-gzip: tests/c_harness/fuzz_gzip.c src/gzip_codec.h
	mkdir -p $(BIN_DIR)
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer $< -o $(BIN_DIR)/fuzz_gzip -lz
	./$(BIN_DIR)/fuzz_gzip $(GZIP_SECONDS)

fuzz-all: fuzz-gzip fuzz-parser fuzz-string fuzz-inputs fuzz-net fuzz-program fuzz-formats fuzz-builtins fuzz-jit
	@echo "All fuzzers completed successfully."

# Standalone tools
tools: $(GDU_BIN)
	$(CC) tools/profiler/glow_profiler.c -o $(BIN_DIR)/glow_profiler -O2
	$(CC) tools/inspector/glow_inspector.c -o $(BIN_DIR)/glow_inspector -O2
	$(CC) tools/debugger/glow_debugger.c -o $(BIN_DIR)/glow_debugger -O2
	@echo "All tools built successfully."

# Static library for C/C++ host applications (src/glowlang_embed.h)
GLOWLANG_LIB = $(BIN_DIR)/libglowlang.a
EMBED_COMPILE_FLAGS = -O2 $(HARDEN_CC) -pthread -I$(SRC_DIR)

lib: $(DEPS) $(CUDA_OBJ)
	mkdir -p $(BIN_DIR) build/embed_obj
	$(generate)
	for f in $(LIB_SRC); do \
		o=build/embed_obj/$$(basename "$$f" .c).o; \
		$(CC) $(EMBED_COMPILE_FLAGS) -c "$$f" -o "$$o" || exit 1; \
	done
	rm -f $(GLOWLANG_LIB)
	ar rcs $(GLOWLANG_LIB) build/embed_obj/*.o $(CUDA_OBJ)
ifeq ($(shell uname),Linux)
	sh scripts/embed-zlib.sh "$(AR)" "$(GLOWLANG_LIB)" "$$($(CC) -print-file-name=libz.a)"
endif
	cp $(SRC_DIR)/glowlang_embed.h $(BIN_DIR)/
	rm -rf build/embed_obj
	$(clean-generated)

test-embed: lib $(FFI_TESTLIB) tests/embed/embed_test.c tests/embed/sandbox_test.c
	$(CC) -O2 -I$(SRC_DIR) tests/embed/sandbox_test.c $(GLOWLANG_LIB) -o $(BIN_DIR)/sandbox_test $(CFLAGS) $(LDFLAGS)
	./$(BIN_DIR)/sandbox_test
ifeq ($(shell uname),Linux)
	$(CC) -O2 -I$(SRC_DIR) tests/embed/excel_test.c $(GLOWLANG_LIB) -o $(BIN_DIR)/excel_test \
	    -Wl,--wrap=xlsx_write_row,--wrap=unlink $(CFLAGS) $(LDFLAGS)
	./$(BIN_DIR)/excel_test
endif
	$(CC) -O2 -I$(SRC_DIR) tests/embed/embed_test.c $(GLOWLANG_LIB) -o $(BIN_DIR)/embed_test $(CFLAGS) $(LDFLAGS)
	./$(BIN_DIR)/embed_test 2>$(BIN_DIR)/embed_test.err; rc=$$?; \
	if [ -s $(BIN_DIR)/embed_test.err ]; then cat $(BIN_DIR)/embed_test.err >&2; rm -f $(BIN_DIR)/embed_test.err; exit 1; fi; \
	rm -f $(BIN_DIR)/embed_test.err; exit $$rc

# glowlang build --c against the library (tests/compile_c/run.sh)
test-build-c: all lib
	tests/compile_c/run.sh

# Full verification pipeline
verify: all test test-embed
	@echo "All tests passed."

clean:
	rm -f $(GLOWLANG_BIN) $(GDU_BIN) $(GLOWLANG_LIB) $(BIN_DIR)/embed_test $(BIN_DIR)/excel_test bin/glowlang.js bin/glowlang.wasm
	rm -f bin/fuzz_* bin/glow_profiler bin/glow_inspector bin/glow_debugger
	rm -f bin/glowlang_asan bin/glowlang_tsan

# WebAssembly build: bin/glowlang.js + bin/glowlang.wasm. The script defines a
# factory, `GlowLang()`, whose instance runs the CLI with `callMain(["run", file])`.
# lib/ is embedded at /lib. One instance per run: callMain exits the runtime.
# OpenSSL comes from scripts/build-wasm-openssl.sh; SQLite from Emscripten's port.
# ffi.c is left out (no dlopen, and it needs 64-bit pointers).
WASM_OPENSSL ?= build/wasm-openssl
WASM_FLAGS = -O3 -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=8MB -sUSE_SQLITE3=1 -sUSE_ZLIB=1 \
             -sMODULARIZE=1 -sEXPORT_NAME=GlowLang -sINVOKE_RUN=0 -sEXIT_RUNTIME=1 \
             -sEXPORTED_RUNTIME_METHODS=callMain,FS -sENVIRONMENT=web,worker,node \
             --embed-file lib@/lib -I$(WASM_OPENSSL)/include \
             $(WASM_OPENSSL)/lib/libssl.a $(WASM_OPENSSL)/lib/libcrypto.a -lm

wasm: $(DEPS)
	mkdir -p $(BIN_DIR)
	test -f $(WASM_OPENSSL)/lib/libcrypto.a || scripts/build-wasm-openssl.sh $(WASM_OPENSSL)
	$(generate)
	emcc $(filter-out $(SRC_DIR)/ffi.c,$(ALL_SRC)) -o $(BIN_DIR)/glowlang.js $(WASM_FLAGS)
	$(clean-generated)

.PHONY: all lib test test-embed test-build-c test-sanitized fuzz-parser fuzz-string fuzz-inputs fuzz-net fuzz-program fuzz-formats fuzz-builtins fuzz-jit fuzz-gzip fuzz-all tools verify clean wasm
