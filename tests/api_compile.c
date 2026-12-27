#include "../src/tj.h"
#include "../src/runtime.h"

#include <stdio.h>
#include <string.h>

int main(void) {
  const char *src =
      "import \"tests/imports/sub/helper.tj\";\n"
      "print(triple(9));\n";
  char err[256];
  Program *p = tj_compile(src, strlen(src), err, sizeof(err));
  if (!p) {
    fprintf(stderr, "%s\n", err);
    return 1;
  }
  TjConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.enable_jit = false;
  cfg.jit_threshold = 64;
  VM *vm = tj_vm_new(p, cfg, stdout);
  if (!vm) {
    tj_program_free(p);
    return 2;
  }
  bool ok = tj_vm_run(vm);
  if (!ok) {
    fprintf(stderr, "%s\n", tj_vm_error(vm));
  }
  tj_vm_free(vm);
  tj_program_free(p);
  return ok ? 0 : 1;
}
