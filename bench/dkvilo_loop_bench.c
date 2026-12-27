// Microbenchmark emitted through dkvilo/tinyjit's C API.
//
// Build against an unmodified checkout:
//   clang -O2 -I/path/to/dkvilo-tinyjit bench/dkvilo_loop_bench.c -o /tmp/dkvilo_loop
//
// Notes:
// - Uses caller-saved x9..x14 because the library does not add a C-ABI
//   prologue/epilogue for callee-saved registers.
// - dkvilo's jit_branch_offset() is off by one for backward branches, so a
//   single NOP is placed immediately before each bound label.
// - Only backward branches are used; its forward-label relocation is not
//   implemented (which is why its own counter_example hangs).
#define TINY_JIT_IMPLEMENTATION
#include "tiny_jit.h"
#include <time.h>

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
  int outer = argc > 1 ? atoi(argv[1]) : 10000;
  int inner = argc > 2 ? atoi(argv[2]) : 20000;
  JITCompiler *jit = jit_init();
  if (!jit) return 2;

  double t0 = now_s();
  jit_load_int(jit, rx9, 0);        // outer counter
  jit_load_int(jit, rx10, outer);   // outer limit
  jit_load_int(jit, rx12, inner);   // inner limit
  jit_load_int(jit, rx14, 1);       // constant 1

  size_t outer_label = jit_create_label(jit);
  jit_emit(jit, 0xD503201F);        // NOP: compensate dkvilo branch offset -1
  jit_bind_label(jit, outer_label);
  jit_load_int(jit, rx13, 0);       // sum = 0
  jit_load_int(jit, rx11, 0);       // i = 0

  size_t inner_label = jit_create_label(jit);
  jit_emit(jit, 0xD503201F);        // NOP: compensate branch offset -1
  jit_bind_label(jit, inner_label);
  jit_emit(jit, arm64_add(rx13, rx13, rx11)); // sum += i
  jit_emit(jit, arm64_add(rx11, rx11, rx14)); // i++
  jit_compare(jit, rx11, rx12);
  jit_jump_if_not_equal(jit, inner_label);

  jit_emit(jit, arm64_add(rx9, rx9, rx14)); // outer++
  jit_compare(jit, rx9, rx10);
  jit_jump_if_not_equal(jit, outer_label);

  jit_emit(jit, arm64_mov(rx0, rx13));
  jit_emit(jit, arm64_ret());
  double t1 = now_s();
  int result = jit_execute_int(jit);
  double t2 = now_s();
  printf("outer=%d inner=%d result=%d compile_ms=%.3f exec_ms=%.3f code_insns=%zu\n",
         outer, inner, result, (t1 - t0) * 1e3, (t2 - t1) * 1e3,
         jit->code_size);
  jit_cleanup(jit);
  return 0;
}
