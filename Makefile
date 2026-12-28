# Default to the system C compiler (cc); override with `make CC=clang`.
CC ?= cc
CFLAGS ?= -std=c11 -Oz -DNDEBUG -Wall -Wextra -Werror
SIZE_CFLAGS ?= -ffunction-sections -fdata-sections \
	-fno-asynchronous-unwind-tables -fno-unwind-tables
LDFLAGS ?=
SIZE_LDFLAGS ?=
LDLIBS ?= -lm
THREAD_FLAGS ?= -pthread
SAN_CFLAGS ?= -std=c11 -O1 -g -DNDEBUG -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-sanitize=function \
	-fno-omit-frame-pointer
SAN_LDFLAGS ?= -fsanitize=address,undefined
IPC_CLI := tinyjit-ipc-cli
IPC_CLI_CFLAGS ?= -std=c11 -Os -DNDEBUG -Wall -Wextra -Werror \
	-fno-asynchronous-unwind-tables -fno-unwind-tables -fomit-frame-pointer
IPC_CLI_LDFLAGS ?=

SRC := src/compiler.c src/heap.c src/vm.c src/net.c src/json.c src/os.c src/ffi.c src/pthread_rt.c src/asm.c src/context.c src/imports.c src/module_cache.c src/ir.c src/jit_arm64.c src/zygote.c src/main.c
OBJ := $(SRC:.c=.o)
CACHE_TEST := tests/test_module_cache
CACHE_TEST_OBJ := $(filter-out src/main.o,$(OBJ))

.PHONY: all test clean ipc-cli sanitize

all: tj $(IPC_CLI)

tj: $(OBJ)
	$(CC) $(CFLAGS) $(SIZE_CFLAGS) $(OBJ) -o $@ $(LDFLAGS) \
		$(SIZE_LDFLAGS) $(THREAD_FLAGS) $(LDLIBS)

ipc-cli: $(IPC_CLI)

$(IPC_CLI): src/ipc_cli.c
	$(CC) $(IPC_CLI_CFLAGS) $(IPC_CLI_LDFLAGS) $< -o $@

src/%.o: src/%.c src/tj.h src/runtime.h src/asm.h src/context.h src/ir.h src/imports.h src/module_cache.h src/os.h src/ffi.h src/pthread_rt.h src/zygote.h
	$(CC) $(CFLAGS) $(SIZE_CFLAGS) $(THREAD_FLAGS) -c $< -o $@

ifeq ($(shell uname -s),Linux)
LDLIBS += -ldl
SIZE_LDFLAGS += -Wl,--gc-sections
IPC_CLI_LDFLAGS += -Wl,--gc-sections -Wl,--strip-all
else
SIZE_LDFLAGS += -Wl,-dead_strip -Wl,-x
IPC_CLI_LDFLAGS += -Wl,-dead_strip -Wl,-x
endif

test: tj $(IPC_CLI) $(CACHE_TEST)
	./tests/run.sh

# UBSAN's 'function' check reads type-hash metadata before indirect call
# targets; JIT code lives in raw mmap pages and has no such metadata, so it
# must be disabled for sanitizer builds.
sanitize:
	$(MAKE) clean
	$(MAKE) CC=clang CFLAGS="$(SAN_CFLAGS)" LDFLAGS="$(SAN_LDFLAGS)" \
		tj $(IPC_CLI) $(CACHE_TEST)
	ASAN_OPTIONS=detect_leaks=0 \
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ./tests/run.sh

$(CACHE_TEST): tests/test_module_cache.c $(CACHE_TEST_OBJ)
	$(CC) $(CFLAGS) $(SIZE_CFLAGS) $(THREAD_FLAGS) tests/test_module_cache.c \
		$(CACHE_TEST_OBJ) -o $@ $(LDFLAGS) $(SIZE_LDFLAGS) $(LDLIBS)

clean:
	rm -f $(OBJ) tj $(IPC_CLI) $(CACHE_TEST)
