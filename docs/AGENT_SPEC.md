# TinyJIT Agent Specification (preview_1)

Status: normative implementation reference for the `preview_1` tree in this
repository. This document is written for AI agents and tool builders that need to
write, compile, execute, inspect or remotely invoke TinyJIT programs without
re-reading the source tree.

Normative keywords **MUST**, **MUST NOT**, **SHOULD**, **MAY** indicate
requirements for generated code and clients. Where this document and a legacy
Chinese design note disagree, this document plus the actual CLI behavior in this
tree are authoritative.

## 1. Quick Facts

- **Implementation**: dependency-free C11, ~10k lines.
- **Host targets**: macOS Apple Silicon and Linux arm64 for native JIT; other
  architectures run the interpreter. POSIX APIs are assumed (Unix sockets,
  `fork`, pthreads, kqueue/epoll).
- **Source extension**: `.tj`.
- **Version string**: `tinyjit 0.1.0` (`./tj --version`).
- **Build**:
  ```sh
  make            # builds ./tj and ./tinyjit-ipc-cli
  make test       # runs tests/run.sh
  ```
- **Minimal run**:
  ```sh
  ./tj examples/hello.tj
  ./tj --jit-threshold 4 examples/fib.tj
  ./tj --no-jit examples/fib.tj
  ./tj --json program.tj 2>stats.json >program.out
  ```
- **Values**: every runtime value is a 32-bit tagged value. Default `int` is
  29-bit (`-268435456 .. 268435455`), inline in 4 bytes. Floating point and wider
  integers are compact heap objects when not inline.
- **Static typing**: mandatory static type checking and inference is **always on**
  for every compilation (`--check`, `--no-jit`, JIT, Zygote preload). There is no
  off switch.
- **Concurrency**:
  - single-threaded cooperative fibers for `coroutine`, `async/await`, `spawn` and
    `thread` bodies containing `yield`;
  - real POSIX pthreads with isolated VMs for `pthread`, `thread` without `yield`,
    `pthread_spawn`/`pthread_create`;
  - `parallel for` / `parallel foreach` dispatch parallel-safe loop bodies to
    isolated worker-VM jobs on the per-VM pthread worker pool; unsafe bodies
    (outer ordinary mutation, print, break/continue, etc.) execute sequentially.
- **Memory-first JIT**: cold code has zero JIT mapping; hot functions/loops compile
  to ARM64 and pack into shared 16 KiB executable pages; OSR enters native loops
  without re-calling the function.
- **Remote execution**: Zygote server (`--zygote`), thin CLI client
  (`tinyjit-ipc-cli`) and persistent IPC clients; optional module artifact + shared
  native JIT code daemon (`--cache-daemon`, Scheme C).

## 2. Agent Execution Contract

### 2.1 Source Modes

```text
tj [options] file.tj      # compile and run a file
tj [options] -            # compile and run source from stdin
tj --check file.tj        # type-check and compile only; do not execute
tj --artifact FILE        # execute a precompiled ModuleArtifact
```

Top-level statements automatically form an entry function. Top-level `fn`
declarations are global names visible to all top-level code (forward references
and mutual recursion allowed). Module/class/type declarations may also appear at
top level.

### 2.2 CLI Arguments and Output

- `--arg N` passes one integer (repeatable). Read via `arg()` (first) or `arg(i)`
  (i-th); absent indices return `nil`. `--zygote-call` / `tinyjit-ipc-cli` also
  map all passed integers to the called function's positional arguments in order.
- `--str-arg S` passes one string, read via `str_arg()`; with Zygote it becomes
  the final positional argument after all integer args.
- Program `print(...)` writes to stdout; diagnostics, `--stats`, `--json` and
  `--dump-*` (except `--dump-bytecode`) go to stderr.
- Exit code is `0` on success; non-zero on compile/type/runtime errors or failed
  Zygote task.
- JIT defaults to memory-first threshold `64`; agents exercising JIT paths
  should pass `--jit-threshold 4`. `--no-jit` forces interpreter-only.
- Machine-readable memory/runtime statistics: `--json` (JSON object on stderr) or
  `--stats` (human-readable report). `--gc-end` forces a final compacting GC
  before reporting.

### 2.3 Recommended Agent Workflow

1. Write `.tj` source with explicit types where ambiguity is undesirable.
2. Run `./tj --check program.tj` to catch type errors without executing.
3. Run `./tj --json program.tj 2>stats.json >out.txt` for normal execution.
4. For repeated short tasks, start one `--zygote SOCKET app.tj` server and call
   preloaded named functions via a persistent IPC client or `tinyjit-ipc-cli`.
5. For heavy shared packages, start one `--cache-daemon SOCKET` and point clients
   at it with `--cache-socket SOCKET` (optionally combined with `--zygote`).

## 3. Lexical Grammar

### 3.1 Whitespace and Comments

- Whitespace: space, tab, carriage return, newline.
- Line comment: `// ...` to end of line.
- Block comment: `/* ... */`; block comments do not nest.

### 3.2 Identifiers

```text
identifier = (letter | "_") { letter | digit | "_" }
```

Keywords cannot be variable names, but MAY be property names (`obj.if`,
`{class: 1}`) and object-literal keys.

### 3.3 Keywords

```text
fn let asm if else while return for foreach in break continue
try catch throw async await coroutine yield thread pthread spawn parallel
class struct type new extern import module namespace as from export
true false nil
```

`print`, `sqrt`, `map`, `array`, `len`, etc. are built-in functions, not keywords.

### 3.4 Literals

```ebnf
integer      = digits [ int_suffix ]
int_suffix   = "i8" | "i16" | "i32" | "i64"
             | "u8" | "u16" | "u32" | "u64"

float        = digits [ "." digits ] [ exponent ] [ float_suffix ]
             | digits float_suffix
exponent     = ("e" | "E") [ "+" | "-" ] digits
float_suffix = "f32" | "f64"

string       = '"' { string_char | escape } '"'
escape       = "\n" | "\r" | "\t" | "\\" | "\""
             | "\0" | "\x" hex hex

regex        = "/" regex_body "/" { letter }
```

Rules:

- Unsuffixed integers default to 29-bit `int`; unsuffixed floats default to `f64`.
- Hex/binary/octal integers and digit separators are NOT supported.
- Strings cannot span lines; single-quoted strings, template strings and string
  interpolation are NOT supported.
- `\xHH` MUST have exactly two hex digits. No other escapes are supported.
- A regex literal is recognized only at expression start; `/` inside an expression
  is division.
- Comments use `//` and non-nested `/* ... */`.

### 3.5 Punctuation and Operators

```text
( ) { } [ ] , ; : . ? ... ->
+ - * / % ! = == != < <= > >= && ||
```

## 4. Complete EBNF Grammar

Notation: `[x]` optional, `{x}` repetition, `'x'` literal token, `IDENT` / `INT` /
`FLOAT` / `STRING` / `REGEX` lexical tokens. Trailing commas are allowed in
arrays, objects, calls and parameter lists.

### 4.1 Program and Declarations

```ebnf
program        = { top_item } ;

top_item       = [ "export" ] (
                     fn_decl
                   | type_decl
                   | class_decl
                   | module_decl
                   | extern_decl
                   | import_decl
                   | stmt
                 ) ;

fn_decl        = [ fn_modifiers ] "fn" IDENT fn_tail
               | fn_modifiers IDENT fn_tail ;      (* modifiers non-empty *)
fn_modifiers   = fn_modifier { fn_modifier } ;
fn_modifier    = "async" | "coroutine" | "thread" | "pthread" ;
fn_tail        = "(" [ param_list ] ")" [ ( ":" | "->" ) type ] block ;

param_list     = param { "," param } [ "," ] ;
param          = "..." IDENT [ ":" type ]
               | ( IDENT | pattern ) [ ":" type ] [ "=" expr ] ;

type_decl      = "type" IDENT "=" type ";" ;

class_decl     = ( "class" | "struct" ) IDENT "{"
                   { [ "export" ] class_member }
                 "}" [ ";" ] ;
class_member   = fn_decl
               | IDENT "(" [ param_list ] ")" [ ( ":" | "->" ) type ] block
               | IDENT [ ":" type ] [ "=" expr ] [ ";" | "," ] ;

module_decl    = ( "module" | "namespace" ) IDENT { "." IDENT } "{"
                   { [ "export" ] module_item }
                 "}" [ ";" ] ;
module_item    = fn_decl | type_decl | class_decl | module_decl | stmt ;

extern_decl    = "extern" [ STRING ] (
                     "struct" IDENT "{" { field_decl } "}" [ ";" ]
                   | "fn" IDENT "(" [ extern_params ] ")"
                       [ ( ":" | "->" ) type ] [ "from" STRING ] [ ";" ]
                 ) ;
field_decl     = property_name ":" type [ ";" | "," ] ;
extern_params  = extern_param { "," extern_param } [ "," ] ;
extern_param   = IDENT ":" type ;
```

Additional rules:

- `extern "lib" struct` is invalid; library prefixes apply only to `extern fn`.
- Using both a prefix library and `from` suffix on one `extern fn` is an error.
- `pthread` cannot combine with `async`/`coroutine`/`thread`, and pthread
  functions cannot contain `yield`.
- Without `fn`, a declaration may start directly with a function name only when at
  least one modifier preceded it, e.g. `coroutine gen(n) { ... }`.

### 4.2 Import Grammar

```ebnf
import_decl    = "import" STRING [ "as" IDENT ] ";"
               | "import" IDENT "from" STRING ";"
               | "import" "*" "as" IDENT "from" STRING ";"
               | "import" "{" import_name { "," import_name } "}"
                   "from" STRING ";" ;
import_name    = IDENT [ "as" IDENT ] ;
```

Literal dynamic import in expression position:

```ebnf
dynamic_import = "import" "(" STRING ")" ;
```

Both forms are compile-time expansion; the path MUST be a string literal.

### 4.3 Statements

```ebnf
stmt           = let_stmt
               | if_stmt
               | while_stmt
               | for_stmt
               | foreach_stmt
               | break_stmt
               | continue_stmt
               | try_stmt
               | throw_stmt
               | return_stmt
               | yield_stmt
               | module_decl
               | block
               | expr_stmt ;

let_stmt       = "let" IDENT [ ":" type ] [ "=" expr ] ";"
               | "let" pattern [ ":" type ] "=" expr ";" ;

if_stmt        = "if" "(" expr ")" stmt [ "else" stmt ] ;
while_stmt     = "while" "(" expr ")" stmt ;

for_stmt       = [ "parallel" ] "for" "("
                     [ for_init ] ";" [ expr ] ";" [ expr ]
                 ")" stmt
               | [ "parallel" ] "for" "("
                     IDENT "in" expr
                 ")" stmt
               | [ "parallel" ] "for" "("
                     "let" IDENT [ ":" type ] "in" expr
                 ")" stmt
               | [ "parallel" ] "for" [ "let" ] IDENT "in" expr stmt ;
for_init       = "let" IDENT [ ":" type ] [ "=" expr ]
               | expr ;

foreach_stmt   = [ "parallel" ] "foreach" [ "(" ]
                     [ "let" ] IDENT "in" expr
                 [ ")" ] stmt ;

break_stmt     = "break" ";" ;
continue_stmt  = "continue" ";" ;
try_stmt       = "try" block "catch" [ "(" IDENT ")" ] block ;
throw_stmt     = "throw" expr ";" ;
return_stmt    = "return" [ expr ] ";" ;
yield_stmt     = "yield" [ expr ] ";" ;
expr_stmt      = expr ";" ;
block          = "{" { stmt } "}" ;
```

`parallel` may only modify loops. Loop variable/body scope, `break` and
`continue` follow ordinary loop rules.

### 4.4 Expressions

```ebnf
expr           = assign ;
assign         = or_expr [ "=" assign ] ;       (* lvalue: ident/index/prop only *)
or_expr        = and_expr { "||" and_expr } ;
and_expr       = eq_expr { "&&" eq_expr } ;
eq_expr        = rel_expr { ( "==" | "!=" ) rel_expr } ;
rel_expr       = add_expr { ( "<" | "<=" | ">" | ">=" ) add_expr } ;
add_expr       = mul_expr { ( "+" | "-" ) mul_expr } ;
mul_expr       = unary { ( "*" | "/" | "%" ) unary } ;

unary          = ( "-" | "!" ) unary
               | "await" unary
               | "yield" expr
               | "spawn" unary
               | "pthread" ( lambda | postfix )
               | "thread" ( lambda | unary )
               | "async" lambda
               | "coroutine" lambda
               | postfix ;

postfix        = primary { call_suffix | index_suffix | prop_suffix } ;
call_suffix    = "(" [ arg_list ] ")" ;
arg_list       = arg { "," arg } [ "," ] ;
arg            = "..." expr | expr ;
index_suffix   = "[" expr "]" ;
prop_suffix    = "." property_name ;

primary        = INT | FLOAT | STRING | REGEX
               | "true" | "false" | "nil"
               | IDENT
               | "(" expr ")"
               | array_literal
               | object_literal
               | "asm" "(" STRING { "," expr } ")"
               | "new" IDENT { "." IDENT } [ "(" [ arg_list ] ")" ]
               | lambda ;

lambda         = "fn" fn_tail
               | ( "async" | "coroutine" | "thread" | "pthread" )
                 "fn" fn_tail ;

array_literal  = "[" [ array_item { "," array_item } [ "," ] ] "]" ;
array_item    = "..." expr | expr ;

object_literal = "{" [ object_item { "," object_item } [ "," ] ] "}" ;
object_item    = "..." expr
               | "[" expr "]" ":" expr
               | property_name ":" expr
               | IDENT ;

property_name  = IDENT | STRING | keyword ;
```

Rules:

- `IDENT` in call position optimizes to a named call; other callee expressions
  become function-value calls.
- `yield` consumes a full `expr` to its right (`yield i * 10` yields `(i * 10)`).
- `await` and `spawn` are right-associative unary operators.
- `pthread` / `thread` may precede a lambda or a call expression (`pthread
  worker(10)`).
- No ternary `?:`, no `new` beyond constructor calls, no bitwise operators, no
  compound assignment, no `++/--`.

### 4.5 Patterns and Types

```ebnf
pattern        = IDENT [ "=" expr ]
               | "[" [ pattern_item { "," pattern_item } [ "," ] ] "]"
               | "{" [ obj_pattern_item { "," obj_pattern_item } [ "," ] ]
                   [ "..." IDENT ] "}" ;
pattern_item   = "..." IDENT
               | pattern [ "=" expr ] ;
obj_pattern_item = ( IDENT | STRING )
                   [ ":" pattern [ "=" expr ] ]
                   [ "=" expr ] ;

type           = [ "?" ] type_atom { "[" "]" } ;
type_atom      = "[" type "]"
               | [ "struct" | "class" ] qualified_name
                 [ "<" type { "," type } ">" ] ;
qualified_name = IDENT { "." IDENT } ;
```

Rules:

- Array/object pattern `...rest` MUST be last.
- `[T]` and `T[]` are equivalent; `?T` allows `nil`.
- Built-in generic-style types: `array<T>`, `optional<T>`, `task<T>`,
  `coroutine<T>`, `raw_ptr<T>`, `raw_slice<T>` (and `raw_memory_*` aliases).
- `raw_*<T>` requires `T` to be a concrete numeric type.
- Annotations are accepted on `let`, function/lambda params/returns (`: T` or
  `-> T`), destructuring, and class/struct fields.

## 5. Values, Types and Static Checking

### 5.1 Runtime Value Model

All language values are 32-bit `TjValue`:

- tag 0: inline 29-bit signed `int` (two's complement).
- tag 1: special (`nil`, `false`, `true`, plus internal `missing` sentinel).
- tag 2: compact heap cell offset (string, array, object, Map, closure, wide
  number, typed array, raw wrapper, regex, fiber, C struct).
- tag 3: inline typed small integer: 4-bit subtype + 8/16-bit value
  (`i8`, `i16`, `u8`, `u16`).

### 5.2 Numeric Types

| Type | Range / precision | Storage |
| --- | --- | --- |
| `int` | `-268435456 .. 268435455` | tag 0 inline |
| `i8` / `i16` | signed 8/16-bit | tag 3 inline |
| `u8` / `u16` | unsigned 8/16-bit | tag 3 inline |
| `i32` / `u32` | signed/unsigned 32-bit | 2-cell heap object (8 B) |
| `i64` / `u64` | signed/unsigned 64-bit | 3-cell heap object (12 B) |
| `f32` / `f64` | IEEE-754 single/double | 2/3-cell heap object (8/12 B) |

### 5.3 Arithmetic, Conversion and Truthiness

- Integer `+ - * / %` compute after width promotion; result overflow/unsigned
  underflow is a runtime error; integer divide/modulo by zero is an error.
- Integer `/` truncates toward zero; `%` sign follows the dividend (C semantics).
- Floating arithmetic follows IEEE-754: `f32` with `f32` stays `f32`; any `f64`
  promotes to `f64`; divide by zero yields `inf`/`nan`; `%` uses `fmod`.
- Mixed same-sign integers promote to the wider type; signed/unsigned mixes
  promote to a signed type able to hold both (`u8 + i8 -> i16`,
  `u32 + i32 -> i64`); mixing `u64` with signed integers requires explicit
  conversion.
- Explicit conversions:
  ```text
  int(x) i8(x) i16(x) i32(x) i64(x)
  u8(x) u16(x) u32(x) u64(x) f32(x) f64(x)
  ```
  Float-to-int truncates toward zero; NaN, infinity or out-of-range values error;
  unsigned conversion rejects negative/out-of-range values.
- `==`/`!=` compare numbers by value across numeric types, strings by content,
  arrays/objects/Maps/closures by identity; floating `NaN != NaN`.
- Only `nil` and `false` are falsy. `0`, `""`, `[]`, `{}` are truthy.
- `&&` / `||` short-circuit and normalize their result to `bool`.
- `+` is numeric addition or string concatenation; any other combination errors.
- Only `=` assignment exists; lvalues are identifiers, index expressions or
  property expressions. `let` creates a new binding; reassignment uses `=`.

### 5.4 Mandatory Static Type Checking and Inference

Every compilation runs a static type-checking/inference pass after parsing and
before scalar replacement/bytecode generation. This applies to `--check`,
`--no-jit`, JIT execution and Zygote preload. Type errors fail compilation with
`type error: ...` and no VM is started.

**Inference scope**:

- unannotated `let`/destructuring variables;
- expressions (literals, variables, arithmetic/comparison/logic, index, property,
  array/object literals, lambdas, `await`/`spawn`/`yield`);
- function/lambda parameters from defaults and call sites (iterative), and
  unannotated function/method/constructor return types (fixed-point iteration,
  forward/mutual recursion supported);
- class/struct fields and constructors, FFI constructors and `extern fn`
  signatures, `type` aliases, `module`-qualified types;
- `async fn` calls infer `task<T>`, `coroutine`/`yield`-thread calls infer
  `coroutine<T>`, `await` unwraps to `T`; `await_all` preserves element task
  result types.

**Mandatory check scope**:

- explicit annotations, assignment, array elements, object/class/FFI fields;
- function/lambda arguments and return values;
- arithmetic, comparison and concatenation operands; integer indices;
- destructuring shapes; class/FFI member existence;
- common builtin argument/return types; calling non-function values; unknown
  variables/functions.

**Annotation semantics**:

- Runtime matching is exact; there is no implicit narrowing/conversion.
  `let x: i32 = 1;` is a compile-time error because plain `1` is `int`; use
  `1i32` or `i32(1)`.
- Inferred numeric locals may widen across numeric kinds on reassignment, e.g.
  `let x = 0; x = i32(41) + 1i32;` (runtime allows changing numeric kind in the
  same slot). Non-numeric conflicts still fail.
- Dynamic boundaries remain progressively safe: explicit `any`, unknown internal
  types (dynamic objects/Maps, some OS/FFI pointer returns, unannotated params
  reused across conflicting types) remain dynamic values and retain runtime
  `type_check`/entry/return/`let`/field checks.
- Runtime memory cost is zero: type graphs/constraint tables/scopes live in a
  temporary compile arena and are freed after checking.

**Built-in type names**: `any`, `number`, `float`, `int`, `i8/i16/i32/i64`,
`u8/u16/u32/u64`, `f32/f64`, `bool`, `string`, `array`, `object`, `map`,
`function`, `task<T>`, `coroutine<T>`, `raw_ptr<T>`, `raw_slice<T>`, `nil`;
`T[]`/`[T]` (array, recursively checked), `?T` (optional); `array<T>`,
`optional<T>`, typed-array names (`byte_array`, `u8_array`, `i32_array`,
`f64_array`, etc.), `struct Point`, `class Counter`, `M.Item`.

### 5.5 `typeof` Results

```text
"nil" "bool" "int" "i8" "i16" "i32" "i64"
"u8" "u16" "u32" "u64" "f32" "f64"
"string" "array" "object" "function" "regex" "coroutine"
"int_array"
"u8_array" "i8_array" "i16_array" "i32_array" "i64_array"
"u16_array" "u32_array" "u64_array" "f32_array" "f64_array"
"raw_ptr" "raw_slice" "struct"   // "struct" = extern C struct
```

`map` and user `class`/`struct` instances report `"object"`; type annotations
can require `map` explicitly. `typeof` on a typed array returns its concrete type
name. `typeof` on raw values does not include the element width.

## 6. Declarations, Scopes and Functions

### 6.1 Variables and Scopes

- A block `{ ... }` creates a lexical scope; shadowing outer variables is allowed.
- Duplicate declarations in the same scope are compile errors.
- `let x;` initializes to `nil`.
- Top-level statements form the entry function; top-level `fn`s are visible
  forward and support recursion/mutual recursion.
- Top-level `let` bindings belong to the implicit entry function and are NOT
  visible inside separately declared top-level `fn`s. Pass them as parameters or
  put shared state in a `module` object (modules are registered in VM globals).
- Function/type/class declarations live at top level or inside `module`/
  `namespace`; inside ordinary function bodies create function values with
  lambdas.

### 6.2 Closures

Function values use `HJ_CLOSURE`: `[header env_count][fid][env0..envN]`, 4 B per
slot. Captures are **snapshot-style**: creating a closure copies captured values;
writes inside the closure update only that closure's own capture slot. Multiple
closures do NOT share a mutable upvalue. For shared mutable state across calls
use an array, object, Map or module object field.

### 6.3 Calls, Defaults, Variadics and Spread

- User functions record fixed parameter count, minimum argument count and
  `variadic` flag.
- Omitted parameters receive internal `TJ_MISSING` at function entry; default
  expressions evaluate only when the argument is missing.
- Explicitly passing `nil` does NOT trigger a default.
- Too few/too many arguments raise errors distinguishing fixed and default ranges.
- `...rest` collects extra arguments into an array.
- Spread arguments or dynamic function values use the dynamic call path.
- Functions may recurse; falling off the end returns `nil`.
- Named functions can be used as values; builtins can be passed and called as
  function values.

### 6.4 Destructuring and Spread

```text
let [a, b = 20, ...rest] = [1, 2, 3, 4];
let {x, y: renamed = 9, ...other} = {x: 5, w: 7};
fn add3(a, b, c) { return a + b + c; }
let args = [10, 20, 30];
print(add3(...args));       // 60
print([0, ...args, 40]);    // [0, 10, 20, 30, 40]
print({...{a: 1, b: 2}, b: 3, c: 4}); // {a: 1, b: 3, c: 4}
```

Defaults use the internal `missing` sentinel; object rest/spread results remain
compact objects (or Maps when dynamic keys are involved).

## 7. Data Types and Runtime Semantics

### 7.1 Arrays, Strings and Indexing

- Ordinary `array` is fixed-length; elements are 4 B `TjValue`; `append(arr, v)`
  returns a new array without mutating the original.
- Indices MUST be integers; negative/out-of-range indices are runtime errors.
- Strings are immutable, indexed by byte. `seq_get`/`foreach` on a string returns
  a one-byte string; `char_code(s, i)` returns 0-255 or -1.
- `seq_get_opt(seq, i)` returns internal `missing` out of bounds (usable in
  destructuring default branches).
- Typed-array reads/writes check element range and convert numeric values.

### 7.2 Objects, Maps and Dynamic Keys

- Purely static object literals use fixed `HJ_OBJECT`; field keys are compile-time
  key ids.
- Object literals with computed properties `[expr]: value` and `map(...)` use
  dynamic `HJ_MAP` (3-cell header + backing array) supporting arbitrary key
  add/delete.
- Once source uses string-key access/add on an object (`obj[k]`, `obj["new"]`),
  its object literals automatically degrade to `HJ_MAP`.
- Map string keys compare by content; numeric keys compare by value.
- Object/Map spread mixes both and produces a Map.
- `len(array/string/typed array/raw_slice/object/map)` returns length/element
  count/field count/key-value count.

### 7.3 Typed Arrays and Struct/Class Arrays

Typed-array constructors and aliases:

```text
int_array, i8_array, i16_array, i32_array, i64_array
u8_array, u16_array, u32_array, u64_array
f32_array, f64_array, byte_array
uint_array, float_array, double_array
int8_array, int16_array, int32_array, int64_array
uint8_array, uint16_array, uint32_array, uint64_array
float32_array, float64_array
```

Aliases: `byte_array == u8_array`, `uint_array == u32_array`,
`float_array == f64_array`, `double_array == f64_array`, plus the explicit-width
aliases above.

Construction forms:

- `X_array(n)` -> length `n`, zero-filled.
- `X_array(n, fill)` -> length `n`, each element checked/converted from `fill`.
- `X_array(array | typed_array | string)` -> copy and convert elements.

Operations: `len`, `a[i]` read/write with range/type checks, `foreach`, `seq_get`,
`seq_get_opt`, `append` (returns a new same-type typed array), `seq_slice`
(same-type slice), spread/concat, `print`, `str`, `json_stringify`, `typeof`
(concrete type name).

Struct/class array annotations: `T[]` / `[T]`, prefix forms `struct Point[]`,
`class Point[]`, nested `Point[][]`, function params/returns, struct fields,
module types `M.Item[]`. Element annotations recursively verify `__class`;
ordinary arrays store references (each element is an independent compact heap
object).

### 7.4 Raw Memory

Types:

| Type | Alias | Content | Bounds check | Allowed operations |
| --- | --- | --- | --- | --- |
| `raw_ptr<T>` | `raw_memory_ptr<T>` | 64-bit address only | **none** (only null/address overflow) | `p[i]` read/write, `p +/- int`, `==`/`!=`, FFI `ptr`, `raw_slice_of(p, len)` |
| `raw_slice<T>` | `raw_memory_slice<T>` | 64-bit address + length | `0 <= i < len` for `s[i]`, out-of-range runtime error | `s[i]`, `len(s)`, `foreach`, `seq_get`/`seq_get_opt`, `raw_ptr_of(s)`, FFI `ptr` |

`T` MUST be one of `int/i8/i16/i32/i64/u8/u16/u32/u64/f32/f64` (or a `type`
alias resolving to one). Strings, arrays, struct/class, `any` are compile-time
errors.

Raw builtins:

| Function | Behavior |
| --- | --- |
| `raw_alloc<T>(n)` | allocate `n` zeroed `T` (`calloc` or anonymous `mmap` for >= 256 KiB); returns `raw_slice<T>` (`n >= 0`) |
| `raw_null<T>()` | `raw_ptr<T>` with address 0 |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>` |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + non-negative length -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(addr)` | `u64`/FFI address -> `raw_ptr<T>` |
| `raw_slice_from_address<T>(addr, len)` | address + length -> `raw_slice<T>` |
| `raw_address(raw)` | `raw_ptr`/`raw_slice` -> `u64` address |
| `raw_free_memory(raw)` | `free`/`munmap` the address and zero this wrapper's address; other aliases are NOT invalidated; double-free is UB |

`<T>` MUST be explicit on `raw_alloc<T>` / `raw_null<T>` /
`raw_ptr_from_address<T>` / `raw_slice_from_address<T>`; missing/wrong type args
are compile-time errors.

Memory/lifetime rules:

- Underlying `raw_alloc` memory is non-moving, non-GC-scanned zeroed host memory (`calloc`, or anonymous `mmap` for >= 256 KiB).
  The wrapper lives in the GC heap as 4 cells (16 B: header, raw marker +
  elem_kind, address lo32/hi32); GC moves only the wrapper and never rewrites the
  raw address.
- MUST NOT store addresses of GC heap objects (ordinary arrays, typed arrays,
  strings, objects, structs/classes, C struct payloads) into `raw_ptr`;
  compaction/young-gen copying can move them and GC may reclaim them.
- `raw_free_memory` frees the address and zeroes only the passed wrapper. Callers
  MUST guarantee a single free per address and no access through any alias after
  free. GC never automatically frees raw memory.
- `raw_slice_of` / `raw_slice_from_address` lengths are declarations only; the
  caller guarantees the real accessible range. `raw_slice_from_address` does not
  verify allocation size.
- `raw_ptr` pointer arithmetic/indexing only checks null, integer index and
  address overflow; it never knows allocation size.
- `len(raw_ptr)` and `foreach` over `raw_ptr` are errors. `append`, `seq_slice`,
  `array_concat` and `json_stringify` reject raw memory.
- FFI `ptr` parameters and extern-struct `ptr` fields directly accept
  `raw_ptr`/`raw_slice` (passing the internal 64-bit address without copying). A
  C-returned `ptr` is a `u64`; wrap with `raw_ptr_from_address<T>` /
  `raw_slice_from_address<T>`.
- Mismatched element types (e.g. `raw_slice<i32>` vs `raw_slice<i64>`) are
  rejected by static checking; no implicit conversion.
- `pthread` deep-copies raw arguments as the bare address value, not the
  underlying memory; cross-thread lifetime/synchronization is the caller's
  responsibility. After Zygote fork, parent/child address spaces are independent
  COW; raw addresses are NOT cross-process shared memory.
- JIT fast paths cover `raw_slice.len()` inline and `GETIDX`/`SETIDX` for
  `int/i8/i16/u8/u16/i32/u32/f32` elements; `i64/u64/f64`, negative/wide indices,
  pointer arithmetic/equality and error edges fall back to shared cold helpers
  with identical semantics. Eligible raw self-recursive functions use native
  fast recursive entry and deopt to the interpreter on guard failure.

### 7.5 `type`, `struct`, `class`

```text
type Score = int;
type ScoreList = [Score];

struct Point {
  x: f64;
  y: f64 = 1.5;
}

class Counter {
  value: int = 0;
  fn init(start: int = 0): int { this.value = start; return start; }
  fn inc(by: int = 1): int { this.value = this.value + by; return this.value; }
}

let c: Counter = new Counter(10);
let p = Point(2.0);    // y defaults to 1.5
```

Rules:

- `type Name = Type;` is a compile-time alias producing no runtime heap object;
  aliases may reference later-declared types.
- `struct` without explicit `init` accepts positional arguments in field order;
  field defaults apply when arguments are omitted.
- `class` constructor method name may be `init`, `constructor` or the class name;
  method shorthand `inc(by = 1) { ... }` is also accepted. Both `new Name(...)`
  and `Name(...)` construct instances.
- Methods access instance fields via `this`. Instances carry a hidden `__class`
  field and fix all known fields/method names at creation time.
- There is NO inheritance/`extends`/`super`, `static` members, visibility
  modifiers, interfaces/traits, destructors, operator overloading or generics on
  user functions.

### 7.6 Exceptions

```text
try {
  risky(-1);
} catch (e) {
  print("caught", e);
}
try {
  risky(1);
} catch {
  print("no binding");
}
```

- Syntax is `try block catch [(ident)] block`; catch is always required.
- No `finally`.
- `throw expr;` can throw any value.
- `return`/`break`/`continue` leaving `try` automatically pop the handler frame.
- ONLY explicit `throw` is catchable. Ordinary runtime errors (integer overflow,
  out-of-bounds, type error, division by zero, etc.) use the VM runtime-error
  path and terminate execution; they are NOT caught by `catch`.
- Uncaught explicit `throw` reports `uncaught throw`.

### 7.7 Modules, Namespaces and Import

```text
module Math {
  let base: int = 10;
  fn add(a: int, b: int = 2): int { return a + b + base; }
  namespace Deep { fn square(x: int): int { return x * x; } }
}
print(Math.add(1), Math.Deep.square(6));
module A.B { fn f() { return 1; } }
```

- `namespace` is a synonym for `module`. A module runtime object stores internal
  `let`s as mutable fields; internal `fn`s capture the module object. Modules are
  also registered in VM globals; other top-level code accesses `Module.name`.
- Dotted module declarations create nested namespaces.
- Static import forms:
  ```text
  import "lib.tj";
  import "lib.tj" as Lib;
  import Lib from "lib.tj";
  import * as Helpers from "sub/helper.tj";
  import { add, base as b } from "lib.tj";
  ```
- Exported declarations use `export` prefix on `fn`, `let`, `struct`, `class`,
  nested modules, etc.
- Literal `import("lib.tj")` is compile-time-resolved and returns the module
  value; non-literal dynamic paths are compile-time errors.
- Imports expand in a source preprocessing/compiler phase shared by files, stdin
  and the `tj_compile*` APIs. Relative paths resolve against the current source
  file (cwd for stdin); nested imports are supported.
- Bare package names resolve in order: `:`-separated directories in `TJ_PATH`,
  then `stdlib/`, then `stdlib/` next to the executable. Built-in modules:
  `std/fs`, `std/os`, `std/path`, `std/http`, `std/url`, `std/time`,
  `std/crypto`, `std/json`, `std/map`, `std/net`, `std/kmp`.

### 7.8 Regular Expressions

```text
let re = /^a+b$/i;
regex_match(re, "AAb")        // true: full-string match
regex_search(/b+/, "abbb")    // true: anywhere
regex_find(/[0-9]+/, "x123y") // "123" or nil
regex_index(/world/, "hello world") // 6 or -1
regex_replace(/([a-z]+)([0-9]+)/g, "a1 b22", "$2:$1") // "1:a 22:b"
regex_split(/,+/, "a,,b,c")   // ["a", "b", "c"]
regex(pattern, flags)         // runtime constructor
```

Flags: `i` case-insensitive, `g` global, `m` multiline. Implementation uses POSIX
`regcomp`/`regexec`, compiling and freeing per call with no resident regex cache.

### 7.9 Loops and Parallel Loops

- `while (cond)` repeats while truthy.
- `for (init; cond; update)` runs init once, then cond/body/update per iteration.
- `for`/`foreach x in iterable` traverses by `len` + `seq_get` in order (arrays,
  strings, typed arrays, `raw_slice`).
- `break` exits the nearest loop; `continue` starts the next iteration (`for`
  still runs update). Loop variables/body have block scope.
- `parallel for` / `parallel foreach` lower a parallel-safe body into a closure
  and dispatch one worker-VM job per iteration through the pthread worker pool,
  then join all handles. Safe means: no `break`/`continue`/`return`/`yield`/
  `await`, no print/mutating builtin calls, no writes to outer ordinary
  variables/arrays/objects; local declarations/computation, atomic handles,
  user-function calls and writes through outer `raw_ptr`/`raw_slice` bindings are
  allowed. Atomic handles and raw addresses are shared; ordinary heap values are
  copied per worker. Unsafe bodies fall back to deterministic sequential order.

## 8. Concurrency and Async Model

### 8.1 Execution-Model Matrix

| Construct | Execution model | Driven by |
| --- | --- | --- |
| `coroutine fn` / `coroutine name` | single-thread cooperative fiber | `resume` / `send` / `await` |
| `async fn` | single-thread event-loop task | automatic scheduler; `await`/combinators |
| `thread fn` containing `yield` | single-thread cooperative fiber | `resume` / `join` / `await` |
| `thread fn` without `yield` | real POSIX pthread | `join` / `pthread_join` |
| `spawn f(args)` | single-thread event-loop fiber | automatic scheduler; `await`/`join` |
| `pthread fn` / `pthread` call / `pthread_spawn` | real POSIX pthread | `join` / `pthread_join` / `await` |

### 8.2 Coroutine / `yield`

```text
coroutine fn gen(n) {
  let i = 0;
  while (i < n) {
    let v = yield i * 10;
    if (v != nil) { print("got", v); }
    i = i + 1;
  }
  return -1;
}
let c = gen(3);
print(resume(c));         // 0
print(send(c, 5));        // got 5, 10
print(coroutine_done(c)); // false
```

- `coroutine fn f(...) {}` / `coroutine f(...) {}` declare a coroutine; calling
  creates a fiber handle without running the body.
- `yield expr` is an expression (`yield;` and `let x = yield expr;` allowed).
- `resume(co[, value])` / `send(co, value)` resumes and returns the next yielded
  value or final return value.
- `coroutine_done(co)` checks completion.
- Coroutines are single-thread cooperative fibers; no preemption.

### 8.3 Real `async/await`

```text
async fn leaf(x) { return x * x; }
async fn mid(x) { return await leaf(x) + await leaf(x + 1); }
let task = mid(3);
print(await task);        // 25
print(await 9);           // 9 (ordinary values pass through)
let lam = async fn(x) { return x + 1; };
print(await lam(10));
let a = leaf(2), b = leaf(3);
print(await_all([a, b])); // [4, 9]
print(await_timeout(mid(9), 100));
```

Semantics:

- Calling an `async fn` immediately returns a task handle and enqueues the task
  on the event loop ready queue; the body starts when scheduled and yields at
  `await`/`sleep_async`/`sleep_ms`/fd wait.
- `await expr` cooperatively waits for a task handle and returns its result;
  ordinary values pass through unchanged. Waiting on a pthread handle inside an
  async task uses a lazily created per-VM self-pipe completion notification (no
  timer polling).
- Failed tasks store the original `throw` value or runtime error text; `await`
  rethrows it and it can be caught with `try/catch`. Errors never observed by a
  waiter are reported as `uncaught throw` when the event-loop drain finishes
  (including automatic drain before program exit).
- Single-thread, non-preemptive: a CPU-bound async loop blocks other tasks on the
  same VM. Use real `pthread` or child processes for multi-core CPU parallelism.
- Scheduler uses kqueue (macOS) / epoll (Linux), watching task completion, timer
  deadlines and fd readability/writability. If all remaining tasks are blocked
  with no ready task, timer or wakeable fd, it reports `async deadlock`.
- Top-level exit automatically drains unfinished async/spawn tasks.
  `run_event_loop([timeout_ms])` can drain in the middle and returns the number of
  tasks completed; on timeout it returns early leaving remaining tasks.

Async API:

| Call | Semantics |
| --- | --- |
| `async fn(...) { ... }` | async lambda; async functions may also be class methods, module members and closures |
| `sleep_async(ms)` / `async_sleep(ms)` | awaitable timer; `sleep_ms(ms)` inside async uses the same path |
| `run_event_loop([timeout_ms])` / `async_run([timeout_ms])` | drain event loop, return completed task count; timeout returns early preserving tasks |
| `task_done(task)` / `async_done(task)` | whether task is complete (including failed/cancelled) |
| `task_cancel(task)` / `async_cancel(task)` | cancel task and cascade-cancel its child tasks and current await target; waiting tasks finish immediately, running tasks stop at the next await/yield/sleep/fd checkpoint |
| `await_all(tasks)` / `async_all(tasks)` | wait for all tasks, return result array; any failure throws; does NOT auto-cancel siblings |
| `await_any(tasks)` / `await_race(tasks)` / `async_race(tasks)` | return first completed task result; failures throw; does NOT auto-cancel siblings |
| `await_timeout(task, ms)` / `with_timeout(task, ms)` | deadline wait; on timeout cancels target chain and throws `"await timeout"` |
| `async_pending()` | number of scheduled unfinished tasks |
| `spawn f(args)` | create scheduled fiber task from function value + args array; wait with `await`/`join` |
| `join(task)` / `pthread_join(handle)` | wait for fiber or pthread, return result; `await` also accepts pthread handles |

Additional rules:

- `await_all`/`await_any` do not cancel remaining tasks; call `task_cancel`
  explicitly or use `await_timeout`.
- Returning another task handle from an `async fn` does NOT auto-flatten
  (no Promise assimilation); write `return await other()` or await the result
  again.
- Awaiting a coroutine that yields continues resuming it and ignores intermediate
  yield values; use `coroutine` + `resume/send` for step-by-step values.
- Type annotations: `task<T>` for async task handles, `coroutine<T>` for
  coroutine/yield-thread handles; `await` has static result type `T`.

### 8.4 Real pthreads and Synchronization

```text
let counter = atomic(0);
pthread fn worker(n, counter) {
  let i = 0;
  while (i < n) { atomic_add(counter, 1); i = i + 1; }
  return n * 2;
}
let h1 = worker(500, counter);
let h2 = pthread worker(700, counter);
print(pthread_join(h1), join(h2), atomic_load(counter));
```

- `pthread fn` / `pthread f(args)` / `pthread_spawn` / `pthread_create` use POSIX
  `pthread_create` and can run on multiple CPU cores.
- Each worker owns an independent VM, heap, GC and value stack. Arguments,
  closure captures, arrays, objects, Maps, structs and return values are
  deep-copied at boundaries; ordinary heap objects are not shared.
- Worker errors are rethrown at `join`/`pthread_join`.
- Synchronization handles:
  ```text
  atomic(initial) / atomic_load(a) / atomic_store(a, v)
  atomic_add(a, delta) / atomic_sub(a, delta)
  atomic_exchange(a, v) / atomic_cas(a, expected, desired) / atomic_free(a)

  mutex() / mutex_lock(m) / mutex_trylock(m) / mutex_unlock(m) / mutex_free(m)
  cond() / cond_wait(cv) / cond_signal(cv) / cond_broadcast(cv) / cond_free(cv)
  mutex_lock_async(m) / cond_wait_async(cv, m)
  pthread_self() / pthread_yield() / pthread_sleep_ms(ms)
  ```
  Compatibility aliases `pthread_mutex_*`, `pthread_cond_*`, `pthread_create`
  exist.
- Worker default native stack: 1 MiB; lazily allocated isolated heap. VM exit
  joins unreclaimed threads and frees resources.
- Per-VM lazy shared self-pipe set: one wake-fd set per VM (not per thread).
  Worker completion sets done + writes one byte; event loop wakes waiters and
  joins. `mutex_lock`/`cond_wait` inside async tasks wait cooperatively and are
  woken by unlock/signal writing the same self-pipe; sync contexts/non-async
  workers use native pthread mutex/cond.
- Cancelling a wait on a pthread only cancels the wait; it does NOT kill the OS
  worker, which can still be joined/awaited later or reclaimed at VM exit.
- Cancelling `cond_wait` inside async releases the mutex and does not reacquire it
  automatically.
- Workers do NOT auto-copy module globals/initialized import state and do not
  share ordinary heap objects. Pass values as arguments or use sync handles.

### 8.5 Event-Driven IO Integration

Automatically cooperative inside async tasks:

- `sleep_ms`, `sock_*`, `tcp_connect`, plain `http_get`/`http_post` and the https
  curl subprocess fallback;
- `proc_wait` (Linux `pidfd_open` / macOS `EVFILT_PROC`, no polling),
  `proc_run`, `proc_wait_handle`, `fd_read`/`fd_write` (EAGAIN suspends and
  restores flags), pthread waits, `mutex_lock`/`cond_wait`.

Still synchronous/blocking:

- filesystem APIs, DNS resolution, `fork`/`exec`, pthread/worker VM creation and
  deep copies, explicit non-async context calls.

## 9. FFI and Inline ARM64 Assembly

### 9.1 `extern struct`

```text
extern struct Vec { x: f64; y: f64; }
let v = Vec(3.0, 4.0);
print(v.x, v.y);

extern struct Inner { a: i32; b: i32; }
extern struct Outer { head: i32; inner: Inner; tail: i64; }
let o = Outer(1i32, Inner(2i32, 3i32), 4i64);
o.inner.a = 40i32;
```

- `extern struct` maps to `HJ_CSTRUCT` native byte payload with natural C ABI
  alignment and nested struct layout. Constructor and field/nested-field
  read/write happen in the VM.

### 9.2 `extern fn`

```text
extern fn vec_dot(a: Vec, b: Vec): f64 from "./libvec.dylib";
extern "c" fn strlen(s: cstr): u64;
extern fn malloc(n: u64): ptr from "c";
extern fn free(p: ptr) from "c";

extern fn name(params): ReturnType from "library";
extern "library" fn name(params): ReturnType;
extern fn name(params): ReturnType;  // default: current process symbols
```

- Supported FFI types: `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/ptr/cstr/bool/void`
  and extern struct params/nested structs. Common aliases: `int->i32`,
  `uint->u32`, `double->f64`, `float->f32`, `char->i8`.
- `cstr` return auto-converts to string. `ptr` arguments and extern-struct `ptr`
  fields accept `u64`, typed-array data pointers, C struct payloads and
  `raw_ptr<T>`/`raw_slice<T>` (raw passes internal 64-bit address without copy).
  C-returned `ptr` is `u64`; wrap with `raw_ptr_from_address<T>` /
  `raw_slice_from_address<T>`.
- Libraries load lazily with `dlopen`/`dlsym` and cache symbols; `"c"`/`""` search
  current-process symbols, `"m"` searches libm.
- ARM64 uses handwritten ABI thunks (x0-x7 / d0-d7). JIT routes synthetic
  extern/constructor functions through runtime helpers.
- Limits: ARM64 ABI only; max 8 parameters; struct params pass by pointer; C
  functions cannot return structs by value (compile-time error).

### 9.3 Inline `asm`

`asm("instructions", arg0, ...)` is an expression taking up to 4 integer
arguments (converted via `i64`) placed in `x0..x3`; returns `x0` as `i64`.

```text
let x = asm("mov x0, x0\nlsl x0, x0, #2\nadd x0, x0, x1", 10, 5);
```

Allowed straight-line instruction subset:

- `mov xd, xm` / `mov xd, #imm` (64-bit immediates auto-expanded)
- `add` / `sub`
- `mul`, `sdiv`, `udiv`
- `and`, `orr`, `eor`
- `lsl`, `lsr`, `asr` (immediate or register)
- `cmp`, `csel`, `cset`, `neg`, `clz`, `rbit`, `nop`

Registers MUST be `x0..x17` only; `x18..x30`, `sp`, `xzr` are forbidden. Memory
access, branches and calls are forbidden. Separate instructions with `\n` or `;`;
`//` comments are supported. Only ARM64 targets have real native execution; the
interpreter simulates the same subset.

## 10. Builtins and Standard Library Reference

### 10.1 Core and I/O

| Function | Behavior |
| --- | --- |
| `print(...)` | prints space-separated values; containers recursively formatted with depth limit |
| `len(x)` | string byte length; array/typed-array/`raw_slice` element count; object field count; Map/raw rules above |
| `append(arr, v)` | returns a new array/typed array with element appended; does not mutate original |
| `typeof(x)` | type name string (see 5.5) |
| `str(x)` | scalar to string; containers return `<array:N>` / `<object:N>` |
| `assert(cond)` | runtime error when falsy |
| `array(n, fill)` | fixed-length ordinary array of `n` copies of `fill` |
| `arg([i])` | integer `--arg` at index i (default 0), absent -> `nil` |
| `str_arg([i])` | string `--str-arg` at index i (default 0), absent -> `nil` |
| `random([n])` | no arg: `[0,1)` `f64`; integer n: `[0,n)` `int` |

### 10.2 Strings and Sequences

| Function | Behavior |
| --- | --- |
| `char_code(s, i)` | byte 0..255 at i, or -1 out of range |
| `str_slice(s, start, count)` | new string from byte slice |
| `str_find(s, needle, start)` | substring search, byte index or -1 |
| `str_count(s, needle)` | overlapping occurrence count; empty needle returns 0 |
| `str_replace(s, from, to)` | non-overlapping global replacement |
| `seq_get(seq, i)` | element from array/typed array/`raw_slice`/`raw_ptr`/string/Map |
| `seq_get_opt(seq, i)` | out-of-bounds returns internal `missing` sentinel |
| `seq_slice(seq, start)` | sequence slice (same kind for typed arrays/raw) |
| `array_concat(a, b)` | concatenate arrays/typed arrays (not raw memory) |

### 10.3 Dynamic Objects and Maps

| Function | Behavior |
| --- | --- |
| `map(...)` | create dynamic Map from `key, value` pairs |
| `map_set(m, k, v)` | set/add key |
| `map_get(m, k)` | get key or `nil` if absent |
| `map_has(m, k)` | key presence |
| `map_delete(m, k)` | remove key |
| `map_keys(m)` / `map_values(m)` | arrays of keys/values |
| `obj_get_opt(obj, key_id)` | low-level optional field read |
| `obj_rest(...)` | internal helper for object destructuring rest |
| `object_merge(a, b)` | object/Map spread merge |
| `object_put(obj, key_id, val)` | low-level field write |
| `nested_set(obj, path, val)` | low-level nested field set helper |
| `type_check(value, type_desc)` | low-level runtime annotation check helper |

### 10.4 Conversions and Math

Conversions:

```text
int(x)  i8(x) i16(x) i32(x) i64(x)
u8(x) u16(x) u32(x) u64(x) f32(x) f64(x)
```

Math set:

```text
abs fabs floor ceil round trunc sign fround sqrt cbrt pow
exp exp2 expm1 log log2 log10 log1p
sin cos tan asin acos atan atan2
sinh cosh tanh asinh acosh atanh
degrees deg radians rad
hypot fmod remainder copysign fma ldexp scalbn frexp modf nextafter isclose
isnan isinf isfinite signbit
erf erfc gamma lgamma
gcd lcm isqrt clz32 imul clamp min max
```

Type rules:

- Unary float funcs: `f32` input -> `f32`, other numeric input -> `f64`.
- Binary/ternary float funcs: any `f64` -> `f64`; else any `f32` -> compute/return
  `f32`; all-integer input -> `f64`.
- `abs` preserves integer type (minimum signed value abs overflows and errors);
  `floor`/`ceil`/`round`/`trunc` return integer input unchanged; `min`/`max`/
  `clamp` return the selected argument's original type.
- `round` follows JavaScript `Math.round` (0.5 toward `+inf`, preserves `-0`);
  `frexp(x)` -> `[mantissa, exponent]`; `modf(x)` -> `[fraction, integer]`.
- `min`/`max`/`hypot`/`gcd`/`lcm` accept 0+ args; `log(x[, base])`;
  `isclose(a, b[, rel_tol[, abs_tol]])`; `clz32`/`imul` use ECMAScript
  ToUint32/ToInt32.
- All math functions work in interpreter and JIT; `sqrt` has native `fsqrt` fast
  path, others use builtin helpers.

### 10.5 JSON, Regex, Encoding and Hashing

| Function | Behavior |
| --- | --- |
| `json_parse(s)` | parse JSON string |
| `json_stringify(v)` | serialize JSON; typed arrays serialize as arrays |
| `md5_hex(data)` | 32-char hex; supports string/byte/typed array |
| `sha256_hex(data)` | SHA-256 hex string |
| `base64_encode(data)` / `base64_decode(s)` | Base64 |
| `url_encode(s)` / `url_decode(s)` | URL encoding |
| `random_bytes(n)` | n secure random bytes |
| `regex(pattern, flags)` | construct regex value |
| `regex_match(re, s)` | full-string match bool |
| `regex_search(re, s)` | anywhere match bool |
| `regex_find(re, s)` | first match string or `nil` |
| `regex_index(re, s)` | byte index or -1 |
| `regex_replace(re, s, repl)` | `g` global + `$1`/`\1` captures |
| `regex_split(re, s)` | array of strings |

### 10.6 Files, Paths, OS, Time, Process and Network

Filesystem:

```text
read_file(path) write_file(path, data) append_file(path, data)
file_stat(path)       // {size, mode, mtime, is_dir, is_file, uid}
list_dir(path) path_exists(path)
remove_file(path) rename_file(src, dst) make_dir(path) remove_dir(path)
```

Paths:

```text
path_join(...) path_dirname(path) path_basename(path)
path_extname(path) path_is_abs(path) path_normalize(path)
```

Environment, cwd, time:

```text
env_get(name) env_set(name, value) env_all()
getcwd() chdir(path) getpid() platform()
now_ms() now_us() monotonic_ms() sleep_ms(ms)
```

Child processes and pipes:

```text
proc_spawn(cmd)
proc_wait(pid) / proc_try_wait(pid) / proc_kill(pid, sig)
proc_run(program[, args][, opts_or_timeout])   // {code, stdout, stderr, timed_out}
proc_start(program[, args][, opts])            // handle map pid/in/out/err/timeout_ms
proc_wait_handle(handle[, timeout_ms])
proc_kill_handle(handle[, sig])
fd_read(fd[, max]) / fd_write(fd, data) / fd_close(fd)
```

`proc_start` options support `{timeout_ms, cwd, env, stdin, args}`. In async
tasks, `proc_wait` uses `pidfd_open`/`EVFILT_PROC`; `proc_run` and
`proc_wait_handle` use a multi-fd + child-exit state machine, reading/writing
stdin/stdout/stderr without blocking other tasks; cancelling capture closes
pipes, kills and reaps the child. Non-async contexts stay synchronous.
`fork`/`exec` themselves remain synchronous.

Network and HTTP:

```text
tcp_listen(port) tcp_connect(port) sock_accept(fd)
sock_read(fd) sock_write(fd, s) sock_close(fd) sock_error(fd)
net_watch(fd, events) net_wait(timeout_ms) net_ready(i)
http_get(url[, timeout_ms]) http_post(url[, body][, timeout_ms])
```

`net_watch` events: `1` readable, `2` writable, `3` both, `0` unregister.
`http_get`/`http_post` return `{status, headers, body}`; async plain HTTP and the
https curl subprocess fallback are event-driven.

### 10.7 Concurrency/Sync Functions

```text
resume(co[, value]) / send(co, value) / coroutine_done(co)
await(expr) / yield(expr) / spawn(fn, args...) / join(task)

run_event_loop([timeout_ms]) / async_run([timeout_ms])
sleep_async(ms) / async_sleep(ms)
task_done(task) / async_done(task)
task_cancel(task) / async_cancel(task)
await_all(tasks) / async_all(tasks)
await_any(tasks) / await_race(tasks) / async_race(tasks)
await_timeout(task, ms) / with_timeout(task, ms)
async_pending()

pthread_spawn(fn[, args]) / pthread_create(...)
pthread_join(handle)
pthread_self() / pthread_yield() / pthread_sleep_ms(ms)

atomic(initial) / atomic_load / atomic_store / atomic_add / atomic_sub
atomic_exchange / atomic_cas / atomic_free

mutex() / mutex_lock / mutex_trylock / mutex_unlock / mutex_free
cond() / cond_wait / cond_signal / cond_broadcast / cond_free
mutex_lock_async(mu) / cond_wait_async(cv, mu)
```

### 10.8 Standard Library Modules (`stdlib/std/`)

Import via `import "std/<name>"`:

| Module | Exports |
| --- | --- |
| `std/fs` | `read`, `write`, `append`, `stat`, `list`, `exists`, `remove`, `rename`, `mkdir`, `rmdir`, plus corresponding `*_file` names |
| `std/os` | `getenv`, `setenv`, `env`, `cwd`, `chdir`, `pid`, `platform`, `run`, `run_args`, `run_full`, `start`, `start_args`, `wait`, `kill`, `sleep`, `fd_read`, `fd_write`, `fd_close`, `proc_run`, `proc_start`, etc. |
| `std/path` | `join`, `dirname`, `basename`, `extname`, `is_absolute`, `normalize`, plus `path_*` aliases |
| `std/time` | `now_ms`, `now_us`, `monotonic_ms`, `sleep_ms` |
| `std/json` | `parse`, `stringify`, `json_parse`, `json_stringify` |
| `std/crypto` | `sha256_hex`, `md5_hex`, `base64_encode`, `base64_decode`, `random_bytes` |
| `std/map` | `new_map`, `set`, `get`, `has`, `remove`, `keys`, `values` |
| `std/url` | `encode`, `decode`, `url_encode`, `url_decode` |
| `std/http` | `get`, `get_timeout`, `post`, `post_timeout`, `http_get`, `http_post` |
| `std/net` | `listen`, `connect`, `accept`, `read`, `write`, `close`, `error`, `watch`, `wait`, `ready` |
| `std/kmp` | `bytes_of`, `build_prefix_bytes`, `search_bytes_from`, `search_bytes`, `count_bytes`, `prefix_function`, `search_from`, `search`, `count`, `kmp_prefix`, `kmp_search`, `kmp_count` |

## 11. CLI Reference

```text
tj [options] file.tj
tj [options] -              # read source from stdin
```

| Option | Meaning |
| --- | --- |
| `--no-jit` | interpreter only |
| `--jit-threshold N` | JIT after N calls/loop backedges (default 64) |
| `--jit-warmup` | precompile all eligible functions before entry (shared/disk cache warmup) |
| `--arg N` | integer argument available via `arg()`/`arg(i)` |
| `--str-arg S` | string argument available via `str_arg()` |
| `--stats` | human-readable runtime/memory report to stderr |
| `--json` | JSON runtime/memory report to stderr |
| `--gc-end` | force full compacting GC at end |
| `--dump-bytecode` | disassemble bytecode to stdout |
| `--dump-jit` | list compiled functions/code sizes on stderr |
| `--dump-ir` | print transient SSA IR during JIT compilation |
| `--check` | run forced static type checking/inference and compile; do not execute |
| `--zygote SOCKET` (alias `--zygote-socket`) | start prewarmed Unix-socket Zygote server; fork per task |
| `--zygote-call SOCKET FN` | submit task call `FN` to Zygote with `--arg`/`--str-arg` |
| `--cache-daemon SOCKET` | start artifact + shared JIT native-code cache daemon (each LRU defaults to 64 MiB) |
| `--cache-socket SOCKET` | fetch validated mmap artifact from daemon and enable shared JIT code cache; fallback to local compile/execution on failure |
| `--cache-stats SOCKET` | query daemon module + JIT metrics as JSON |
| `--cache-max-bytes N` | max cached bytes (daemon artifact/JIT blob each default 64 MiB; Phase 1 source cache default 16 MiB in client mode) |
| `--cache-dir DIR` | daemon persistent cache directory: `.tjma` artifacts + `.tjmb` JIT native blobs (0600 files, atomic rename) |
| `--cache-compile-jobs N` | max concurrent daemon compile child processes (default 1, range 1-16; controls memory budget) |
| `--cache-verify` | client forces full artifact hash recomputation (default trusts same-user daemon; header/dep stat still checked) |
| `--compile-artifact OUT` | precompile source + imports into a `ModuleArtifact` file |
| `--artifact FILE` | directly load and execute a precompiled artifact |
| `--no-module-cache` | disable Phase 1 in-process source/expanded-source/path cache |
| `--help` / `--version` | help/version (`tinyjit 0.1.0`) |

## 12. Runtime Statistics (`--json`)

`--json` prints a JSON object to stderr. Observed top-level keys and fields:

```json
{
  "execution": {
    "jit_enabled": true,
    "jit_available": true,
    "jit_threshold": 4
  },
  "program": {
    "used_bytes": 0, "capacity_bytes": 0,
    "bytecode_bytes": 0, "const_desc_bytes": 0, "const_slots_bytes": 0,
    "string_blob_bytes": 0, "name_blob_bytes": 0, "key_table_bytes": 0,
    "function_meta_bytes": 0, "scalarized_objects": 0
  },
  "jit": {
    "code_bytes": 0, "arena_used_bytes": 0, "mapped_bytes": 0,
    "chunk_meta_bytes": 0, "chunks": 0,
    "funcs_jit": 0, "funcs_total": 0, "calls": 0, "interp_calls": 0,
    "builtin_calls": 0, "feedback_bytes": 0, "feedback_funcs": 0,
    "loop_specs": 0, "deopts": 0, "ir_funcs": 0, "ir_values": 0,
    "fast_funcs": 0, "shared_bytes": 0,
    "cache_hits": 0, "cache_misses": 0, "cache_puts": 0
  },
  "stack": {
    "capacity_bytes": 0, "capacity_slots": 0,
    "peak_bytes": 0, "peak_slots": 0,
    "depth_peak": 0, "jit_depth_peak": 0, "jit_saved_frame_bytes": 0
  },
  "fibers": {
    "live": 0, "native_stack_bytes": 0, "value_stack_bytes": 0
  },
  "heap": {
    "capacity_bytes": 0, "capacity_words": 0,
    "used_bytes": 0, "used_words": 0,
    "peak_capacity_bytes": 0, "peak_used_bytes": 0,
    "live_words": 0, "objects": 0, "allocations": 0,
    "gc_count": 0, "gc_minor_count": 0, "gc_aux_peak_bytes": 0
  },
  "totals": {
    "tracked_allocation_bytes": 0, "vm_struct_bytes": 0
  },
  "module_cache": {
    "enabled": true, "hits": 0, "misses": 0,
    "raw_hits": 0, "raw_misses": 0, "expanded_hits": 0, "path_hits": 0,
    "evictions": 0, "entries": 0, "bytes": 0, "max_bytes": 16777216
  }
}
```

Notes:

- `mapped_bytes` is always a multiple of the executable page size (16 KiB on
  Apple Silicon); cold loops report `mapped_bytes == 0` and `funcs_jit == 0`.
- `tracked_allocation_bytes` is the total tracked VM allocation (program,
  stack, heap capacity, JIT mapped pages, VM struct, fiber stacks).
- `fibers.native_stack_bytes` counts 64 KiB per live fiber C stack;
  `fibers.value_stack_bytes` counts independent value stacks.
- `shared_bytes` and `cache_hits/misses/puts` report Scheme C shared JIT cache
  activity when `--cache-socket` is active.

## 13. Zygote IPC Protocol and Clients

### 13.1 Server Architecture and Rules

`./tj --zygote SOCKET app.tj` (alias `--zygote-socket`):

- Parent compiles and executes top-level `app.tj` once to initialize modules,
  globals, constants and optional JIT/FFI warmup.
- Parent stays single-threaded and quiescent; each accepted connection forks one
  child inheriting VM, packed heap, module objects, constants, JIT code pages and
  loaded FFI libraries via COW.
- Child executes the requested named function, captures `print` output, returns
  result, then exits; mutable state/crashes/leaks do not propagate back.
- Top-level preload MUST NOT leave active pthreads, network/async event loops,
  active fibers or child-process handles after preload. Forks inherit cwd, env,
  uid/gid and filesystem permissions.
- Task functions MUST be already defined in the Program compiled at server start;
  this mode does NOT compile new task source at runtime.
- Raw memory: `raw_alloc`/GC wrapper pages are inherited COW; parent/child raw
  addresses refer only to their own process address space. Never treat raw
  addresses as cross-process shared memory or pass them back to the host. Read-
  only preloaded raw buffers are shared until a write triggers COW; tasks needing
  mutation should allocate their own copy.
- One connection handles one task request; server closes after the response.
  The parent accepts one connection at a time and forks immediately; children
  run concurrently.

### 13.2 `--zygote-call` and `tinyjit-ipc-cli`

```text
tinyjit-ipc-cli SOCKET FUNCTION [--arg N]... [--str-arg S]
tinyjit-ipc-cli --socket SOCKET FUNCTION [options]
TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli FUNCTION [options]
```

- `--socket`/`-s` takes precedence over positional socket; with only `FUNCTION`
  positional, socket is searched from `--socket`, `TINYJIT_SOCKET`, `TJ_SOCKET`.
- Up to 64 `--arg` values, same 29-bit integer range as `tj --zygote-call`; one
  `--str-arg` up to 16 MiB, arbitrary non-NUL bytes.
- Output convention: task captured stdout first, then non-`nil` return value
  (newline terminated). Task errors go to stderr and exit code `1`; local/
  protocol/connection errors exit code `2`.
- `tinyjit-ipc-cli` links only libc/libSystem (~34 KB on macOS arm64), no
  compiler/VM/heap/JIT/FFI/network stack. In measurements it is ~0.68 ms faster
  per shell call than `tj --zygote-call`; a resident host reusing a connection
  is still faster (~0.59 ms).

### 13.3 Wire Protocol v1 (little-endian, tightly packed)

Transport: `AF_UNIX`, `SOCK_STREAM`; socket permission `0600`; one request per
connection; response followed by close. All `u32`/`i32` are little-endian.

Request frame:

| Field | Type | Meaning |
| --- | --- | --- |
| 1 | `u32` | magic = `0x544A5A59` |
| 2 | `u32` | version = `1` |
| 3 | `u32` | `fn_len` (1..1024) |
| 4 | `u8[fn_len]` | target function name (UTF-8) |
| 5 | `u32` | `n_int_args` (0..64) |
| 6 | `i32[n_int_args]` | integer arguments, two's complement |
| 7 | `u32` | `has_str_arg` (`0` or `1`) |
| 8 | `u32` | if `has_str_arg=1`: string byte length (0..16 MiB) |
| 9 | `u8[str_len]` | if `has_str_arg=1`: raw string bytes (may contain NUL) |

Argument mapping: all integer args passed in order; optional string passed as the
last positional argument; integers also populate `arg(0..)` (first 16) and the
string populates `str_arg()`. Target function MUST exist in the server Program.

Response header (7 x `u32` = 28 bytes):

| Field | Type | Meaning |
| --- | --- | --- |
| 1 | `u32` | magic = `0x544A5A59` |
| 2 | `u32` | version = `1` |
| 3 | `u32` | `status`: `0` success, `1` VM/task error, `2` server internal/oversize |
| 4 | `u32` | `has_result`: `0` or `1` |
| 5 | `u32` | `result_len` |
| 6 | `u32` | `stdout_len` |
| 7 | `u32` | `stderr_len` |

Followed by raw bytes: `u8[result_len]` (return value formatted in print style),
`u8[stdout_len]` (captured task `print`), `u8[stderr_len]` (error text; empty on
success). Total payload `result_len + stdout_len + stderr_len <= 64 MiB`.
Clients MUST validate magic/version/length limits before allocating, MUST read
exactly 28-byte header and full payload, and treat premature EOF as protocol error.

Status rules: `0` normal completion; `1` function missing/wrong arity/`throw`/
runtime error with message in `stderr`; `2` server internal error or response too
large. Current implementation has NO built-in `--zygote-timeout`; tasks that may
loop forever must be supervised/killed externally. Closing a client connection
does not kill a running child. No child PID is returned in the response.

Security/isolation: Zygote is process-level isolation (COW memory, independent
heap/stack/exit), NOT a security sandbox. Socket `0600` restricts to same user;
children close inherited fds except the task socket and redirect std fds to
`/dev/null`; task output is captured through the VM stream. For untrusted code,
add OS user isolation, containers or rlimit/seccomp. After preload the parent MUST
be quiescent.

Reference client snippet:

```python
import socket, struct
MAGIC, VERSION = 0x544A5A59, 1

def recv_exact(s, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("connection closed")
        buf += chunk
    return bytes(buf)

def call(socket_path, function_name, int_args=(), str_arg=None):
    fn = function_name.encode()
    req = bytearray(struct.pack("<3I", MAGIC, VERSION, len(fn)))
    req += fn + struct.pack("<I", len(int_args))
    for v in int_args:
        req += struct.pack("<i", v)
    if str_arg is None:
        req += struct.pack("<I", 0)
    else:
        raw = str_arg.encode()
        req += struct.pack("<2I", 1, len(raw)) + raw
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(socket_path)
    s.sendall(req)
    magic, version, status, has_res, rlen, olen, elen = struct.unpack(
        "<7I", recv_exact(s, 28))
    if magic != MAGIC or version != VERSION:
        raise RuntimeError("bad response")
    payload = recv_exact(s, rlen + olen + elen)
    s.close()
    stdout = payload[rlen:rlen + olen]
    result = payload[:rlen] if has_res else None
    stderr = payload[rlen + olen:]
    return status, stdout, result, stderr
```

Agent supervisor pattern (see `examples/agent_supervisor.py`):

```python
from examples.agent_supervisor import TinyJitZygoteSupervisor
with TinyJitZygoteSupervisor("examples/zygote_app.tj") as z:
    out, result = z.call("add_task", int_args=[5])
```

Supervisor should: create a `0700` temp dir + socket path, spawn
`./tj --zygote SOCKET app.tj`, wait for socket and check parent liveness, reuse a
persistent client for tasks, then terminate -> wait -> kill and clean socket dir.
Prefer controlled generic functions (`run_task(spec_json)`, JSON/file/HTTP/FFI
wrappers) in `app.tj` because dynamic task source compilation is unsupported.

## 14. Module Cache Daemon Protocol and Scheme C

### 14.1 CLI and Behavior

- `--cache-daemon SOCKET` starts a foreground single-threaded `poll` daemon with
  persistent connections and an async compile child; SIGINT/SIGTERM exits and
  unlinks the socket. Socket is `chmod 0600`; existing path unlinked only if it is
  a socket.
- Phase 1 (in-process): `src/imports.c` caches raw source, expanded source, path
  resolution keyed/validated by `(canonical_path, dev, ino, size, mtime_ns,
  ctime_ns)`. Disable with `--no-module-cache`; max bytes default 16 MiB in client
  mode (`--cache-max-bytes`).
- Phase 2: `ModuleArtifact` serializes immutable `Program` parts (bytecode,
  constants, names, keys, asm, funcs, FFI metadata, dependency paths). Clients
  mmap via shared fd (`SCM_RIGHTS`) after validation. Artifact headers prestore
  `jit_program_hash`; fast path checks header/ranges/dependency stats; pass
  `--cache-verify` to force full FNV-1a hash recomputation.
- `--cache-dir DIR` persists artifacts as `<key-hash>.tjma` and JIT native blobs
  as `<key-hash>.tjmb`, mode `0600`, temp file + atomic rename; artifact reload
  verifies full hash/version/dependency stats; JIT blob reload validates canonical
  key + blob hash/layout. Stale/invalid files are unlinked. `--jit-warmup`
  precompiles all eligible functions before entry, useful with disk/shared cache.
- `--cache-compile-jobs N` (1-16, default 1) bounds concurrent compile children;
  default 1 minimizes peak memory.
- Cascading invalidation: artifact dependency list includes every transitive
  import; changing any nested dependency invalidates the whole root artifact and
  forces recompile on next GET. Directory listings, `TJ_PATH` search directories
  and FFI shared library binaries are not fingerprinted.
- Security: socket `0600`; request strings MUST be NUL-terminated with no embedded
  NUL; path <= 1 MiB, cwd <= 64 KiB, `tj_path` <= 1 MiB, sum <= 4 MiB; GET path
  MUST be absolute (client normalizes relative against supplied cwd); daemon sets
  5 s socket `SO_RCVTIMEO/SO_SNDTIMEO`; compile timeout 60 s kills compile child
  and returns error. Do not put daemon socket in world-writable directories.

### 14.2 Daemon Protocol v1 (`TJ_CACHE_PROTO_VERSION = 1`)

Request header (24 B) + path + cwd + `tj_path`:

```text
u32 magic = 0x544A4351 ("TJCQ")
u32 version
u32 op                 1 = GET, 2 = STATS, 3 = JIT_GET, 4 = JIT_PUT
u32 path_len
u32 cwd_len
u32 tj_path_len
```

Response header (40 B) + optional payload + optional error string:

```text
u32 magic = 0x544A4352 ("TJCR")
u32 version
u32 status             0 = ok, 1 = error, 2 = miss (JIT_GET),
                       3 = skipped (admission), 4 = wait (busy/singleflight)
u32 flags              artifact version / protocol info
u64 artifact_size
u64 artifact_hash
u32 payload_len        STATS: 128 B; GET/JIT_GET: 0
u32 err_len
[fd via SCM_RIGHTS when GET status=0]
```

`GET` key = `path + "\n" + cwd + "\n" + tj_path`. On miss/invalidation daemon
checks `--cache-dir`, then forks a compile child (`tj_compile_ex_deps()` +
serialization, Phase 1 source cache disabled, allocator pressure relief), waits
asynchronously in `poll` without blocking `STATS`/JIT requests, inserts into LRU
if `size <= max_bytes` (evicting oldest, counting `evictions`), and replies with
shared fd (`SCM_RIGHTS`) to all waiters. Same-key waiters coalesce (singleflight);
different key beyond `--cache-compile-jobs` gets `status=4 (WAIT)` and client
retries every 1 ms (default max 5000). On success with `--cache-dir`, child
atomically writes artifact before replying.

`JIT_GET`: `path` field is the canonical cache key (ASCII, max 255 bytes); hit
returns `status=0` + blob size/hash + shared fd; miss returns `status=2` (not an
error). Concurrent misses use singleflight with fixed 256-slot pending table
(~4 KiB, 1 s expiry for crashed/rejected clients): first client compiles, others
receive `WAIT` and retry every 1 ms, then hit after `JIT_PUT`.

`JIT_PUT`: after the 24 B request header + path string, send:

```text
u32 blob_len (little-endian)
u8 blob[blob_len]   # full TjJitCodeBlob + code + relocations
```

Blob max 16 MiB. Daemon validates blob self-consistency, hash, section/
relocation bounds and reconstructs the canonical key from header to compare with
request path (prevents valid blob written under wrong key). Accepted blobs go to
an anonymous shared fd and LRU. Scheme C cache key is `(arch,
compiler_version, ABI signature, program/bytecode hash, feedback signature, fid,
osr_bc)`; cold/numeric stubs are packed as a special `STPK` blob. Shared
executable mapping uses `mmap(PROT_READ, MAP_SHARED)` +
`mprotect(PROT_READ|PROT_EXEC)`; if forbidden, clients fall back to read-only
blob copy execution. With `--cache-dir`, JIT blobs also persist as `.tjmb` and
reload across daemon restarts. JIT blobs are architecture/compiler/ABI-specific.

`STATS` response payload is 128 bytes = sixteen little-endian `u64`:

```text
version, hits, misses, compiles, invalidations,
evictions, bytes, entries, max_bytes,
jit_hits, jit_misses, jit_puts, jit_evictions,
jit_bytes, jit_entries, jit_max_bytes
```

`--cache-stats` prints this as JSON:

```json
{"version":1,"hits":1,"misses":1,"compiles":1,"invalidations":0,
 "evictions":0,"bytes":1496,"entries":1,"max_bytes":67108864,
 "jit_hits":5,"jit_misses":5,"jit_puts":5,"jit_evictions":0,
 "jit_bytes":10808,"jit_entries":5,"jit_max_bytes":67108864}
```

Metric semantics: `hits` = GET hits; `misses` = GET misses including invalidated
entries; `compiles` = successful artifact generations; `invalidations` = entries
deleted after dependency stat changes; `evictions` = artifact LRU evictions;
`jit_hits`/`jit_misses` = `JIT_GET` hits/misses (WAIT retries not counted as
misses); `jit_puts` = accepted `JIT_PUT`s; `jit_evictions` = JIT LRU evictions.

Limitations: `--artifact` does not stat original dependency source files (use
daemon/`--cache-socket` for source validation); Phase 1 fingerprint checks stat,
not content hash (Phase 2 blob hash provides integrity); JIT blobs persist only
when `--cache-dir` is configured; artifact version/layout changes require incrementing
`TJ_ARTIFACT_VERSION`.

## 15. Memory Model and JIT Summary

### 15.1 Value, Stack, Bytecode and Heap

- Every `TjValue` is 32-bit: tags `0` int29, `1` special, `2` heap cell offset,
  `3` inline typed small int (`i8/i16/u8/u16`).
- Value stack: `uint32_t` slots (4 B), initial 32 slots (128 B), grows ~4/3;
  each function reserves `nregs` slots for args/locals/temps. No per-frame heap
  objects. Call depth is an integer counter.
- Base JIT native frame: 32 B (`x19-x21`, `x30`), plus on-demand `x22..x28`
  (8 B each), raw-fusion scratch (24 B), or f64 loop shadow slots.
- Bytecode is register-based (`u8` registers, `u16` const/key/fid ids); common
  instructions 4 B, `MOV/NEG/NOT/JMP` 3 B, `RETNIL` 1 B. Constant pool is
  globally deduplicated; runtime materializes a 4 B/constant slot array.
- Heap is contiguous `uint32_t` cells; one 32-bit header per object:
  bit 31 mark; bits 30..27 kind (0 free, 1 string, 2 array, 3 object, 4 i32,
  5 u32, 6 i64, 7 u64, 8 f32, 9 f64, 10 map, 11 closure, 12 regex, 13 fiber,
  14 typed array); bits 26..0 count/metadata. Heap cap ~512 MiB (`2^27 - 1`
  cells).
- Layouts: string `[kind,len][bytes]`; array `[kind,count][v...]`; object
  `[kind,count][packed u16 keys][aligned u32 values]` (same cell count as
  4 + 6*count bytes); wide numbers 2 cells (8 B) or 3 cells (12 B); typed array
  `[kind=14,count][num_kind][raw bytes]`; raw wrapper fixed 4 cells (16 B:
  header, raw marker + elem_kind, addr lo32/hi32); free block `[kind=0,words]`.
- Allocation: free-list first, then bump tail; full heap runs non-moving
  mark-sweep (mark bits in headers, mark from const slots + active value stack,
  linear sweep coalescing dead blocks into external free list, live objects never
  move). Fall back to in-place sliding compaction with forwarding table only
  under fragmentation. GC aux buffers (free list, mark worklist, forwarding
  table) are reused and reported as `gc_aux_peak_bytes`.
- Large buffers (>=256 KiB) use anonymous `mmap`; resize/shrink immediately
  `munmap`s old pages. Small heaps use `malloc`.
- `preview_1` adds copying young-gen GC: default 32 KiB nursery, in-place compact
  without semispace, one checkpoint per 64 cells instead of full forwarding
  table; adaptively switches to classic bump + full sweep when old space is far
  larger than nursery.

### 15.2 JIT Capabilities and Constraints

- Native entry `TjValue fn(VM *vm, TjValue *regs)`: `x19=vm`, `x20=regs`,
  `x21=regs - vm->stack` byte offset.
- Default `int` arithmetic/comparison/branch emits ARM64 directly; all integer/
  float width types use lazily generated cross-function shared numeric fast-path
  stubs, falling back to runtime helpers on mismatch/promotion.
- Compact 1-2 field fixed-shape objects pack key ids into the header and values
  immediately after (8 B / 12 B); 2-field objects allocate inline as 3 cells;
  GETPROP/SETPROP handle compact and legacy 1-4-field layouts; mismatch falls back.
- Direct self-recursive `BL` fast path; statically known non-closure/default/
  variadic target already compiled uses 4 B VM callee frame + `BLR`; otherwise
  `tj_rt_call`. Identity/constant leaf calls inline without a frame.
- Raw self-recursive functions eligible for native fast recursive entry use
  register args `w0..w3`, decoded `x22/w23/w24`, native slot array at `x20`
  (`16 + align16(nregs*4)` B frame), no per-level VM frame;
  guard/bounds/type failures call `tj_rt_fast_deopt` to materialize VM frame and
  continue interpreting.
- `raw_ptr<int>`/`raw_slice<int>` fast recursive functions with provably
  int/bool non-wrapper values use unboxed native int32 slots with direct ARM64
  arithmetic/range checks/raw loads/stores and block-local `x9..x18` slot caches;
  `tj_rt_fast_deopt_unboxed` reconstructs int/bool/wrapper slots on deopt.
- Ordinary array, `u8_array`/`byte_array`, `raw_ptr`/`raw_slice` `GETIDX`/`SETIDX`
  have inline fast paths; raw supports `int/i8/i16/u8/u16/i32/u32/f32` inline
  (2-cell inline allocation for `i32/u32/f32`); `i64/u64/f64`, negative/wide
  indices and errors use cold helpers; guarded loop specialization hoists base/len
  (up to 4 raw/typed roots); `(p + off)[idx]` fuses; `len()` inlines header count
  for common heap containers and `raw_slice`.
- Module globals, closures and dynamic calls (`GETGLOBAL/SETGLOBAL`,
  `CLOSURE/GETCAP/SETCAP`, `CALLV/CALLVA`) use JIT helpers; `try/throw` fall back
  to interpreter. Helper calls reload `x20` from `vm->stack + x21` because helpers
  can grow the stack or trigger GC.
- OSR stub reuses a 32 B prologue, jumps to loop header. Cold paths live after
  epilogue/OSR and share cross-function trampolines via `vm->cold_stubs[]`.
- Persistent type feedback (1 B/bytecode-site after warmup) drives guarded loop
  specialization/deopt (`tj_rt_deopt` resumes interpreter on current VM frame).
- Each JIT function builds transient SSA IR (CFG, dominators, dominance frontier,
  phi, renaming) then block-local linear-scan register allocation: caller-saved
  `w9..w15`, callee-saved `x25..x28` for intervals crossing `OP_CALL` with >=8
  uses; spills reuse 4 B VM slots; IR freed after installation.
- AST escape analysis + scalar replacement eliminates non-escaping local object
  allocations.
- Shared executable pages: code is position-independent (helpers loaded via
  `VM.rt_helpers[]` indirect table, no absolute literal pool), packed first-fit
  into 16 KiB pages, W^X via `MAP_JIT` + `pthread_jit_write_protect_np` or
  `mprotect`; `--no-jit` disables all code pages. Code pages are not reclaimed
  during VM lifetime; cold functions initially cost 0 B.

## 16. Known Limitations and Unsupported Syntax

Agents MUST NOT emit the following as if supported:

- `const`, `var`, implicit variable declaration;
- compound assignment/increment: `+=`, `-=`, `*=`, `++`, `--`;
- ternary `cond ? a : b`;
- `switch`/`case`, `do ... while`, `until`;
- `try ... finally`, catchable ordinary runtime errors (only explicit `throw` is
  catchable);
- class inheritance `extends`, `super`, `static` members, visibility modifiers,
  interfaces/traits;
- template strings, single-quoted strings, multiline strings, string
  interpolation;
- hexadecimal/binary/octal integer literals, digit separators;
- language-level bitwise operators `& | ^ << >> ~` (use `asm` instead);
- user-defined operator overloading, macros, generic function type parameters;
- runtime dynamic `eval` / dynamic `import(variable)` compilation;
- sharing ordinary heap objects across pthreads (use deep-copied parameters or
  atomic/mutex/cond handles).

Other limits:

- Native JIT only ARM64 (macOS Apple Silicon verified; Linux arm64 `mprotect`
  fallback); other architectures use interpreter.
- Main VM is single-threaded; pthread workers own isolated VMs/heaps/GCs.
- Default `int` is 29-bit; use `i32/i64/u32/u64` or floats for larger ranges.
- Per-function active register limit: 255; jump offsets: 16-bit; ordinary object
  literal field limit: ~127 (register-window bound).
- Arrays fixed-length; `append` returns a new array. Static object fields fixed;
  dynamic key add/delete requires `map(...)` or computed-property literal
  (HJ_MAP, compact linear backing array, no hash table). Typed arrays fixed-
  length single allocation, numeric types only.
- Raw memory: non-GC, manual `raw_free_memory`, no bounds check on `raw_ptr`,
  declared-only length on `raw_slice_of`/`raw_slice_from_address`, no GC object
  addresses, no double free/dangling aliases, no cross-thread/process sharing of
  bare addresses. `append`/`seq_slice`/`array_concat`/`json_stringify` reject raw.
- Cooperative fibers: fixed 64 KiB native C stack each, completed stacks return
  to a bounded per-VM reuse pool (up to 4), no stack growth/guard pages; no
  preemption (CPU-bound fiber blocks others; explicit
  `yield`/`await`/`resume`/timer/fd wait needed); many suspended async tasks cost
  64 KiB native stack each. Coroutine/async/spawn/thread-with-yield stay
  single-threaded; parallel loops use the worker pool only for safe bodies.
- `await_all`/`await_any` do not auto-cancel siblings; `await_timeout`/
  `task_cancel` cascade-cancel target chain and child tasks. Cancelling a wait on
  a pthread does not kill the worker; cancelling `cond_wait` releases and does not
  reacquire the mutex. Async `mutex_lock`/`cond_wait`/pthread/child waits rely on
  external wakeup and are not detected as `async deadlock`. No standalone
  `setTimeout` callback or external fd event-loop registration API.
- `async fn` returning another task does not auto-flatten; use `return await ...`.
- Awaiting a yielding coroutine auto-resumes and ignores intermediate yield values.
- DNS, filesystem APIs, `fork`/`exec`, pthread/VM creation/deep copy and explicit
  sync-context blocking calls still block the calling thread.
- `import`/literal `import("...")` expand at compile time; non-literal dynamic
  paths compile-error. Zygote tasks cannot dynamically compile new source.
- Inline `asm`: only straight-line ALU subset on `x0..x17`; no memory/branch/call;
  native execution only on ARM64.
- C FFI: ARM64 ABI thunks only; max 8 params; struct params by pointer; no C
  struct by-value return; libraries lazy-loaded with `dlopen`/`dlsym`.
- `parallel for`/`parallel foreach` run in parallel for safe bodies and fall back
  to deterministic sequential order otherwise.
- JIT prioritizes memory compactness: values remain in 4 B VM slots, SSA/register
  allocation is transient, code pages not reclaimed during VM lifetime.
- Zygote: POSIX Unix sockets only (not Windows); no built-in task timeout/cancel;
  no task PID in response; closing client does not kill running child; parent
  must be quiescent before preload; no runtime task compilation.
- Cache daemon: Phase 1 stat-based (not content hash); dependency tracking covers
  resolved source files, not directory listings, `TJ_PATH` search dirs or FFI
  shared libraries; `--cache-dir` persists artifacts only (not JIT code);
  artifact/JIT blobs are not cross-architecture/endianness compatible.

## 17. Agent Recipes and Verification Checklist

### 17.1 Minimal Program

```text
fn fib(n: int) -> int {
  if (n < 2) { return n; }
  return fib(n - 1) + fib(n - 2);
}
print(fib(20));
```

### 17.2 Typed Arrays and Raw Memory

```text
let flags: byte_array = byte_array(1024, 0);
flags[3] = 1;
let buf: raw_slice<i32> = raw_alloc<i32>(16);
buf[0] = 42i32;
print(len(flags), flags[3], len(buf), buf[0]);
raw_free_memory(buf);
```

### 17.3 Async Parallel Tasks Modifying a Shared Counter

```text
let counter = atomic(0);
async fn worker(id: int, n: int, c) -> int {
  let i = 0;
  while (i < n) { atomic_add(c, 1); i = i + 1; }
  return id;
}
let tasks = [];
let k = 0;
while (k < 8) { tasks = append(tasks, worker(k, 1000, counter)); k = k + 1; }
let ids = await_all(tasks);
print(ids, atomic_load(counter));   // 8 results, counter == 8000
```

(Inside one VM/event loop, `atomic_*` works on shared atomic handles; for true
multi-core parallel work use `pthread` workers with isolated VMs and atomic
handles passed as arguments.)

### 17.4 Real pthread Parallel Counter

```text
let counter = atomic(0);
pthread fn worker(n: int, c) -> int {
  let i = 0;
  while (i < n) { atomic_add(c, 1); i = i + 1; }
  return n;
}
let h1 = worker(500000, counter);
let h2 = pthread worker(500000, counter);
print(join(h1), join(h2), atomic_load(counter));
```

### 17.5 Zygote Preload App and Call

```text
// app.tj
module Counter {
  let value = 0;
  fn add(n) { value = value + n; return value; }
}
fn add_task(n) { return Counter.add(n); }
fn greet_task(name) { print("hello", name); return len(name); }
```

```sh
./tj --jit-threshold 4 --zygote /tmp/tinyjit.sock app.tj &
./tinyjit-ipc-cli /tmp/tinyjit.sock add_task --arg 5
./tinyjit-ipc-cli /tmp/tinyjit.sock greet_task --str-arg agent
```

### 17.6 Module Cache Daemon + Shared JIT

```sh
./tj --cache-daemon /tmp/tinyjit-cache.sock --cache-dir /tmp/tj-artifacts &
./tj --cache-socket /tmp/tinyjit-cache.sock --json app.tj 2>stats.json
./tj --cache-stats /tmp/tinyjit-cache.sock
```

### 17.7 Verification Checklist for Agents

1. Source compiles with `./tj --check program.tj`.
2. Interpreter and JIT produce identical byte-for-byte stdout:
   `./tj --no-jit program.tj` vs `./tj --jit-threshold 4 program.tj`.
3. `--json` statistics have `execution.jit_enabled` as intended; hot loops show
   `jit.funcs_jit > 0`, `jit.calls > 0`, `jit.code_bytes > 0`; cold loops have
   `jit.mapped_bytes == 0`.
4. `heap.peak_used_bytes` / `gc_aux_peak_bytes` / `stack.peak_bytes` are within
   expected bounds; `mapped_bytes % 16384 == 0` on Apple Silicon.
5. Any explicit `throw` is caught where expected; runtime errors exit non-zero.
6. For Zygote: parent preload leaves no background threads/fibers/children; target
   function exists in preloaded Program; response magic/version/status/payload
   lengths verified; task error status/stderr handled.
7. For cache daemon: socket `0600`; `--cache-stats` hits/misses/evictions/bytes
   consistent; modify nested dependency to test invalidation.
8. For raw memory: single free per allocation, no aliases used afterward, never
   store GC object addresses in raw pointers.
9. For pthreads: shared state only through atomic/mutex/cond handles; worker
   values passed by argument; errors handled at join.

## 18. Documentation Map

- [README.md](../README.md) — English project overview and memory/JIT summary.
- [docs/AGENT_SPEC.md](AGENT_SPEC.md) — this complete English specification.
- [docs/LANGUAGE.md](LANGUAGE.md) — detailed English tutorial and grammar
  reference.
- [docs/LANGUAGE_CN.md](LANGUAGE_CN.md) — Chinese reference version.
- [docs/DESIGN.md](DESIGN.md) — VM/heap/GC/JIT design internals.
- [docs/PREVIEW_1.md](PREVIEW_1.md) — preview_1 optimization details.
- [docs/CONCURRENCY.md](CONCURRENCY.md) — concurrency model and limits.
- [docs/MODULE_CACHE.md](MODULE_CACHE.md) — Phase 1/2 + Scheme C cache details.
- [docs/ZYGOTE_IPC.md](ZYGOTE_IPC.md) — Zygote IPC guide and protocol details.
