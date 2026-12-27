CC ?= clang
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Werror
LDFLAGS ?=
LDLIBS ?= -lm
THREAD_FLAGS ?= -pthread
IPC_CLI := tinyjit-ipc-cli
IPC_CLI_CFLAGS ?= -std=c11 -Os -DNDEBUG -Wall -Wextra -Werror \
	-fno-asynchronous-unwind-tables -fno-unwind-tables -fomit-frame-pointer
IPC_CLI_LDFLAGS ?=

SRC := src/compiler.c src/heap.c src/vm.c src/net.c src/json.c src/os.c src/ffi.c src/pthread_rt.c src/asm.c src/context.c src/imports.c src/module_cache.c src/ir.c src/jit_arm64.c src/zygote.c src/main.c
OBJ := $(SRC:.c=.o)
CACHE_TEST := tests/test_module_cache
CACHE_TEST_OBJ := $(filter-out src/main.o,$(OBJ))

.PHONY: all test clean bench binarytrees http-server merkletrees matrix nbody json-serde lru knucleotide kmp kmp500 kmp5000 kmp5000-recompile kmp5000-flow ipc-cli

all: tj $(IPC_CLI)

tj: $(OBJ)
	$(CC) $(CFLAGS) $(OBJ) -o $@ $(LDFLAGS) $(THREAD_FLAGS) $(LDLIBS)

ipc-cli: $(IPC_CLI)

$(IPC_CLI): src/ipc_cli.c
	$(CC) $(IPC_CLI_CFLAGS) $(IPC_CLI_LDFLAGS) $< -o $@

src/%.o: src/%.c src/tj.h src/runtime.h src/asm.h src/context.h src/ir.h src/imports.h src/module_cache.h src/os.h src/ffi.h src/pthread_rt.h src/zygote.h
	$(CC) $(CFLAGS) $(THREAD_FLAGS) -c $< -o $@

ifeq ($(shell uname -s),Linux)
LDLIBS += -ldl
IPC_CLI_LDFLAGS += -Wl,--gc-sections -Wl,--strip-all
else
IPC_CLI_LDFLAGS += -Wl,-dead_strip -Wl,-x
endif

test: tj $(IPC_CLI) $(CACHE_TEST)
	./tests/run.sh

$(CACHE_TEST): tests/test_module_cache.c $(CACHE_TEST_OBJ)
	$(CC) $(CFLAGS) $(THREAD_FLAGS) tests/test_module_cache.c $(CACHE_TEST_OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

bench: tj
	./bench/run.sh

binarytrees: tj
	./bench/binarytrees.sh

http-server: tj
	./bench/http_server.sh

merkletrees: tj
	./bench/merkletrees.sh

matrix: tj
	./bench/matrix.sh

nbody: tj
	./bench/nbody.sh

json-serde: tj
	./bench/json_serde.sh

lru: tj
	./bench/lru.sh

knucleotide: tj
	./bench/knucleotide.sh

kmp: tj
	./bench/kmp.sh

kmp500: tj
	./bench/kmp500.sh

kmp5000: tj
	./bench/kmp5000.sh

kmp5000-recompile: tj
	./bench/kmp5000_recompile.sh

kmp5000-flow: tj
	./bench/kmp5000_flow.sh

clean:
	rm -f $(OBJ) tj $(IPC_CLI) $(CACHE_TEST)
