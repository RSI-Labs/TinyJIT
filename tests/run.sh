#!/bin/sh
# TinyJIT regression suite. Runs every case in interpreter and JIT mode and
# requires byte-for-byte identical program output.

set -u
cd "$(dirname "$0")/.."

TJ=./tj
IPC_CLI=./tinyjit-ipc-cli
TMP=$(mktemp -d "${TMPDIR:-/tmp}/tinyjit-tests.XXXXXX")
HTTP_PID=""
ZYGOTE_PID=""
CACHE_PIDS=""
cleanup() {
  if [ -n "$HTTP_PID" ]; then
    kill "$HTTP_PID" 2>/dev/null || true
  fi
  if [ -n "$ZYGOTE_PID" ]; then
    kill "$ZYGOTE_PID" 2>/dev/null || true
  fi
  for p in $CACHE_PIDS; do
    kill "$p" 2>/dev/null || true
  done
  rm -rf "$TMP"
}
trap cleanup EXIT HUP INT TERM

ARCH=$(uname -m)
JIT_HOST=0
case "$ARCH" in
  arm64|aarch64) JIT_HOST=1 ;;
esac

failures=0
case_count=0
error_count=0

fail() {
  echo "FAIL: $*" >&2
  failures=$((failures + 1))
}

STARTED_CACHE_PID=""
start_cache_daemon() {
  _sock=$1
  _max=$2
  _log=$3
  _dir=${4:-}
  _jobs=${5:-}
  if [ -n "$_dir" ] && [ -n "$_jobs" ]; then
    "$TJ" --cache-daemon "$_sock" --cache-max-bytes "$_max" \
      --cache-dir "$_dir" --cache-compile-jobs "$_jobs" \
      >"$_log.out" 2>"$_log.err" &
  elif [ -n "$_dir" ]; then
    "$TJ" --cache-daemon "$_sock" --cache-max-bytes "$_max" \
      --cache-dir "$_dir" >"$_log.out" 2>"$_log.err" &
  elif [ -n "$_max" ]; then
    "$TJ" --cache-daemon "$_sock" --cache-max-bytes "$_max" \
      >"$_log.out" 2>"$_log.err" &
  else
    "$TJ" --cache-daemon "$_sock" >"$_log.out" 2>"$_log.err" &
  fi
  STARTED_CACHE_PID=$!
  CACHE_PIDS="$CACHE_PIDS $STARTED_CACHE_PID"
  _i=0
  while [ "$_i" -lt 200 ]; do
    if [ -S "$_sock" ]; then
      return 0
    fi
    _i=$((_i + 1))
    sleep 0.02
  done
  return 1
}

stop_cache_daemon() {
  _pid=$1
  if [ -n "$_pid" ]; then
    kill "$_pid" 2>/dev/null || true
    wait "$_pid" 2>/dev/null || true
  fi
}

check_json() {
  python3 - "$1" "$2" <<'PY'
import json, sys
path, mode = sys.argv[1], sys.argv[2]
with open(path, "r", encoding="utf-8") as f:
    d = json.load(f)
if mode == "hot":
    assert d["execution"]["jit_available"] is True
    assert d["jit"]["funcs_jit"] > 0
    assert d["jit"]["calls"] > 0
    assert d["jit"]["code_bytes"] > 0
    assert d["jit"]["mapped_bytes"] > 0
    assert d["jit"]["mapped_bytes"] % 16384 == 0
    assert d["stack"]["capacity_bytes"] == d["stack"]["capacity_slots"] * 4
    assert d["heap"]["capacity_bytes"] == d["heap"]["capacity_words"] * 4
    assert d["totals"]["tracked_allocation_bytes"] > 0
elif mode == "cold":
    assert d["jit"]["mapped_bytes"] == 0
    assert d["jit"]["funcs_jit"] == 0
    assert d["jit"]["calls"] == 0
    assert d["jit"]["feedback_bytes"] == 0
    assert d["jit"]["feedback_funcs"] == 0
elif mode == "gc":
    assert d["heap"]["gc_count"] > 0
    assert d["heap"]["gc_minor_count"] > 0
    assert d["heap"]["allocations"] > 1000
    assert d["heap"]["objects"] < d["heap"]["allocations"]
    assert d["heap"]["capacity_bytes"] <= 4096
    assert d["jit"]["funcs_jit"] > 0
elif mode == "schema":
    for key in ("execution", "program", "jit", "stack", "heap", "totals",
                "module_cache"):
        assert key in d
    assert d["program"]["used_bytes"] <= d["program"]["capacity_bytes"]
    assert d["jit"]["code_bytes"] <= d["jit"]["arena_used_bytes"]
    assert d["jit"]["arena_used_bytes"] <= d["jit"]["mapped_bytes"]
    mc = d["module_cache"]
    assert mc["enabled"] is True
    assert mc["entries"] >= 1 and mc["bytes"] > 0
else:
    raise AssertionError(mode)
PY
}

for src in tests/cases/*.tj; do
  case_count=$((case_count + 1))
  name=$(basename "$src" .tj)
  expected="${src%.tj}.out"
  if [ ! -f "$expected" ]; then
    expected=/dev/null
  fi

  "$TJ" --no-jit "$src" >"$TMP/$name.int.out" 2>"$TMP/$name.int.err"
  rc_int=$?
  "$TJ" --jit-threshold 4 "$src" >"$TMP/$name.jit.out" 2>"$TMP/$name.jit.err"
  rc_jit=$?

  if [ "$rc_int" -ne 0 ]; then
    fail "$name: interpreter exited with $rc_int: $(cat "$TMP/$name.int.err")"
    continue
  fi
  if [ "$rc_jit" -ne 0 ]; then
    fail "$name: JIT mode exited with $rc_jit: $(cat "$TMP/$name.jit.err")"
    continue
  fi
  if ! cmp -s "$expected" "$TMP/$name.int.out"; then
    fail "$name: interpreter output differs from $expected"
    diff -u "$expected" "$TMP/$name.int.out" | sed -n '1,20p' >&2
    continue
  fi
  if ! cmp -s "$TMP/$name.int.out" "$TMP/$name.jit.out"; then
    fail "$name: JIT output differs from interpreter output"
    diff -u "$TMP/$name.int.out" "$TMP/$name.jit.out" | sed -n '1,20p' >&2
    continue
  fi

  if [ -f "${src%.tj}.jit" ] && [ "$JIT_HOST" -eq 1 ]; then
    "$TJ" --jit-threshold 4 --json "$src" \
      >"$TMP/$name.json.out" 2>"$TMP/$name.json.err"
    if ! cmp -s "$expected" "$TMP/$name.json.out"; then
      fail "$name: output changed while collecting JSON stats"
    elif ! check_json "$TMP/$name.json.err" hot; then
      fail "$name: expected real JIT compilation and calls"
    fi
  fi
  echo "ok   $name"
done

for src in tests/errors/*.tj; do
  error_count=$((error_count + 1))
  name=$(basename "$src" .tj)
  pattern=$(cat "${src%.tj}.err")
  for mode in interp jit; do
    if [ "$mode" = interp ]; then
      set -- --no-jit
    else
      set -- --jit-threshold 4
    fi
    "$TJ" "$@" "$src" >"$TMP/$name.$mode.out" 2>"$TMP/$name.$mode.err"
    rc=$?
    if [ "$rc" -eq 0 ]; then
      fail "$name ($mode): expected failure but exited 0"
    elif ! grep -F -- "$pattern" "$TMP/$name.$mode.err" >/dev/null; then
      fail "$name ($mode): stderr lacks '$pattern': $(cat "$TMP/$name.$mode.err")"
    fi
  done
  echo "ok   error/$name"
done

if [ "$JIT_HOST" -eq 1 ]; then
  # Default threshold is memory-first: a 10-iteration loop must stay cold.
  "$TJ" --json tests/cases/10_cold_loop.tj \
    >"$TMP/cold.out" 2>"$TMP/cold.json"
  if [ $? -ne 0 ] || ! check_json "$TMP/cold.json" cold; then
    fail "default threshold should leave a cold loop without JIT pages"
  fi

  "$TJ" --json --jit-threshold 4 --gc-end tests/cases/05_gc_stress.tj \
    >"$TMP/gc.out" 2>"$TMP/gc.json"
  if [ $? -ne 0 ] || ! check_json "$TMP/gc.json" gc; then
    fail "GC stress JSON invariants failed"
  fi

  "$TJ" --json --jit-threshold 4 tests/cases/06_osr_loop.tj \
    >"$TMP/schema.out" 2>"$TMP/schema.json"
  if [ $? -ne 0 ] || ! check_json "$TMP/schema.json" schema; then
    fail "JSON schema invariants failed"
  fi

  # preview_1: persistent feedback + guarded loop specialization/deopt,
  # transient SSA IR/register allocation, scalar replacement.
  "$TJ" --json --jit-threshold 4 tests/cases/39_loop_specialization.tj \
    >"$TMP/spec.out" 2>"$TMP/spec.json"
  if [ $? -ne 0 ]; then
    fail "loop specialization JSON run failed"
  else
    python3 - "$TMP/spec.json" <<'PY' || fail "loop specialization invariants failed"
import json, sys
d = json.load(open(sys.argv[1]))
j = d["jit"]
assert j["feedback_bytes"] > 0
assert j["feedback_funcs"] > 0
assert j["loop_specs"] >= 1
assert j["deopts"] >= 1
assert j["ir_funcs"] >= 1
assert j["ir_values"] > 0
PY
  fi
  "$TJ" --json --jit-threshold 4 tests/cases/40_scalar_replacement.tj \
    >"$TMP/scalar.out" 2>"$TMP/scalar.json"
  if [ $? -ne 0 ]; then
    fail "scalar replacement JSON run failed"
  else
    python3 - "$TMP/scalar.json" <<'PY' || fail "scalar replacement invariants failed"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["program"]["scalarized_objects"] >= 2
assert d["jit"]["ir_funcs"] >= 1
PY
  fi
  for rawcase in 51_raw_jit_loop_2cell 54_raw_loop_hoist_fallback 57_raw_loop_four_roots; do
    "$TJ" --json --jit-threshold 4 "tests/cases/$rawcase.tj" \
      >"$TMP/$rawcase.out" 2>"$TMP/$rawcase.json"
    if [ $? -ne 0 ]; then
      fail "$rawcase JSON run failed"
    fi
    python3 - "$TMP/$rawcase.json" <<'PY' || fail "$rawcase raw loop specialization invariants failed"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["jit"]["loop_specs"] >= 1
assert d["jit"]["ir_funcs"] >= 1
PY
  done
  "$TJ" --json --jit-threshold 4 tests/cases/55_native_fast_recursive.tj \
    >"$TMP/fastrec.out" 2>"$TMP/fastrec.json"
  if [ $? -ne 0 ]; then
    fail "native fast recursive JSON run failed"
  fi
  python3 - "$TMP/fastrec.json" <<'PY' || fail "native fast recursive invariants failed"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["jit"]["fast_funcs"] >= 2
assert d["jit"]["deopts"] >= 1
PY
  "$TJ" --json --jit-threshold 4 tests/cases/58_typed_loop_i32_u32_f32.tj \
    >/dev/null 2>"$TMP/typedloop.json"
  if [ $? -ne 0 ]; then
    fail "typed array loop specialization JSON run failed"
  fi
  python3 - "$TMP/typedloop.json" <<'PY' || fail "typed array loop specialization invariants failed"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["jit"]["loop_specs"] >= 3
assert d["jit"]["ir_funcs"] >= 3
PY
fi

# --check compiles without executing.
"$TJ" --check tests/cases/01_arithmetic.tj >"$TMP/check.out" 2>"$TMP/check.err"
if [ $? -ne 0 ] || [ -s "$TMP/check.out" ]; then
  fail "--check should compile successfully and print nothing"
fi

# Mandatory static type checking and inference are active in --check.
if "$TJ" --check tests/errors/type_annotation.tj \
    >"$TMP/check_type.out" 2>"$TMP/check_type.err"; then
  fail "--check should reject annotated type mismatches"
elif ! grep -F -- "type error: value does not match type" \
    "$TMP/check_type.err" >/dev/null; then
  fail "--check type diagnostic missing: $(cat "$TMP/check_type.err")"
fi
if "$TJ" --check tests/errors/type_i32_literal.tj \
    >"$TMP/check_type.out" 2>"$TMP/check_type.err"; then
  fail "--check should reject 29-bit int assigned to i32"
elif ! grep -F -- "type error: value does not match type 'i32'" \
    "$TMP/check_type.err" >/dev/null; then
  fail "--check i32 diagnostic missing: $(cat "$TMP/check_type.err")"
fi
if "$TJ" --check tests/errors/type_assign.tj \
    >"$TMP/check_type.out" 2>"$TMP/check_type.err"; then
  fail "--check should reject assignment to inferred int"
elif ! grep -F -- "type error: cannot assign value of type 'string'" \
    "$TMP/check_type.err" >/dev/null; then
  fail "--check inference diagnostic missing: $(cat "$TMP/check_type.err")"
fi

# stdin mode.
printf 'print(6 * 7);\n' | "$TJ" --no-jit - >"$TMP/stdin.out" 2>"$TMP/stdin.err"
if [ $? -ne 0 ] || [ "$(cat "$TMP/stdin.out")" != "42" ]; then
  fail "stdin execution failed"
fi

# import preprocessor: namespace import, relative nested imports, plain include.
for mode in jit interp; do
  if [ "$mode" = jit ]; then
    set -- --jit-threshold 4
  else
    set -- --no-jit
  fi
  "$TJ" "$@" tests/imports/main.tj >"$TMP/import.out" 2>"$TMP/import.err"
  if [ $? -ne 0 ] || [ "$(cat "$TMP/import.out")" != "$(printf '13 12\n11')" ]; then
    fail "import namespace test ($mode) failed: $(cat "$TMP/import.err")"
  fi
  "$TJ" "$@" tests/imports/plain.tj >"$TMP/import.out" 2>"$TMP/import.err"
  if [ $? -ne 0 ] || [ "$(cat "$TMP/import.out")" != "21" ]; then
    fail "plain import test ($mode) failed: $(cat "$TMP/import.err")"
  fi
  "$TJ" "$@" tests/imports/named.tj >"$TMP/import.out" 2>"$TMP/import.err"
  if [ $? -ne 0 ] ||
     [ "$(cat "$TMP/import.out")" != "13 10 12 6 15" ]; then
    fail "named/dynamic import test ($mode) failed: $(cat "$TMP/import.err")"
  fi
  "$TJ" "$@" tests/imports/stdlib_test.tj >"$TMP/import.out" 2>"$TMP/import.err"
  if [ $? -ne 0 ] || ! cmp -s tests/imports/stdlib_test.out "$TMP/import.out"; then
    fail "stdlib import test ($mode) failed: $(cat "$TMP/import.err")"
  fi
done

# stdin imports resolve relative to the current directory, and TJ_PATH package
# lookup works for bare module names.
printf 'import "tests/imports/sub/helper.tj";\nprint(triple(8));\n' |
  "$TJ" --no-jit - >"$TMP/import.out" 2>"$TMP/import.err"
if [ $? -ne 0 ] || [ "$(cat "$TMP/import.out")" != "24" ]; then
  fail "stdin import failed: $(cat "$TMP/import.err")"
fi
mkdir -p "$TMP/pkg"
printf 'export fn answer() { return 77; }\n' >"$TMP/pkg/mypkg.tj"
printf 'import "mypkg" as M;\nprint(M.answer());\n' |
  TJ_PATH="$TMP/pkg" "$TJ" --no-jit - >"$TMP/import.out" 2>"$TMP/import.err"
if [ $? -ne 0 ] || [ "$(cat "$TMP/import.out")" != "77" ]; then
  fail "TJ_PATH package import failed: $(cat "$TMP/import.err")"
fi

# C FFI: shared library loading, scalar/string/struct calls, nested struct
# layout, and JIT caller fallback.  The host thunk is ARM64-specific.
if [ "$JIT_HOST" -eq 1 ]; then
  CC_BIN="${CC:-cc}"
  case "$(uname -s)" in
    Darwin) FFI_EXT=dylib ;;
    *) FFI_EXT=so ;;
  esac
  FFI_LIB="$TMP/libhelper.$FFI_EXT"
  if "$CC_BIN" -shared -fPIC -O2 -o "$FFI_LIB" tests/ffi/helper.c; then
    sed "s|@LIB@|$FFI_LIB|g" tests/ffi/main.tj >"$TMP/ffi.tj"
    for mode in jit interp; do
      if [ "$mode" = jit ]; then
        set -- --jit-threshold 4
      else
        set -- --no-jit
      fi
      "$TJ" "$@" "$TMP/ffi.tj" >"$TMP/ffi.out" 2>"$TMP/ffi.err"
      if [ $? -ne 0 ] || ! cmp -s tests/ffi/main.out "$TMP/ffi.out"; then
        fail "FFI test ($mode) failed: $(cat "$TMP/ffi.err")"
      fi
    done
  else
    fail "could not compile FFI test helper library"
  fi
fi

# Local HTTP client round-trip (GET and POST) using the builtin http client.
cat >"$TMP/http_fixture.py" <<'PY'
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import sys, os

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def setup(self):
        super().setup()
        with open(sys.argv[2], "ab") as f:
            f.write(b"x")

    def do_GET(self):
        body = b"pong" if self.path == "/ping" else b"missing"
        self.send_response(200 if self.path == "/ping" else 404)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        data = self.rfile.read(n)
        body = b"got:" + data
        self.send_response(201)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass

srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
with open(sys.argv[1], "w", encoding="utf-8") as f:
    f.write(str(srv.server_address[1]))
srv.serve_forever()
PY
python3 "$TMP/http_fixture.py" "$TMP/http.port" "$TMP/http.conns" >/dev/null 2>&1 &
HTTP_PID=$!
port=""
for _ in $(seq 1 100); do
  if [ -s "$TMP/http.port" ]; then
    port=$(cat "$TMP/http.port")
    break
  fi
  sleep 0.05
done
if [ -n "$port" ]; then
  printf 'let g = http_get("http://127.0.0.1:%s/ping", 5000);\nprint(g.status, g.body);\nlet p = http_post("http://127.0.0.1:%s/echo", "abc", 5000);\nprint(p.status, p.body);\n' "$port" "$port" >"$TMP/http_client.tj"
  for mode in jit interp; do
    if [ "$mode" = jit ]; then
      set -- --jit-threshold 4
    else
      set -- --no-jit
    fi
    "$TJ" "$@" "$TMP/http_client.tj" >"$TMP/http_client.out" 2>"$TMP/http_client.err"
    if [ $? -ne 0 ] ||
       [ "$(cat "$TMP/http_client.out")" != "$(printf '200 pong\n201 got:abc')" ]; then
      fail "HTTP client test ($mode) failed: $(cat "$TMP/http_client.err")"
    fi
  done
else
  fail "could not start local HTTP fixture server"
fi
  # Persistent HTTP/1.1 keep-alive: five GETs and one POST from one VM must
  # reuse a single pooled TCP connection.
  before_conns=$(wc -c <"$TMP/http.conns" | tr -d ' ')
  printf 'let i = 0;\nlet s = "";\nwhile (i < 5) { let r = http_get("http://127.0.0.1:%s/ping", 5000); s = s + str(r.status) + r.body; i = i + 1; }\nlet p = http_post("http://127.0.0.1:%s/echo", "ka", 5000);\nprint(s, p.status, p.body);\n' "$port" "$port" >"$TMP/http_keep.tj"
  "$TJ" --no-jit "$TMP/http_keep.tj" >"$TMP/http_keep.out" 2>"$TMP/http_keep.err"
  http_keep_rc=$?
  after_conns=$(wc -c <"$TMP/http.conns" | tr -d ' ')
  if [ "$http_keep_rc" -ne 0 ] ||
     [ "$(cat "$TMP/http_keep.out")" != "200pong200pong200pong200pong200pong 201 got:ka" ] ||
     [ $((after_conns - before_conns)) -ne 1 ]; then
    fail "HTTP keep-alive reuse test failed: conns=$((after_conns - before_conns)) err=$(cat "$TMP/http_keep.err")"
  fi
kill "$HTTP_PID" 2>/dev/null || true
HTTP_PID=""

# A failed __enter__ skips __exit__. Restore the missing script and retry.
if ! python3 -B - "$TMP" <<'PY'
import shutil
import sys
from pathlib import Path
from examples.agent_supervisor import TinyJitZygoteSupervisor

app = Path(sys.argv[1]) / "retry.tj"
supervisor = TinyJitZygoteSupervisor(app)
try:
    try:
        with supervisor:
            raise AssertionError("missing script unexpectedly started")
    except RuntimeError as exc:
        assert app.name in str(exc), exc
    assert not Path(supervisor.socket_path).parent.exists()
    shutil.copyfile("tests/zygote_app.tj", app)
    stdout, result = supervisor.call("add_task", int_args=[5])
    assert (stdout, result) == (b"", b"15"), (stdout, result)
finally:
    supervisor.stop()
PY
then
  fail "zygote supervisor startup cleanup and retry failed"
fi

# Zygote prewarmed parent + fork-per-task smoke test.
ZYGOTE_SOCK="$TMP/zygote.sock"
"$TJ" --jit-threshold 4 --zygote "$ZYGOTE_SOCK" tests/zygote_app.tj \
  >"$TMP/zygote.server.out" 2>"$TMP/zygote.server.err" &
ZYGOTE_PID=$!
zy_ready=0
zy_try=0
while [ "$zy_try" -lt 100 ]; do
  if [ -S "$ZYGOTE_SOCK" ]; then
    zy_ready=1
    break
  fi
  zy_try=$((zy_try + 1))
  sleep 0.05
done
if [ "$zy_ready" -ne 1 ]; then
  fail "zygote server did not create socket: $(cat "$TMP/zygote.server.err")"
else
  zy_out=$("$TJ" --zygote-call "$ZYGOTE_SOCK" add_task --arg 5 2>"$TMP/zy1.err")
  if [ $? -ne 0 ] || [ "$zy_out" != "15" ]; then
    fail "zygote add_task #1 failed: out='$zy_out' err='$(cat "$TMP/zy1.err")'"
  fi
  zy_out=$("$TJ" --zygote-call "$ZYGOTE_SOCK" add_task --arg 7 2>"$TMP/zy2.err")
  if [ $? -ne 0 ] || [ "$zy_out" != "17" ]; then
    fail "zygote task isolation failed: out='$zy_out' err='$(cat "$TMP/zy2.err")'"
  fi
  "$TJ" --zygote-call "$ZYGOTE_SOCK" echo_task --arg 2 --arg 3 --str-arg hello \
    >"$TMP/zy.echo.out" 2>"$TMP/zy.echo.err"
  if [ $? -ne 0 ] || [ "$(cat "$TMP/zy.echo.out")" != "$(printf 'echo 5 hello\n5')" ]; then
    fail "zygote echo_task failed: $(cat "$TMP/zy.echo.out") / $(cat "$TMP/zy.echo.err")"
  fi
  zy_out=$("$TJ" --zygote-call "$ZYGOTE_SOCK" arg_task --arg 9 2>"$TMP/zy.arg.err")
  if [ $? -ne 0 ] || [ "$zy_out" != "18" ]; then
    fail "zygote arg() bridge failed: out='$zy_out'"
  fi
  zy_out=$(python3 examples/zygote_client.py "$ZYGOTE_SOCK" add_task --arg 5 \
    2>"$TMP/zy.python.err")
  if [ $? -ne 0 ] || [ "$zy_out" != "15" ]; then
    fail "zygote Python IPC client failed: out='$zy_out' err='$(cat "$TMP/zy.python.err")'"
  fi
  if [ ! -x "$IPC_CLI" ]; then
    fail "tinyjit-ipc-cli is missing (run make)"
  else
    ipc_out=$("$IPC_CLI" "$ZYGOTE_SOCK" add_task --arg 5 2>"$TMP/ipc1.err")
    if [ $? -ne 0 ] || [ "$ipc_out" != "15" ]; then
      fail "tinyjit-ipc-cli add_task failed: out='$ipc_out' err='$(cat "$TMP/ipc1.err")'"
    fi
    ipc_out=$(TINYJIT_SOCKET="$ZYGOTE_SOCK" "$IPC_CLI" add_task --arg 7 \
      2>"$TMP/ipc2.err")
    if [ $? -ne 0 ] || [ "$ipc_out" != "17" ]; then
      fail "tinyjit-ipc-cli env socket failed: out='$ipc_out' err='$(cat "$TMP/ipc2.err")'"
    fi
    "$IPC_CLI" -s "$ZYGOTE_SOCK" echo_task --arg 2 --arg 3 --str-arg hello \
      >"$TMP/ipc.echo.out" 2>"$TMP/ipc.echo.err"
    if [ $? -ne 0 ] ||
       [ "$(cat "$TMP/ipc.echo.out")" != "$(printf 'echo 5 hello\n5')" ]; then
      fail "tinyjit-ipc-cli echo_task failed: $(cat "$TMP/ipc.echo.out") / $(cat "$TMP/ipc.echo.err")"
    fi
    "$IPC_CLI" "$ZYGOTE_SOCK" fail_task \
      >"$TMP/ipc.fail.out" 2>"$TMP/ipc.fail.err"
    if [ $? -eq 0 ] || ! grep -F "uncaught throw" "$TMP/ipc.fail.err" >/dev/null; then
      fail "tinyjit-ipc-cli error propagation failed"
    fi
    "$IPC_CLI" "$TMP/not-a-zygote.sock" task \
      >"$TMP/ipc.bad.out" 2>"$TMP/ipc.bad.err"
    if [ $? -ne 2 ]; then
      fail "tinyjit-ipc-cli local connect error must exit 2"
    fi
  fi
  zy_out=$("$TJ" --zygote-call "$ZYGOTE_SOCK" sum_task --arg 1000 2>"$TMP/zy.sum.err")
  if [ $? -ne 0 ] || [ "$zy_out" != "499500" ]; then
    fail "zygote JIT task failed: out='$zy_out' err='$(cat "$TMP/zy.sum.err")'"
  fi
  "$TJ" --zygote-call "$ZYGOTE_SOCK" fail_task \
    >"$TMP/zy.fail.out" 2>"$TMP/zy.fail.err"
  if [ $? -eq 0 ] || ! grep -F "uncaught throw" "$TMP/zy.fail.err" >/dev/null; then
    fail "zygote error propagation failed"
  fi
fi
kill "$ZYGOTE_PID" 2>/dev/null || true
wait "$ZYGOTE_PID" 2>/dev/null || true
ZYGOTE_PID=""

# -------------------------------------------------------------------------
# Module cache: unit tests + Phase 1 in-process and Phase 2 daemon tests
# -------------------------------------------------------------------------
if [ ! -x ./tests/test_module_cache ]; then
  make -s tests/test_module_cache >/dev/null 2>&1 || true
fi
if [ -x ./tests/test_module_cache ]; then
  ./tests/test_module_cache >"$TMP/mc_unit.out" 2>"$TMP/mc_unit.err"
  if [ $? -ne 0 ]; then
    fail "module cache unit tests failed: $(cat "$TMP/mc_unit.err")"
  else
    echo "ok   module_cache_unit"
  fi
else
  fail "tests/test_module_cache is missing (run make tests/test_module_cache)"
fi

# An unavailable cache daemon must fall back to local compilation.
"$TJ" --cache-socket "$TMP/no-such-cache.sock" --no-jit \
  tests/cases/01_arithmetic.tj >"$TMP/mc_fallback.out" 2>"$TMP/mc_fallback.err"
if [ $? -ne 0 ] || ! cmp -s tests/cases/01_arithmetic.out "$TMP/mc_fallback.out"; then
  fail "cache-socket local fallback failed: $(cat "$TMP/mc_fallback.err")"
fi

# Precompiled artifact file: compile source package, execute directly, and
# reject a corrupted artifact.
ART_FILE="$TMP/precompiled.tjma"
"$TJ" --compile-artifact "$ART_FILE" tests/cases/01_arithmetic.tj \
  >"$TMP/art_compile.out" 2>"$TMP/art_compile.err"
if [ $? -ne 0 ] || [ ! -s "$ART_FILE" ]; then
  fail "compile-artifact failed: $(cat "$TMP/art_compile.err")"
else
  "$TJ" --artifact "$ART_FILE" >"$TMP/art_run.out" 2>"$TMP/art_run.err"
  if [ $? -ne 0 ] || ! cmp -s tests/cases/01_arithmetic.out "$TMP/art_run.out"; then
    fail "artifact execution failed: $(cat "$TMP/art_run.err")"
  fi
  python3 - "$ART_FILE" "$TMP/bad.tjma" <<'PY'
import sys
data = bytearray(open(sys.argv[1], "rb").read())
data[-1] ^= 0x5A
open(sys.argv[2], "wb").write(data)
PY
  if "$TJ" --artifact "$TMP/bad.tjma" >"$TMP/art_bad.out" 2>"$TMP/art_bad.err"; then
    fail "tampered artifact should be rejected"
  fi
fi

# Phase 1: --no-module-cache disables cache; normal compilation fills it.
"$TJ" --no-module-cache --json tests/imports/main.tj \
  >"$TMP/mc_off.out" 2>"$TMP/mc_off.json"
if [ $? -ne 0 ] || [ "$(cat "$TMP/mc_off.out")" != "$(printf '13 12\n11')" ]; then
  fail "--no-module-cache run failed"
else
  python3 - "$TMP/mc_off.json" <<'PY' || fail "--no-module-cache metrics invalid"
import json, sys
mc = json.load(open(sys.argv[1]))["module_cache"]
assert mc["enabled"] is False
assert mc["entries"] == 0 and mc["bytes"] == 0
assert mc["hits"] == 0 and mc["misses"] == 0
PY
fi
"$TJ" --json tests/imports/main.tj >"$TMP/mc_on.out" 2>"$TMP/mc_on.json"
if [ $? -ne 0 ] || [ "$(cat "$TMP/mc_on.out")" != "$(printf '13 12\n11')" ]; then
  fail "phase1 imports run failed"
else
  python3 - "$TMP/mc_on.json" <<'PY' || fail "phase1 cache metrics invalid"
import json, sys
mc = json.load(open(sys.argv[1]))["module_cache"]
assert mc["enabled"] is True
assert mc["raw_misses"] >= 3
assert mc["entries"] >= 3 and mc["bytes"] > 0
PY
fi

# Phase 2: daemon + artifact mmap + metrics/security/invalidation.
MC_SOCK="$TMP/modcache.sock"
if ! start_cache_daemon "$MC_SOCK" 1048576 "$TMP/mc_daemon"; then
  fail "module cache daemon did not start: $(cat "$TMP/mc_daemon.err")"
else
  if ! python3 - "$MC_SOCK" <<'PY'
import os, sys
assert (os.stat(sys.argv[1]).st_mode & 0o777) == 0o600
PY
  then
    fail "cache daemon socket permissions are not 0600"
  fi
  "$TJ" --cache-stats "$MC_SOCK" >"$TMP/mc_stats0.json" 2>"$TMP/mc_stats0.err"
  if [ $? -ne 0 ]; then
    fail "cache stats initial query failed: $(cat "$TMP/mc_stats0.err")"
  else
    python3 - "$TMP/mc_stats0.json" <<'PY' || fail "initial cache stats invalid"
import json, sys
s = json.load(open(sys.argv[1]))
assert s["version"] == 1
assert s["hits"] == 0 and s["misses"] == 0 and s["compiles"] == 0
assert s["entries"] == 0 and s["bytes"] == 0
assert s["max_bytes"] == 1048576
PY
  fi

  "$TJ" --cache-socket "$MC_SOCK" tests/imports/main.tj \
    >"$TMP/mc1.out" 2>"$TMP/mc1.err"
  if [ $? -ne 0 ] || [ "$(cat "$TMP/mc1.out")" != "$(printf '13 12\n11')" ]; then
    fail "cache-socket first fetch failed: $(cat "$TMP/mc1.err")"
  fi
  "$TJ" --cache-stats "$MC_SOCK" >"$TMP/mc_stats1.json"
  python3 - "$TMP/mc_stats1.json" <<'PY' || fail "cache miss metrics invalid"
import json, sys
s = json.load(open(sys.argv[1]))
assert s["hits"] == 0
assert s["misses"] == 1 and s["compiles"] == 1
assert s["entries"] == 1 and s["bytes"] > 0
PY
  "$TJ" --cache-socket "$MC_SOCK" tests/imports/main.tj \
    >"$TMP/mc2.out" 2>"$TMP/mc2.err"
  if [ $? -ne 0 ] || ! cmp -s "$TMP/mc1.out" "$TMP/mc2.out"; then
    fail "cache-socket second fetch failed: $(cat "$TMP/mc2.err")"
  fi
  "$TJ" --cache-stats "$MC_SOCK" >"$TMP/mc_stats2.json"
  python3 - "$TMP/mc_stats2.json" <<'PY' || fail "cache hit metrics invalid"
import json, sys
s = json.load(open(sys.argv[1]))
assert s["hits"] >= 1
assert s["misses"] == 1 and s["compiles"] == 1
assert s["entries"] == 1
PY

  # Persistent JIT connections must not block other clients: hold one socket
  # open after a JIT_GET response and query STATS over a second connection.
  if ! python3 - "$MC_SOCK" <<'PY'
import socket, struct, sys
sock_path = sys.argv[1]

def recv_exact(s, n):
    out = b""
    while len(out) < n:
        chunk = s.recv(n - len(out))
        if not chunk:
            raise RuntimeError("unexpected EOF")
        out += chunk
    return out

s1 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s1.settimeout(3.0)
s1.connect(sock_path)
s1.sendall(struct.pack("<6I", 0x544A4351, 1, 3, 1, 0, 0) + b"x")
hdr = recv_exact(s1, 40)
magic, ver, status, flags, size, h, plen, elen = struct.unpack("<4I2Q2I", hdr)
assert magic == 0x544A4352 and ver == 1
if elen:
    recv_exact(s1, elen)
# Keep s1 open while querying stats over a fresh connection.
s2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s2.settimeout(2.0)
s2.connect(sock_path)
s2.sendall(struct.pack("<6I", 0x544A4351, 1, 2, 0, 0, 0))
hdr2 = recv_exact(s2, 40)
magic2, ver2, status2, flags2, size2, h2, plen2, elen2 = struct.unpack(
    "<4I2Q2I", hdr2
)
assert magic2 == 0x544A4352 and ver2 == 1 and status2 == 0 and plen2 == 128
recv_exact(s2, plen2)
s1.close()
s2.close()
PY
  then
    fail "persistent JIT socket blocked concurrent cache daemon client"
  fi

  # Artifact-backed JIT + ASM + FFI execution.
  "$TJ" --cache-socket "$MC_SOCK" --json --jit-threshold 4 \
    tests/cases/18_jit_numeric_all.tj >"$TMP/mc_jit.out" 2>"$TMP/mc_jit.json"
  if [ $? -ne 0 ] || ! cmp -s tests/cases/18_jit_numeric_all.out "$TMP/mc_jit.out"; then
    fail "artifact JIT numeric test failed"
  else
    python3 - "$TMP/mc_jit.json" <<'PY' || fail "artifact JIT stats invalid"
import json, sys
d = json.load(open(sys.argv[1]))
assert d["jit"]["funcs_jit"] > 0
assert d["jit"]["calls"] > 0
PY
  fi
  "$TJ" --cache-socket "$MC_SOCK" --json --jit-threshold 4 \
    tests/cases/18_jit_numeric_all.tj >"$TMP/mc_jit2.out" 2>"$TMP/mc_jit2.json"
  if [ $? -ne 0 ] || ! cmp -s tests/cases/18_jit_numeric_all.out "$TMP/mc_jit2.out"; then
    fail "cached JIT numeric test output mismatch"
  else
    python3 - "$TMP/mc_jit2.json" <<'PY' || fail "cached JIT numeric stats invalid"
import json, sys
j = json.load(open(sys.argv[1]))["jit"]
assert j["cache_hits"] > 0
assert j["cache_puts"] == 0 and j["cache_misses"] == 0
assert j["shared_bytes"] > 0
PY
  fi
  "$TJ" --cache-socket "$MC_SOCK" tests/cases/21_asm.tj \
    >"$TMP/mc_asm.out" 2>"$TMP/mc_asm.err"
  if [ $? -ne 0 ] || ! cmp -s tests/cases/21_asm.out "$TMP/mc_asm.out"; then
    fail "artifact ASM test failed: $(cat "$TMP/mc_asm.err")"
  fi
  if [ -f "$TMP/ffi.tj" ]; then
    "$TJ" --cache-socket "$MC_SOCK" "$TMP/ffi.tj" \
      >"$TMP/mc_ffi.out" 2>"$TMP/mc_ffi.err"
    if [ $? -ne 0 ] || ! cmp -s tests/ffi/main.out "$TMP/mc_ffi.out"; then
      fail "artifact FFI test failed: $(cat "$TMP/mc_ffi.err")"
    fi
  fi

  # Scheme C: shared JIT native code (per-function blobs, relocs, feedback key).
  cat >"$TMP/jit_cache_work.tj" <<'EOF'
fn add(a, b) {
  return a + b;
}
let i = 0;
let total = 0;
while (i < 300) {
  total = total + add(i, 1);
  i = i + 1;
}
print(total);
print(add(1.5, 2.5));
print(add(10, 20));
EOF
  "$TJ" --no-jit "$TMP/jit_cache_work.tj" >"$TMP/jit_cache_base.out" \
    2>"$TMP/jit_cache_base.err"
  if [ $? -ne 0 ]; then
    fail "shared JIT cache baseline failed: $(cat "$TMP/jit_cache_base.err")"
  fi
  "$TJ" --cache-socket "$MC_SOCK" --json --jit-threshold 4 \
    "$TMP/jit_cache_work.tj" >"$TMP/jit_cache1.out" \
    2>"$TMP/jit_cache1.json"
  if [ $? -ne 0 ] || ! cmp -s "$TMP/jit_cache_base.out" "$TMP/jit_cache1.out"; then
    fail "shared JIT cache first run failed: $(cat "$TMP/jit_cache1.json")"
  else
    python3 - "$TMP/jit_cache1.json" <<'PY' || fail "shared JIT cache first stats invalid"
import json, sys
j = json.load(open(sys.argv[1]))["jit"]
assert j["funcs_jit"] > 0 and j["calls"] > 0
assert j["cache_puts"] > 0 and j["cache_misses"] > 0
assert j["cache_hits"] == 0
# The first client publishes the shared stub pack and maps it back through
# the daemon, so shared_bytes already contains the STPK blob on run 1.
assert j["shared_bytes"] > 0
PY
  fi
  "$TJ" --cache-socket "$MC_SOCK" --json --jit-threshold 4 \
    "$TMP/jit_cache_work.tj" >"$TMP/jit_cache2.out" \
    2>"$TMP/jit_cache2.json"
  if [ $? -ne 0 ] || ! cmp -s "$TMP/jit_cache_base.out" "$TMP/jit_cache2.out"; then
    fail "shared JIT cache second run failed: $(cat "$TMP/jit_cache2.json")"
  else
    python3 - "$TMP/jit_cache1.json" "$TMP/jit_cache2.json" <<'PY' \
      || fail "shared JIT cache hit stats invalid"
import json, sys
a = json.load(open(sys.argv[1]))["jit"]
b = json.load(open(sys.argv[2]))["jit"]
assert b["cache_hits"] > 0 and b["cache_puts"] == 0
assert b["cache_misses"] == 0 and b["funcs_jit"] > 0
assert b["shared_bytes"] > 0
assert b["shared_bytes"] > a["shared_bytes"]
assert b["arena_used_bytes"] < a["arena_used_bytes"]
assert b["code_bytes"] == a["code_bytes"]
PY
  fi
  "$TJ" --cache-stats "$MC_SOCK" >"$TMP/mc_stats_jit.json"
  python3 - "$TMP/mc_stats_jit.json" <<'PY' || fail "daemon JIT cache metrics invalid"
import json, sys
s = json.load(open(sys.argv[1]))
assert s["jit_hits"] > 0 and s["jit_misses"] > 0 and s["jit_puts"] > 0
assert s["jit_entries"] > 0 and s["jit_bytes"] > 0
assert s["jit_max_bytes"] == 1048576
PY

  # Cascading invalidation through root -> lib -> nested helper.
  mkdir -p "$TMP/mc_cascade/sub"
  printf 'export fn val() { return 7; }\n' >"$TMP/mc_cascade/sub/helper.tj"
  printf 'import "sub/helper.tj" as H;\nexport fn val() { return H.val(); }\n' \
    >"$TMP/mc_cascade/lib.tj"
  printf 'import "lib.tj" as L;\nprint(L.val());\n' >"$TMP/mc_cascade/root.tj"
  mc_out=$("$TJ" --cache-socket "$MC_SOCK" "$TMP/mc_cascade/root.tj" \
    2>"$TMP/mc_casc1.err")
  if [ $? -ne 0 ] || [ "$mc_out" != "7" ]; then
    fail "cache cascade initial fetch failed: out='$mc_out' err='$(cat "$TMP/mc_casc1.err")'"
  fi
  sleep 0.01
  printf 'export fn val() { return 888; }\n' >"$TMP/mc_cascade/sub/helper.tj"
  mc_out=$("$TJ" --cache-socket "$MC_SOCK" "$TMP/mc_cascade/root.tj" \
    2>"$TMP/mc_casc2.err")
  if [ $? -ne 0 ] || [ "$mc_out" != "888" ]; then
    fail "cache cascade invalidation failed: out='$mc_out' err='$(cat "$TMP/mc_casc2.err")'"
  fi
  "$TJ" --cache-stats "$MC_SOCK" >"$TMP/mc_stats3.json"
  python3 - "$TMP/mc_stats3.json" <<'PY' || fail "cache invalidation metrics invalid"
import json, sys
s = json.load(open(sys.argv[1]))
assert s["invalidations"] >= 1
assert s["misses"] >= 3 and s["compiles"] >= 3
PY

  # Phase 1 expanded cache must be context-keyed by TJ_PATH inside daemon.
  mkdir -p "$TMP/mc_pkg/a" "$TMP/mc_pkg/b"
  printf 'export fn val() { return 111; }\n' >"$TMP/mc_pkg/a/mod.tj"
  printf 'export fn val() { return 222; }\n' >"$TMP/mc_pkg/b/mod.tj"
  printf 'import "mod" as M;\nprint(M.val());\n' >"$TMP/mc_pkg/root.tj"
  mc_out=$(TJ_PATH="$TMP/mc_pkg/a" "$TJ" --cache-socket "$MC_SOCK" \
    "$TMP/mc_pkg/root.tj" 2>"$TMP/mc_pkg_a.err")
  if [ $? -ne 0 ] || [ "$mc_out" != "111" ]; then
    fail "cache TJ_PATH A fetch failed: out='$mc_out' err='$(cat "$TMP/mc_pkg_a.err")'"
  fi
  mc_out=$(TJ_PATH="$TMP/mc_pkg/b" "$TJ" --cache-socket "$MC_SOCK" \
    "$TMP/mc_pkg/root.tj" 2>"$TMP/mc_pkg_b.err")
  if [ $? -ne 0 ] || [ "$mc_out" != "222" ]; then
    fail "cache TJ_PATH B stale expansion: out='$mc_out' err='$(cat "$TMP/mc_pkg_b.err")'"
  fi

  # JIT_GET singleflight: first miss reserves the key, the second concurrent
  # probe gets WAIT instead of stampeding duplicate compilations.
  if ! python3 - "$MC_SOCK" <<'PY'
import socket, struct, sys

def recv_exact(s, n):
    out = b""
    while len(out) < n:
        chunk = s.recv(n - len(out))
        if not chunk:
            raise RuntimeError("unexpected EOF")
        out += chunk
    return out

def jit_get(s, key):
    kb = key.encode()
    s.sendall(struct.pack("<6I", 0x544A4351, 1, 3, len(kb), 0, 0) + kb)
    hdr = recv_exact(s, 40)
    magic, ver, status, flags, size, h, plen, elen = struct.unpack(
        "<4I2Q2I", hdr
    )
    assert magic == 0x544A4352 and ver == 1
    if plen:
        recv_exact(s, plen)
    if elen:
        recv_exact(s, elen)
    return status

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(2.0)
s.connect(sys.argv[1])
assert jit_get(s, "singleflight-probe-key") == 2
assert jit_get(s, "singleflight-probe-key") == 4
s.close()
PY
  then
    fail "JIT cache daemon singleflight WAIT protocol failed"
  fi

  stop_cache_daemon "$STARTED_CACHE_PID"
  STARTED_CACHE_PID=""
fi

# Persistent daemon artifact cache (--cache-dir): a restarted daemon serves the
# artifact from disk without running a compiler child, while dependency changes
# invalidate the disk entry.
mkdir -p "$TMP/disk_pkg"
printf 'export fn val() { return 7; }\n' >"$TMP/disk_pkg/lib.tj"
printf 'import "lib.tj" as L;\nprint(L.val());\n' >"$TMP/disk_pkg/root.tj"
DISK_DIR="$TMP/artifact-disk-cache"
DISK_SOCK="$TMP/disk-cache.sock"
if start_cache_daemon "$DISK_SOCK" 1048576 "$TMP/mc_disk1" "$DISK_DIR" 1; then
  d_out=$("$TJ" --cache-socket "$DISK_SOCK" "$TMP/disk_pkg/root.tj" \
    2>"$TMP/disk1.err")
  if [ $? -ne 0 ] || [ "$d_out" != "7" ]; then
    fail "disk cache first compile failed: out='$d_out' err='$(cat "$TMP/disk1.err")'"
  fi
  stop_cache_daemon "$STARTED_CACHE_PID"
  STARTED_CACHE_PID=""
  if ! ls "$DISK_DIR"/*.tjma >/dev/null 2>&1; then
    fail "persistent artifact file was not written"
  fi
  if start_cache_daemon "$DISK_SOCK" 1048576 "$TMP/mc_disk2" "$DISK_DIR" 1; then
    d_out=$("$TJ" --cache-socket "$DISK_SOCK" "$TMP/disk_pkg/root.tj" \
      2>"$TMP/disk2.err")
    if [ $? -ne 0 ] || [ "$d_out" != "7" ]; then
      fail "disk cache restart fetch failed: out='$d_out' err='$(cat "$TMP/disk2.err")'"
    fi
    d_out=$("$TJ" --cache-verify --cache-socket "$DISK_SOCK" \
      "$TMP/disk_pkg/root.tj" 2>"$TMP/disk_verify.err")
    if [ $? -ne 0 ] || [ "$d_out" != "7" ]; then
      fail "strict --cache-verify fetch failed: out='$d_out' err='$(cat "$TMP/disk_verify.err")'"
    fi
    "$TJ" --cache-stats "$DISK_SOCK" >"$TMP/disk_stats_hit.json"
    python3 - "$TMP/disk_stats_hit.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s["hits"] >= 2 and s["misses"] == 0 and s["compiles"] == 0
assert s["entries"] == 1 and s["bytes"] > 0
PY
    if [ $? -ne 0 ]; then
      fail "disk cache restart metrics invalid: $(cat "$TMP/disk_stats_hit.json")"
    fi
    stop_cache_daemon "$STARTED_CACHE_PID"
    STARTED_CACHE_PID=""
    sleep 0.01
    printf 'export fn val() { return 888; }\n' >"$TMP/disk_pkg/lib.tj"
    if start_cache_daemon "$DISK_SOCK" 1048576 "$TMP/mc_disk3" "$DISK_DIR" 1; then
      d_out=$("$TJ" --cache-socket "$DISK_SOCK" "$TMP/disk_pkg/root.tj" \
        2>"$TMP/disk3.err")
      if [ $? -ne 0 ] || [ "$d_out" != "888" ]; then
        fail "disk cache dependency invalidation failed: out='$d_out' err='$(cat "$TMP/disk3.err")'"
      fi
      "$TJ" --cache-stats "$DISK_SOCK" >"$TMP/disk_stats_stale.json"
      python3 - "$TMP/disk_stats_stale.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s["compiles"] == 1 and s["misses"] == 1
PY
      if [ $? -ne 0 ]; then
        fail "disk cache stale metrics invalid"
      fi
      stop_cache_daemon "$STARTED_CACHE_PID"
      STARTED_CACHE_PID=""
    else
      fail "disk cache daemon 3 failed to start"
    fi
  else
    fail "disk cache daemon 2 failed to start"
  fi
else
  fail "disk cache daemon 1 failed to start"
fi

# Async daemon compile: STATS must respond while a compile child is running,
# two clients may wait on the same in-flight job, and a different package waits
# via WAIT/retry under --cache-compile-jobs 1.
if ! python3 - "$TJ" "$TMP" <<'PY'
import json, os, subprocess, sys, time

tj, tmp = sys.argv[1], sys.argv[2]
srcs = []
for label in ("a", "b"):
    path = os.path.join(tmp, f"async_{label}.tj")
    with open(path, "w", encoding="utf-8") as f:
        for i in range(8000):
            f.write(
                f"fn f{i}(n: int): int {{ let s = 0; let j = 0; "
                f"while (j < n) {{ s = s + j; j = j + 1; }} "
                f"return s + {i}; }}\n"
            )
        f.write("print(f7999(10));\n")
    srcs.append(path)
sock = os.path.join(tmp, "async.sock")
daemon = subprocess.Popen(
    [tj, "--cache-daemon", sock, "--cache-compile-jobs", "1"],
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
)
try:
    for _ in range(200):
        if os.path.exists(sock):
            break
        time.sleep(0.01)
    procs = []
    for path in (srcs[0], srcs[0], srcs[1]):
        procs.append(
            subprocess.Popen(
                [tj, "--cache-socket", sock, path],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
        )
    time.sleep(0.01)
    t0 = time.perf_counter()
    st = subprocess.run(
        [tj, "--cache-stats", sock],
        capture_output=True,
        text=True,
        timeout=1.0,
    )
    elapsed = time.perf_counter() - t0
    assert st.returncode == 0 and elapsed < 0.5, (elapsed, st.stderr)
    assert json.loads(st.stdout)["compiles"] >= 0
    for p in procs:
        out, err = p.communicate(timeout=15.0)
        assert p.returncode == 0, err
        assert out.strip() == "8044", out
    st = subprocess.run(
        [tj, "--cache-stats", sock], capture_output=True, text=True, timeout=2.0
    )
    stats = json.loads(st.stdout)
    assert stats["compiles"] == 2, stats
finally:
    daemon.terminate()
    try:
        daemon.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        daemon.kill()
        daemon.wait()
PY
then
  fail "async cache daemon compile/STATS test failed"
fi

# Phase 2 LRU eviction across two cached artifacts.
printf 'print(1);\n' >"$TMP/mc_lru_a.tj"
printf 'print(2, 3, 4, 5, 6, 7, 8, 9, 10);\n' >"$TMP/mc_lru_b.tj"
MC_LRU1="$TMP/mc_lru1.sock"
if start_cache_daemon "$MC_LRU1" 1048576 "$TMP/mc_lru1"; then
  "$TJ" --cache-socket "$MC_LRU1" "$TMP/mc_lru_a.tj" \
    >"$TMP/lru_a.out" 2>"$TMP/lru_a.err"
  MC_SA=$("$TJ" --cache-stats "$MC_LRU1" | \
    python3 -c 'import json,sys; print(json.load(sys.stdin)["bytes"])')
  stop_cache_daemon "$STARTED_CACHE_PID"
  STARTED_CACHE_PID=""
else
  fail "LRU daemon 1 failed to start"
  MC_SA=0
fi
MC_LRU2="$TMP/mc_lru2.sock"
if start_cache_daemon "$MC_LRU2" 1048576 "$TMP/mc_lru2"; then
  "$TJ" --cache-socket "$MC_LRU2" "$TMP/mc_lru_b.tj" \
    >"$TMP/lru_b.out" 2>"$TMP/lru_b.err"
  MC_SB=$("$TJ" --cache-stats "$MC_LRU2" | \
    python3 -c 'import json,sys; print(json.load(sys.stdin)["bytes"])')
  stop_cache_daemon "$STARTED_CACHE_PID"
  STARTED_CACHE_PID=""
else
  fail "LRU daemon 2 failed to start"
  MC_SB=0
fi
if [ "$MC_SA" -gt 0 ] && [ "$MC_SB" -gt 0 ]; then
  MC_MAX=$((MC_SA + MC_SB - 1))
  MC_LRU3="$TMP/mc_lru3.sock"
  if start_cache_daemon "$MC_LRU3" "$MC_MAX" "$TMP/mc_lru3"; then
    "$TJ" --cache-socket "$MC_LRU3" "$TMP/mc_lru_a.tj" \
      >/dev/null 2>"$TMP/lru3_a1.err"
    "$TJ" --cache-stats "$MC_LRU3" >"$TMP/lru3_s1.json"
    "$TJ" --cache-socket "$MC_LRU3" "$TMP/mc_lru_b.tj" \
      >/dev/null 2>"$TMP/lru3_b.err"
    "$TJ" --cache-stats "$MC_LRU3" >"$TMP/lru3_s2.json"
    "$TJ" --cache-socket "$MC_LRU3" "$TMP/mc_lru_a.tj" \
      >/dev/null 2>"$TMP/lru3_a2.err"
    "$TJ" --cache-stats "$MC_LRU3" >"$TMP/lru3_s3.json"
    "$TJ" --cache-socket "$MC_LRU3" "$TMP/mc_lru_a.tj" \
      >/dev/null 2>"$TMP/lru3_a3.err"
    "$TJ" --cache-stats "$MC_LRU3" >"$TMP/lru3_s4.json"
    python3 - "$TMP/lru3_s1.json" "$TMP/lru3_s2.json" \
      "$TMP/lru3_s3.json" "$TMP/lru3_s4.json" "$MC_SA" "$MC_SB" <<'PY' \
      || fail "cache LRU eviction metrics invalid"
import json, sys
s1, s2, s3, s4 = [json.load(open(p)) for p in sys.argv[1:5]]
sa, sb = int(sys.argv[5]), int(sys.argv[6])
assert s1["entries"] == 1 and s1["bytes"] == sa and s1["evictions"] == 0
assert s2["entries"] == 1 and s2["bytes"] == sb and s2["evictions"] >= 1
assert s2["misses"] == 2 and s2["compiles"] == 2
assert s3["entries"] == 1 and s3["bytes"] == sa and s3["evictions"] >= 2
assert s3["misses"] == 3 and s3["compiles"] == 3
assert s4["hits"] >= 1 and s4["entries"] == 1 and s4["bytes"] == sa
PY
    stop_cache_daemon "$STARTED_CACHE_PID"
    STARTED_CACHE_PID=""
  else
    fail "LRU daemon 3 failed to start"
  fi
else
  fail "could not measure LRU artifact sizes (sa=$MC_SA sb=$MC_SB)"
fi

# Zygote preload populates Phase 1 module cache in the parent process.
MC_ROOT=$(pwd)
printf 'import "%s/tests/imports/lib.tj" as Lib;\nfn cache_task(n) { return Lib.add(n, 1); }\n' \
  "$MC_ROOT" >"$TMP/zy_cache_app.tj"
ZYGOTE_CACHE_SOCK="$TMP/zy_cache.sock"
"$TJ" --json --zygote "$ZYGOTE_CACHE_SOCK" "$TMP/zy_cache_app.tj" \
  >"$TMP/zy_cache.out" 2>"$TMP/zy_cache.err" &
ZYGOTE_PID=$!
zyc_ready=0
zyc_try=0
while [ "$zyc_try" -lt 100 ]; do
  if [ -S "$ZYGOTE_CACHE_SOCK" ]; then
    zyc_ready=1
    break
  fi
  zyc_try=$((zyc_try + 1))
  sleep 0.05
done
if [ "$zyc_ready" -ne 1 ]; then
  fail "zygote cache server did not start: $(cat "$TMP/zy_cache.err")"
else
  zy_out=$("$TJ" --zygote-call "$ZYGOTE_CACHE_SOCK" cache_task --arg 4 \
    2>"$TMP/zy_cache_call.err")
  if [ $? -ne 0 ] || [ "$zy_out" != "15" ]; then
    fail "zygote cached task failed: out='$zy_out' err='$(cat "$TMP/zy_cache_call.err")'"
  fi
fi
kill "$ZYGOTE_PID" 2>/dev/null || true
wait "$ZYGOTE_PID" 2>/dev/null || true
ZYGOTE_PID=""
if [ -s "$TMP/zy_cache.err" ]; then
  python3 - "$TMP/zy_cache.err" <<'PY' || fail "zygote parent module cache stats missing"
import json, sys
lines = [l.strip() for l in open(sys.argv[1]) if l.strip()]
obj = None
for l in reversed(lines):
    if l.startswith("{"):
        try:
            obj = json.loads(l)
            break
        except Exception:
            pass
assert obj is not None
mc = obj["module_cache"]
assert mc["enabled"] is True
assert mc["entries"] >= 2 and mc["raw_misses"] >= 2
PY
fi

# Phase 2 disk-persistent JIT blobs + --jit-warmup across daemon restarts.
JIT_DISK="$TMP/jitdisk"
mkdir -p "$JIT_DISK"
JIT_SOCK="$TMP/jitdisk.sock"
if start_cache_daemon "$JIT_SOCK" 4194304 "$TMP/jitd1" "$JIT_DISK"; then
  "$TJ" --cache-socket "$JIT_SOCK" --jit-warmup \
    tests/cases/07_hot_function.tj >"$TMP/jitw1.out" 2>"$TMP/jitw1.err"
  if [ $? -ne 0 ]; then
    fail "JIT disk cache warmup run failed: $(cat "$TMP/jitw1.err")"
  fi
  stop_cache_daemon "$STARTED_CACHE_PID"
  STARTED_CACHE_PID=""
  if ! ls "$JIT_DISK"/*.tjmb >/dev/null 2>&1; then
    fail "JIT disk cache did not persist any .tjmb blobs"
  fi
  if start_cache_daemon "$JIT_SOCK" 4194304 "$TMP/jitd2" "$JIT_DISK"; then
    "$TJ" --cache-socket "$JIT_SOCK" --jit-warmup --json \
      tests/cases/07_hot_function.tj >"$TMP/jitw2.out" 2>"$TMP/jitw2.json"
    if [ $? -ne 0 ]; then
      fail "JIT disk cache warm run #2 failed: $(cat "$TMP/jitw2.json")"
    else
      python3 - "$TMP/jitw2.json" <<'PY' || fail "JIT disk cache reuse metrics invalid"
import json, sys
d = json.load(open(sys.argv[1]))
j = d["jit"]
assert j["funcs_jit"] >= 1
assert j["cache_hits"] >= 1
assert j["cache_puts"] == 0
PY
    fi
    stop_cache_daemon "$STARTED_CACHE_PID"
    STARTED_CACHE_PID=""
  else
    fail "JIT disk cache daemon restart failed"
  fi
else
  fail "JIT disk cache daemon did not start"
fi

# Fast-native unboxed raw JIT blobs carry the unboxed-deopt helper relocation;
# verify they survive a daemon restart and reload with zero misses/recompiles.
JIT_FAST_DIR="$TMP/jitfast"
mkdir -p "$JIT_FAST_DIR"
JIT_FAST_SOCK="$TMP/jitfast.sock"
if start_cache_daemon "$JIT_FAST_SOCK" 4194304 "$TMP/jitf1" "$JIT_FAST_DIR"; then
  "$TJ" --cache-socket "$JIT_FAST_SOCK" --jit-warmup \
    tests/cases/62_raw_unboxed_numeric.tj >"$TMP/jitf1.out" 2>"$TMP/jitf1.err"
  if [ $? -ne 0 ] ||
     [ "$(cat "$TMP/jitf1.out")" != "$(cat tests/cases/62_raw_unboxed_numeric.out)" ]; then
    fail "fast-native JIT cache warmup failed: $(cat "$TMP/jitf1.err")"
  fi
  stop_cache_daemon "$STARTED_CACHE_PID"
  STARTED_CACHE_PID=""
  if start_cache_daemon "$JIT_FAST_SOCK" 4194304 "$TMP/jitf2" "$JIT_FAST_DIR"; then
    "$TJ" --cache-socket "$JIT_FAST_SOCK" --jit-warmup --json \
      tests/cases/62_raw_unboxed_numeric.tj >"$TMP/jitf2.out" 2>"$TMP/jitf2.json"
    if [ $? -ne 0 ] ||
       [ "$(cat "$TMP/jitf2.out")" != "$(cat tests/cases/62_raw_unboxed_numeric.out)" ]; then
      fail "fast-native JIT cache warm run #2 failed: $(cat "$TMP/jitf2.json")"
    else
      python3 - "$TMP/jitf2.json" <<'PY' || fail "fast-native JIT cache reuse metrics invalid"
import json, sys
d = json.load(open(sys.argv[1]))
j = d["jit"]
assert j["funcs_jit"] >= 1
assert j["cache_hits"] >= 1
assert j["cache_misses"] == 0
assert j["cache_puts"] == 0
PY
    fi
    stop_cache_daemon "$STARTED_CACHE_PID"
    STARTED_CACHE_PID=""
  else
    fail "fast-native JIT disk cache daemon restart failed"
  fi
else
  fail "fast-native JIT disk cache daemon did not start"
fi

if [ "$failures" -ne 0 ]; then
  echo "FAILED: $failures failure(s) across $case_count cases and $error_count error cases" >&2
  exit 1
fi
echo "PASS: $case_count cases, $error_count error cases, JIT host=$JIT_HOST ($ARCH)"
