# TinyJIT Language Tutorial and Syntax Specification

> Applies to: `tinyjit/preview_1` current implementation.
>
> This document has three parts:
> 1. **Tutorial**: writing TinyJIT programs from scratch.
> 2. **Language specification**: lexical rules, EBNF grammar, type rules,
>    runtime semantics, concurrency/FFI boundaries and standard library reference.
> 3. **Reference**: builtins, stdlib modules, CLI options and limitations.

For the agent-oriented all-in-one runtime/protocol specification, also see
[docs/AGENT_SPEC.md](AGENT_SPEC.md).

## Contents

- [Part 1: Tutorial](#part-1-tutorial)
  - [1. First Program](#1-first-program)
  - [2. Variables, Scope, Assignment](#2-variables-scope-and-assignment)
  - [3. Values and Numeric Types](#3-values-and-numeric-types)
  - [4. Operators and Expressions](#4-operators-and-expressions)
  - [5. Control Flow](#5-control-flow)
  - [6. Functions, Lambdas and Closures](#6-functions-lambdas-and-closures)
  - [7. Arrays, Objects, Map, Strings and Destructuring](#7-arrays-objects-map-strings-and-destructuring)
  - [8. Typed Arrays and Struct Arrays](#8-typed-arrays-and-struct-arrays)
  - [9. type, struct and class](#9-type-struct-and-class)
  - [10. Exception Handling](#10-exception-handling)
  - [11. Modules, Namespaces and import](#11-modules-namespaces-and-import)
  - [12. Regular Expressions](#12-regular-expressions)
  - [13. Coroutines, async/await, Threads and Parallel Syntax](#13-coroutines-asyncawait-threads-and-parallel-syntax)
  - [14. C FFI and Inline ARM64 Assembly](#14-c-ffi-and-inline-arm64-assembly)
- [Part 2: Complete Syntax Specification](#part-2-complete-syntax-specification)
  - [15. Lexical Rules](#15-lexical-rules)
  - [16. EBNF Grammar](#16-ebnf-grammar)
  - [17. Value and Type Semantics](#17-value-and-type-semantics)
  - [18. Expression and Statement Semantics](#18-expression-and-statement-semantics)
  - [19. Module, Type, Exception and Runtime Semantics](#19-module-type-exception-and-runtime-semantics)
  - [20. Concurrency and FFI Semantics](#20-concurrency-and-ffi-semantics)
- [Part 3: Reference Manual](#part-3-reference-manual)
  - [21. Builtin Function Reference](#21-builtin-function-reference)
  - [22. Standard Library Modules](#22-standard-library-modules)
  - [23. CLI Options](#23-cli-options)
  - [24. Current Limitations and Missing Common Syntax](#24-current-limitations-and-missing-common-syntax)

# Part 1: Tutorial

## 1. First Program

Source files use `.tj`. Top-level statements automatically form the program
entry.

```text
print("hello, TinyJIT");
```

Run:

```sh
./tj hello.tj
./tj -                  # read source from stdin
./tj --arg 1000 app.tj  # pass integer argument, read with arg()
```

A slightly fuller example:

```text
fn fib(n) {
  if (n < 2) {
    return n;
  }
  return fib(n - 1) + fib(n - 2);
}

let nums = [1, 2, 3];
let p = {x: nums[2], label: "tiny"};
p.x = p.x + 10;

let i = 0;
let total = 0;
while (i < 10) {
  total = total + i;
  i = i + 1;
}

print(fib(12), p, total);
```

Notes:

- Top-level `fn` names are globally visible, supporting forward calls and
  mutual recursion;
- Inside function bodies you cannot declare named functions with
  `fn name(...) { ... }`; use `fn(...) { ... }` to create anonymous function
  values;
- Every `let`, expression, `return`, `throw`, `break`, `continue`, `yield`
  statement ends with `;`;
- `if`, `while`, `for`, `foreach`, blocks, function declarations, `class`/`struct`,
  `module` do not need a semicolon after their block.

## 2. Variables, Scope and Assignment

Variables are declared with `let`. There is no `const`, `var` or implicit
variable declaration.

```text
let a = 1;
let b: f64 = 2.5;   // optional type annotation
let c;              // uninitialized is nil
{
  let a = 99;       // block scope, shadowing outer name allowed
  print(a);
}
print(a);           // 1
```

Assignment uses a single `=`:

```text
let x = 0;
x = x + 1;
let arr = [10, 20];
arr[1] = 99;
let obj = {v: 1};
obj.v = 42;
```

Notes:

- No `+=`, `-=`, `++`, `--` or other compound assignment/increment operators;
- Redeclaring the same name in one scope is a compile error;
- Local variables, loop variables and `catch` variables have block scope;
- Closure capture follows snapshot capture-slot semantics (see Section 6.3).

## 3. Values and Numeric Types

### 3.1 Basic Values

| Type | Example | Notes |
| --- | --- | --- |
| `nil` | `nil` | null value; one of only two falsy values, along with `false` |
| `bool` | `true`, `false` | boolean |
| `int` | `42`, `-7` | default 29-bit signed integer, range `-268435456 .. 268435455` |
| `i8`/`i16`/`i32`/`i64` | `127i8`, `9000000000i64` | fixed-width signed integers |
| `u8`/`u16`/`u32`/`u64` | `255u8`, `10u64` | fixed-width unsigned integers |
| `f32`/`f64` | `3.14f32`, `3.14` | IEEE-754 single/double; unsuffixed float is `f64` |
| `string` | `"abc"` | immutable byte string, may contain `\0` |
| `array` | `[1, "x", true]` | fixed-length mixed-value array |
| `object` | `{x: 1, y: 2}` | compact field object; keys fixed at compile time |
| `map` | `map("a", 1)` | dynamic key/value dictionary; arbitrary keys can be added/removed |
| `function` | `fn(x) { return x; }` | first-class function/closure |
| `typed array` | `byte_array(16)` | single contiguous raw numeric array |
| `raw_ptr<T>` | `raw_null<i32>()` | bare address handle with no length; element type `T` must be a concrete numeric type |
| `raw_slice<T>` | `raw_alloc<i32>(8)` | `(addr, len)` raw memory view; underlying memory is not GC-managed |
| `regex` | `/^a+b$/i` | regex value |
| `coroutine` | `gen(3)` | coroutine/task handle |

`typeof(x)` returns a type-name string. Typical results include:

```text
typeof(1)             // "int"
typeof(1i32)          // "i32"
typeof(3.0)           // "f64"
typeof("x")           // "string"
typeof([])            // "array"
typeof({a: 1})        // "object"
typeof(byte_array(1)) // "u8_array"
typeof(f64_array(1))  // "f64_array"
typeof(raw_alloc<i32>(1)) // "raw_slice"
typeof(raw_null<i32>())   // "raw_ptr"
typeof(/a/)           // "regex"
typeof(fn() {})       // "function"
```

User `class`/`struct` instances are `object`; `map` `typeof` is also `"object"`,
but annotations can use `map`.

### 3.2 Numeric Literals

Integers:

```text
42
-7
127i8
-32768i16
2147483647i32
9223372036854775807i64
255u8
65535u16
4294967295u32
18446744073709551615u64
```

Floating point:

```text
3.14
1e3
3.14f32
3f64
```

Only decimal digits; no `0x` hex, `0b` binary, `0o` octal or `_` separators.
Negative sign is a unary operator, not part of the literal.

### 3.3 Type Conversion

```text
int(x)
i8(x) i16(x) i32(x) i64(x)
u8(x) u16(x) u32(x) u64(x)
f32(x) f64(x)
```

Rules:

- Float-to-int truncates toward zero;
- Out-of-range, NaN or infinity to integer is a runtime error;
- Integer overflow, unsigned underflow, integer divide/modulo by zero are runtime
  errors;
- Float divide by zero follows IEEE-754 (`inf`/`nan`);
- Mixed numeric arithmetic promotes: same signedness -> wider type; signed/
  unsigned mix -> signed type able to hold both; mixing `u64` with signed needs
  explicit conversion.

## 4. Operators and Expressions

### 4.1 Operators

```text
+  -  *  /  %          arithmetic
== != <  <= >  >=     comparison
&& || !               logical operators
-                      unary negation
```

No language-level bitwise operators, ternary `?:` or `**`; use `asm(...)` for
bit operations.

### 4.2 Precedence (low to high)

| Precedence | Operators | Associativity |
| ---: | --- | --- |
| 1 | `=` | right-associative; lvalue only `ident` / `index` / `prop` |
| 2 | `||` | left, short-circuit, result `bool` |
| 3 | `&&` | left, short-circuit, result `bool` |
| 4 | `==` `!=` | left |
| 5 | `<` `<=` `>` `>=` | left |
| 6 | `+` `-` | left |
| 7 | `*` `/` `%` | left |
| 8 | unary `-` `!` `await` `yield` `spawn` | right |
| 9 | call `f(...)`, index `a[i]`, property `a.b` | left |

### 4.3 Truthiness and Logic

Only `nil` and `false` are falsy; everything else is truthy, including `0`, `""`,
`[]`, `{}`.

```text
print(!nil, !false, !true, !0); // true true false false
print(false && (1 / 0 == 0));   // false, RHS not evaluated
print(true || (1 / 0 == 0));    // true, RHS not evaluated
```

`&&`/`||` normalize result to `bool`, not the original operand.

### 4.4 Comparison and String Concatenation

```text
print(1 == 1, "a" == "a", "ab" + "cd");
```

- `+` adds two numbers or concatenates two strings; other types error;
- Numeric comparison is exact across numeric types;
- Strings compare by content;
- Arrays, objects, Maps and other reference types compare by identity;
- Floating `NaN` is not equal to itself.

## 5. Control Flow

### 5.1 if / else

```text
if (x > 0) {
  print("positive");
} else if (x < 0) {
  print("negative");
} else {
  print("zero");
}
```

### 5.2 while, break, continue

```text
let i = 0;
let total = 0;
while (i < 10) {
  i = i + 1;
  if (i % 2 == 0) { continue; }
  if (i == 9) { break; }
  total = total + i;
}
print(total);
```

### 5.3 for

Classic three-part form:

```text
let out = [];
for (let i = 0; i < 5; i = i + 1) {
  out = append(out, i * i);
}
print(out);
```

The initialization part may be omitted or use an expression:

```text
for (;;) {
  break;
}
```

### 5.4 foreach and for-in

All of the following forms are iterable loops:

```text
foreach (let x in [10, 20, 30]) {
  print(x);
}

foreach (x in "abc") {
  print(x);              // each time yields a one-byte string
}

foreach let x in [1, 2] {
  print(x);
}

for (let x in [1, 2, 3]) {
  print(x);
}

for x in [1, 2, 3] {
  print(x);
}
```

`foreach` can traverse:

- ordinary arrays;
- typed arrays;
- strings (iterated by byte, yielding one-byte strings);
- Maps (iterating keys in internal key/value order).

`seq_get(seq, i)` retrieves by index from arrays/typed arrays/strings/Maps.

### 5.5 parallel Loop Syntax

```text
let sum = 0;
parallel for (let i = 0; i < 6; i = i + 1) {
  if (i == 4) { break; }
  sum = sum + i;
}
parallel foreach (let x in [1, 2, 3]) {
  if (x == 2) { continue; }
  print(x);
}
```

`parallel` may only precede `for`/`foreach`. Parallel-safe bodies (no
break/continue/print/outer ordinary mutation; atomic handles and raw memory are
shared) are outlined into closures and dispatched as isolated worker-VM jobs on
the pthread worker pool, then joined. Other bodies execute deterministically in
order. Ordinary shared heap variables are never shared across workers.

## 6. Functions, Lambdas and Closures

### 6.1 Top-Level Functions and Recursion

```text
fn add(a, b) { return a + b; }

fn fact(n: int): int {
  if (n <= 1) { return 1; }
  return n * fact(n - 1);
}
```

Return type may be written `: T` or `-> T`; equivalent.

### 6.2 First-Class Functions and Lambdas

```text
let double = fn(x) { return x * 2; };
let apply = fn(f, x) { return f(x); };

print(double(4), apply(double, 5), apply(sqrt, 16));
```

Named functions can also be passed as values:

```text
fn add(a, b) { return a + b; }
let f = add;
print(f(2, 3));
```

### 6.3 Closures

```text
fn make_adder(n) {
  return fn(x = 1) { return x + n; };
}
fn make_counter() {
  let c = 0;
  return fn(step = 1) {
    c = c + step;
    return c;
  };
}
let add5 = make_adder(5);
let counter = make_counter();
print(add5(10));
print(counter(), counter(4), counter());
```

Closure semantics:

- Function values store capture slots in a compact closure object;
- Closure captures a value snapshot at creation time;
- Writes to captured variables update only that closure's own capture slot;
- No shared mutable upvalue across multiple closures is created.

### 6.4 Default Parameters, Variadics and Parameter Destructuring

```text
fn sum(a = 1, b = 2, ...rest) {
  let total = a + b;
  foreach (v in rest) { total = total + v; }
  return total;
}
fn combine(a, [b, c] = [5, 6], ...more) {
  return a + b + c + len(more);
}
print(sum(), sum(5), sum(1, 2, 3, 4));
print(combine(1), combine(1, [2, 3], 4, 5));
```

Rules:

- Default expressions evaluate only when caller **omits** the argument; explicit
  `nil` is not omission;
- `...rest` must be the last parameter and has no default;
- Defaults are evaluated lazily;
- Params may be annotated: `fn f(x: f64 = 1.0): f64 { ... }`;
- Param destructuring uses `[a, b]` or `{x, y}` patterns.

### 6.5 Call Spread

```text
fn add3(a, b, c) { return a + b + c; }
let args = [10, 20, 30];
print(add3(...args));
```

Call arguments support `...expr` spread; spread builds a compact argument array
and goes through the dynamic call path.

## 7. Arrays, Objects, Map, Strings and Destructuring

### 7.1 Arrays

```text
let a = [1, 2, 3];
let b = a;             // reference alias
b[1] = 20;
print(a[1]);           // 20
let c = append(a, 4);  // returns new array, a unchanged
print(len(a), len(c));
```

Ordinary arrays are fixed-length; `append` returns a new array. Indices must be
integer types; out of range is a runtime error.

### 7.2 Object Literals

```text
let x = 5;
let y = 6;
let o = {x, y, "static": true};
print(o.x, o.y, o["static"]);
```

Static object literals support:

- `key: value`;
- identifier shorthand `{x, y}`;
- string keys `{"static": true}`;
- keywords as property names;
- spread `...expr`;
- computed properties `[expr]: value` (triggers dynamic Map representation).

If a program dynamically accesses/adds string keys on an object or its literal
has computed properties, the compiler uses dynamic `HJ_MAP`, supporting arbitrary
new fields:

```text
let k = "answer";
let o = {[k]: 42, name: "demo"};
o["extra"] = 7;
print(o[k], o.name, o["extra"], len(o));
```

### 7.3 Map Dictionary

```text
let m = map("a", 1, "b", 2);
map_set(m, "c", 3);
print(map_get(m, "a"), map_has(m, "b"), map_keys(m), map_values(m));
map_delete(m, "a");
print(len(m));
```

Map supports:

- `map(k1, v1, k2, v2, ...)` construction;
- `map_set/get/has/delete/keys/values`;
- `len`;
- string keys compare by content, numeric keys by numeric value;
- mixed object/Map spread `{...obj, ...map, c: 3}`.

### 7.4 Destructuring and Spread

```text
let [a, b = 20, ...rest] = [1, 2, 3, 4];
let {x, y: renamed = 9, ...other} = {x: 5, w: 7};
let [[p, q], {name, tags: [t0, ...ts]}] =
    [[1, 2], {name: "n", tags: ["a", "b", "c"]}];

let base = {a: 1, b: 2};
let merged = {...base, b: 3, c: 4};
let arr2 = [0, ...[1, 2], 3];
```

Destructuring supports:

- array patterns `[a, b = default, ...rest]`;
- object patterns `{x, y: alias = default, ...rest}`;
- nested patterns;
- function parameter patterns (`fn f([a, b], {x}) { ... }`);
- `...spread` in objects/arrays/call arguments.

Object rest/spread still yields compact objects or Maps, no generic hash table.

### 7.5 Strings

Strings are immutable, byte-length, may contain NUL:

```text
let s = "a\nb";
print(len(s), char_code(s, 0), str_slice(s, 0, 1));
print(str_find("abcabc", "bc", 0));
print(str_count("aaaa", "aa"));
print(str_replace("a-b-c", "-", ":"));
```

Common operations: `len`, `char_code`, `str_slice`, `str_find`, `str_count`,
`str_replace`, `str()`, `+` concat, `foreach`, `seq_get` by byte.

## 8. Typed Arrays and Struct Arrays

### 8.1 Typed Array Constructors

Typed arrays store elements contiguously at raw width in one compact heap object,
no per-element allocation.

| Constructor | Element type | Bytes/element |
| --- | --- | ---: |
| `int_array(n[, fill])` | `int` (29-bit) | 4 B |
| `i8_array`/`i16_array`/`i32_array`/`i64_array` | signed integer | 1/2/4/8 B |
| `u8_array`/`u16_array`/`u32_array`/`u64_array` | unsigned integer | 1/2/4/8 B |
| `f32_array`/`f64_array` | IEEE-754 float | 4/8 B |
| `byte_array(n[, fill])` | `u8` | 1 B |

Aliases:

```text
byte_array      == u8_array
uint_array      == u32_array
float_array     == f64_array
double_array    == f64_array
int8_array      == i8_array
uint8_array     == u8_array
int16_array     == i16_array
uint16_array    == u16_array
int32_array     == i32_array
uint32_array    == u32_array
int64_array     == i64_array
uint64_array    == u64_array
float32_array   == f32_array
float64_array   == f64_array
```

Examples:

```text
let flags = byte_array(1024);
flags[7] = 1;
let a = i32_array([1, -2, 300000000]);
let b = u8_array(4, 255);
let c = f64_array(2, 1.25);
let d = i64_array(u32_array([1, 2, 3]));
print(flags[7], len(a), a[2], c[0]);
```

Constructor forms:

- `X_array(n)`: length `n`, zero-filled;
- `X_array(n, fill)`: length `n`, check/convert `fill`;
- argument is array/typed array/string: copy and convert elements.

Read/write rules:

- Reads return the declared numeric type at width;
- Writes range-check and write raw bytes;
- `append` returns a new same-type typed array;
- `seq_slice` returns same-type slice;
- Supports `foreach`, `len`, `seq_get`, `seq_get_opt`, `print`, `str`,
  `json_stringify`, `[...ta]` spread;
- `typeof` returns concrete type name, e.g. `"u8_array"`, `"i32_array"`,
  `"f64_array"`.

### 8.2 Struct/Class Array Type Annotations

```text
struct Point { x: int; y: int; }
let pts: Point[] = [Point(1, 2), Point(3, 4)];
let same: struct Point[] = pts;
let grid: Point[][] = [[Point(1, 2)]];
let maybe: ?Point = nil;

fn sum_points(ps: Point[]): int {
  let s = 0;
  foreach (p in ps) { s = s + p.x + p.y; }
  return s;
}
```

`T[]` / `[T]` recursively check array elements at runtime; ordinary arrays store
object references (elements are compact heap objects). Type aliases also work:

```text
type Score = int;
type Scores = [Score];
type Points = struct Point[];
```

### 8.3 Raw Memory: `raw_ptr<T>` and `raw_slice<T>`

Ordinary arrays, typed arrays and objects live on the GC compact heap; GC may
move and reclaim them. To hand large buffers to C, avoid GC scanning/allocation
overhead, or manually control lifetime, use **non-GC raw memory**:

```text
raw_alloc<i32>(n)              // n zeroed T (calloc / large anonymous mmap), returns raw_slice<T>
raw_null<i32>()                // null raw_ptr<T>
raw_ptr_of(slice)              // raw_slice<T> -> raw_ptr<T>
raw_slice_of(ptr, len)         // raw_ptr<T> + length -> raw_slice<T>
raw_ptr_from_address<i32>(u64) // FFI/u64 address -> raw_ptr<T>
raw_slice_from_address<i32>(u64, len) // address + length -> raw_slice<T>
raw_address(raw)               // raw_ptr/raw_slice -> u64 address
raw_free_memory(raw)           // manual free; zero this wrapper's address
```

| Type | Alias | Content | Bounds check | Allowed operations |
| --- | --- | --- | --- | --- |
| `raw_ptr<T>` | `raw_memory_ptr<T>` | 64-bit address only | **none** (only null/address overflow) | `p[i]`, `p +/- int`, `==`/`!=`, FFI `ptr`, `raw_slice_of(p, len)` |
| `raw_slice<T>` | `raw_memory_slice<T>` | 64-bit address + length | `0 <= i < len`, out-of-range errors | `s[i]`, `len(s)`, `foreach`, `seq_get`/`seq_get_opt`, `raw_ptr_of(s)`, FFI `ptr` |

`raw_memory_ptr<T>` and `raw_memory_slice<T>` are complete aliases of `raw_ptr<T>` /
`raw_slice<T>`: they are simply more intuitive type names, with identical compilation
results, runtime wrappers (4 cells / 16 B), and performance.

Element type `T` MUST be concrete numeric: `int`, `i8`, `i16`, `i32`, `i64`,
`u8`, `u16`, `u32`, `u64`, `f32`, `f64` (also `type` aliases resolving to them).
Not `string`, `array`, struct/class or `any`; `raw_alloc<Point>(2)` is a compile-
time error.

Example:

```text
let s: raw_slice<i32> = raw_alloc<i32>(4);
s[0] = 10;
s[1] = -20;
s[2] = 300000000i32;
print(len(s), s[0], s[2]);                  // 4 10 300000000
let p: raw_ptr<i32> = raw_ptr_of(s);
p[1] = 99;
print(s[1], p[3]);                          // 99 0
let p2: raw_ptr<i32> = p + 2;
print(p2[0]);                               // 300000000
print(p + 1 == p + 1, raw_address(raw_null<i32>()) == 0u64);
let tail: raw_slice<i32> = raw_slice_of(p2, 2);
print(len(tail), tail[0], tail[1]);          // 2 300000000 0
let sum = 0;
foreach (v in s) { sum = sum + v; }
print(seq_get(s, 1), seq_get_opt(s, 99));    // 99 <missing>
raw_free_memory(s);
```

Memory model and limits:

- `raw_alloc<T>(n)` uses host zeroed non-moving, non-GC-scanned memory (`calloc`, or anonymous `mmap` for >= 256 KiB);
  `raw_slice<T>`/`raw_ptr<T>` values are still 4 B `TjValue`, wrapper on GC heap
  takes 4 cells (16 B: header, raw marker, 64-bit address). Moving wrapper updates
  references only, never rewrites underlying malloc address, so raw pointers do
  not dangle from wrapper moves.
- **Never store addresses of GC heap objects into `raw_ptr`**: ordinary arrays,
  typed arrays, strings, objects, struct/class and C struct payloads may move or
  be reclaimed. `raw_ptr_of(slice)` only accepts raw memory views created by
  `raw_alloc`/`raw_slice_from_address`.
- `raw_free_memory(raw)` calls `free(addr)` and zeroes passed wrapper's address;
  it does not know other aliases (`raw_ptr_of`, `raw_slice_of`). Caller MUST
  guarantee one free per memory and no alias access afterward; double-free or
  dangling is UB. GC never auto-frees raw memory; forgetting leaks.
- `raw_ptr` indexing/arithmetic only checks null, integer index, address
  overflow; no allocation size check. Pointer arithmetic/indexing scales by
  element width; `raw_slice` `len`/index checks cover declared view length only,
  not real allocation size (e.g. `raw_slice_from_address`).
- `raw_slice` supports `len`, indexing, `foreach`, `seq_get`/`seq_get_opt`;
  `raw_ptr` has no length, so `len(raw_ptr)` errors and `foreach` rejects
  `raw_ptr`. `append`, `seq_slice`, `array_concat`, `json_stringify` reject raw
  memory; copy element-by-element into an ordinary array/typed array if needed.
- FFI `ptr` params and extern-struct `ptr` fields accept `raw_ptr`/`raw_slice`
  passing internal 64-bit address; C-returned `ptr` is `u64`, convert via
  `raw_ptr_from_address<T>` / `raw_slice_from_address<T>` (never mix with GC heap
  addresses).
- Static type checking rejects mismatched element types, e.g.
  `let s: raw_slice<i32> = raw_alloc<i64>(2);` ->
  `type error: value does not match type 'raw_slice<i32>' (got 'raw_slice<i64>')`.
- `typeof` returns `"raw_ptr"`/`"raw_slice"` (no element width); width stored in
  static annotation/wrapper marker, reads return corresponding numeric value.
- JIT: `raw_slice.len()` inlines header count; raw `GETIDX/SETIDX` inline fast
  paths for `int/i8/i16/u8/u16/i32/u32/f32` elements (marker/kind/non-negative
  tag-0 index/non-null address/`raw_slice` bounds guard + direct load/store,
  2-cell numeric inline allocation); raw feedback enters guarded loop
  specialization hoisting base/len; function entry can decode raw params once
  into `x22/w23/w24`; `(p + off)[idx]` fuses eliminating temporary wrapper;
  qualifying simple raw self-recursive functions use native fast recursive entry
  (register args, decoded base/len in `x22/w23`, native stack slots, no per-level
  VM frame; boundary guard/bounds/type errors deopt via `tj_rt_fast_deopt`).
  `i64/u64/f64` elements, negative/wide indices, pointer arithmetic/comparison
  fall back to shared cold helpers with identical interpreter results.
- Threads/processes: pthread deep copy copies bare address value, not underlying
  memory; cross-thread raw access needs caller synchronization/lifetime
  management. Zygote fork gives parent/child COW-independent address spaces; do
  not use raw addresses as cross-process shared memory/pointers.
- Annotations: `raw_ptr<T>`, `raw_slice<T>`, `raw_memory_*` usable on `let`,
  function params/returns, module/class fields; bare `raw_ptr`/`raw_slice`
  without `<T>` check wrapper kind only, not element width. Use `<T>` for strict
  element typing.

## 9. type, struct and class

### 9.1 Type Aliases and Annotations

```text
type Score = int;
type ScoreList = [Score];
let s: Score = 42;
let xs: ScoreList = [1, 2, 3];
let maybe: ?Score = nil;
```

Type annotations may be used on:

- `let x: T = ...`;
- function/lambda parameters and returns:
  `fn f(x: int): int { ... }` or `fn f(x: int) -> int { ... }`;
- `struct`/`class` fields;
- parameter destructuring and variable destructuring.

Builtin type names:

`any`, `number`, `float`, `int`, `i8/i16/i32/i64`, `u8/u16/u32/u64`,
`f32/f64`, `bool`, `string`, `array`, `object`, `map`, `function`, `task<T>`,
`coroutine<T>`, `raw_ptr<T>`, `raw_slice<T>`, `nil`.

Compound forms:

- `T[]`, `[T]`: array;
- `?T`: nullable;
- `array<T>`, `optional<T>`, `task<T>`, `coroutine<T>`: generic-style
  annotations; `async fn` calls infer `task<T>`, `coroutine`/yield-thread calls
  infer `coroutine<T>`, `await` unwraps to `T`;
- `raw_ptr<T>` / `raw_memory_ptr<T>`, `raw_slice<T>` / `raw_memory_slice<T>`:
  raw pointer/slice, `T` concrete numeric;
- typed array type names `byte_array`, `u8_array`, `i32_array`, `f64_array`, etc.;
- qualified type names `struct Point`, `class Counter`, `M.Item`.

### 9.1.1 Mandatory Static Type Checking and Inference (Always On)

Type checking is not optional lint or runtime-only: every compilation (including
`tj --check`, `--no-jit`, JIT runs, IPC/Zygote preload) runs a mandatory static
type checking/inference pass after parsing, before scalar replacement and
bytecode generation. Failure reports `type error: ...` at compile time and never
starts the VM.

Inference rules:

- Unannotated `let`/destructuring variables infer from initializer; empty array
  elements start unknown and remain a viable dynamic element type across later
  assignments/`append`;
- Expressions infer static types for literals, variables, arithmetic/comparison/
  logic, indexing, properties, array/object literals, lambdas, `await`/`spawn`/
  `yield`; async call type `task<return type>`, coroutine/yield-thread
  `coroutine<return type>`, `await_all` preserves element task result type;
- Functions: explicit param/return annotations used directly; unannotated params
  iteratively inferred from defaults and call-site arguments; unannotated return
  from all `return` expressions; mutual recursion/forward calls up to a 6-round
  fixed point;
- class/struct/FFI: fields, constructor params, method signatures, class-name
  types, FFI scalars and C struct params/returns included;
- modules/namespaces: module variables, functions, classes, submodules and
  qualified types `M.Item[]` participate in inference/lookup.

Mandatory checks:

- Explicit annotations must be statically compatible and preserve exact runtime
  numeric-kind semantics with no implicit conversion/narrowing:
  `let x: i32 = 1;` errors (plain `1` is `int`); write `1i32` or `i32(1)`;
- Assignments to variables/array elements/object fields/class and FFI fields must
  match target type; unannotated numeric locals may widen across numeric kinds on
  reassignment (e.g. `let x = 0; x = i32(41) + 1i32;`), matching runtime slot
  semantics;
- Function/lambda arguments and returns, arithmetic/comparison/`+` concat,
  integer indices, destructuring shapes, missing class/FFI fields, unknown
  functions/variables, non-function calls and common builtin argument errors are
  rejected at compile time;
- Dynamic boundaries are progressive: `any`, unknown internal types (dynamic
  objects/Maps, OS/FFI dynamic returns, unannotated params widened after
  conflicts) pass static checks but retain runtime `type_check`/argument/return
  checks as the final guard.

Examples:

```text
let x = 1;
x = "bad";             // compile-time type error

fn twice(x: int): int { return x * 2; }
twice("bad");          // compile-time type error

fn add(a, b) { return a + b; }
let sum = add(2, 3);   // inferred int
sum = "bad";           // compile-time type error

let ok: ?int = nil;    // nullable accepts nil
let y: any = 1;
y = "dynamic";         // allowed by any boundary, handled dynamically
```

The entire pass uses a compile-time arena for type graph/shape/signature/scope,
freed at compile end; it adds no bytecode, `Program` metadata, VM memory or
runtime heap usage.

### 9.2 struct

```text
struct Point {
  x: f64;
  y: f64 = 1.5;
}

let p = Point(2.0);       // y uses default 1.5
let q = new Point(2.0, 3.0);
print(p.x, p.y, q.x, q.y);
```

Without an explicit `init`, the `struct` constructor takes positional arguments in
field declaration order; field defaults apply when arguments are omitted.

Field members:

```text
struct Segment {
  a: Point;
  b: Point;
}
let seg: Segment = Segment(Point(1, 1), Point(2, 2));
print(seg.a.x + seg.b.y);
```

### 9.3 class

```text
class Counter {
  value: int = 0;
  fn init(start: int = 0): int {
    this.value = start;
    return start;
  }
  fn inc(by: int = 1): int {
    this.value = this.value + by;
    return this.value;
  }
  fn get(): int { return this.value; }
}
let c = new Counter(10);
let d: Counter = Counter(1);
print(c.get(), c.inc(), c.inc(5), d.get());
```

Rules:

- Constructor name may be `init`, `constructor` or the class name;
- Method shorthand `inc(by = 1) { ... }` allowed;
- Both `new Name(...)` and `Name(...)` construct instances;
- Methods access fields through `this`;
- Creation fixes field/method shape and sets hidden `__class` field for type
  annotations;
- No inheritance, `super`, `static`, `private`/`protected` or operator overloading
  syntax.

## 10. Exception Handling

```text
fn risky(x) {
  if (x < 0) { throw "negative"; }
  return x * 2;
}
try {
  print(risky(-1));
} catch (e) {
  print("caught", e);
}
try {
  risky(1);
} catch {
  print("unreachable");
}
```

Rules:

- Syntax `try { ... } catch (e) { ... }`; catch binding optional `catch { ... }`;
- No `finally`;
- `throw value;` throws any value;
- `return`/`break`/`continue` leaving `try` automatically pop handler frames;
- Only explicit `throw` is catchable; ordinary runtime errors (integer overflow,
  out-of-bounds, type error) use the VM runtime-error path, not catchable
  exceptions;
- Uncaught `throw` reports `uncaught throw`.

## 11. Modules, Namespaces and import

### 11.1 module / namespace

```text
module Math {
  let base: int = 10;
  fn add(a: int, b: int = 2): int { return a + b + base; }
  fn set_base(v: int) { base = v; }
  namespace Deep {
    fn square(x: int): int { return x * x; }
  }
}
print(Math.add(1), Math.Deep.square(6));
Math.set_base(20);
print(Math.add(0));
```

`namespace` is a synonym keyword for `module`. Module members include `let`,
`fn`, `class`, `struct`, nested modules; internal `let` becomes a mutable module
object field, functions capture the module object. Dotted declarations work:

```text
module A.B { fn f() { return 1; } }
print(A.B.f());
```

### 11.2 import / export

Static import forms:

```text
import "lib.tj";
import "lib.tj" as Lib;
import Lib from "lib.tj";
import * as Helpers from "sub/helper.tj";
import { add, base as b } from "lib.tj";
```

Literal dynamic form (compile-time expanded to module value):

```text
let lib = import("lib.tj");
let lib2 = import("sub/helper.tj");
```

Exports use `export` prefix:

```text
export fn add(a, b) { return a + b; }
export let base = 10;
export struct Pair { a: int; b: int; }
```

Import rules:

- `import` expands during preprocessing/compilation; files, stdin and compile
  APIs share this logic;
- Relative paths resolve against current source file; stdin against cwd;
- Imported file wraps as a module object; nested imports supported;
- Bare package names resolve through `:`-separated `TJ_PATH` dirs, `stdlib/`,
  then `stdlib/` beside executable;
- Literal `import("...")` returns module object; non-literal dynamic paths are
  compile-time errors.

Stdlib modules:

```text
import "std/fs" as FS;
import * as Path from "std/path";
import { join } from "std/path";
import "std/crypto" as Crypto;
```

## 12. Regular Expressions

```text
let re = /^a+b$/i;
print(regex_match(re, "AAb"));        // true
print(regex_search(/b+/, "abbb"));     // true
print(regex_find(/[0-9]+/, "x123y"));  // "123"
print(regex_index(/world/, "hello world")); // 6
print(regex_replace(/([a-z]+)([0-9]+)/g, "a1 b22", "$2:$1"));
print(regex_split(/,+/, "a,,b,c"));
```

Supported flags:

- `i`: case-insensitive;
- `g`: global match/replace;
- `m`: multiline.

Related builtins: `regex(...)`, `regex_match`, `regex_search`, `regex_find`,
`regex_index`, `regex_replace`, `regex_split`. The implementation is based on
POSIX `regcomp`/`regexec`; each call compiles and frees the regex, with no
resident cache.

## 13. Coroutines, async/await, Threads and Parallel Syntax

### 13.1 coroutine / yield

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
print(resume(c));          // 0
print(send(c, 5));         // got 5 / 10
print(coroutine_done(c));  // false
```

- `coroutine fn f(...) {}` or `coroutine f(...) {}` declares coroutine;
- Calling only creates fiber handle, body not run immediately;
- `yield expr` is an expression (`yield;` or `let x = yield expr;` allowed);
- `resume(c[, value])` / `send(c, value)` resumes;
- `coroutine_done(c)` queries finished state;
- Single-thread cooperative fiber, no preemption.

### 13.2 async / await

```text
async fn leaf(x) { return x * x; }
async fn mid(x) { return await leaf(x) + await leaf(x + 1); }
let task = mid(3);
print(await task);   // 25
print(await 9);      // 9, ordinary value passes through
let lam = async fn(x) { return x + 1; };
print(await lam(10));
let a = leaf(2); let b = leaf(3);
print(await_all([a, b]));        // [4, 9]
print(await_timeout(mid(9), 100));
```

Rules:

- `async fn f(...) {}` / `async f(...)` declares async function; calling returns a
  task handle immediately and enqueues it in the event-loop ready queue, driven
  automatically (not only by manual `await`);
- `await expr` cooperatively waits for a task handle and returns result; ordinary
  values return as-is; waiting on pthread handle inside async waits for per-VM
  self-pipe completion (no polling);
- Errors thrown by awaited tasks (original throw value or runtime error text) are
  rethrown at `await`, catchable with `try/catch`; unobserved background errors
  are reported at event-loop drain/program exit;
- Tasks suspend/yield on `await`, `sleep_async`/`sleep_ms`, async socket/HTTP/fd
  waits; single-thread non-preemptive, CPU infinite loop blocks same VM;
- Scheduler uses kqueue (macOS)/epoll (Linux), tracking task completion, timer
  deadlines and fd readability/writability; if no ready task/timer/fd can advance
  remaining waiters it reports `async deadlock`;
- `async fn(...) { ... }` works as lambda; async functions also as class method,
  module member and closure;
- After top-level code ends remaining async/spawn tasks are auto-drained;
  `run_event_loop([timeout_ms])` drains midway and returns number of completed
  tasks, timeout returns preserving remaining;
- Combinators: `await_all(tasks)` returns all results array;
  `await_any(tasks)`/`await_race(tasks)` returns first completed;
  `await_timeout(task, ms)`/`with_timeout` throws `"await timeout"` and cancels
  target chain; `task_done(task)` queries completion; `task_cancel(task)` cancels
  and cascade-cancels child tasks and current await target; `async_pending()`
  returns scheduled unfinished task count; `sleep_async(ms)`/`async_sleep(ms)` is
  awaitable timer;
- `await_all`/`await_any` do not auto-cancel remaining tasks; call `task_cancel`
  explicitly when needed;
- Type annotations: `task<T>` for async task handle, `coroutine<T>` for
  coroutine/yield-thread handle; `await` static type is `T`.

### 13.3 thread / spawn / join

```text
thread fn task(name, v) {
  print("start", name);
  yield v;
  print("end", name);
  return v * 2;
}
let a = task("a", 1);
let b = task("b", 2);
print(resume(a));   // start a / 1
print(resume(b));   // start b / 2
print(resume(a));   // end a / 2
print(resume(b));   // end b / 4
```

- `thread fn` containing `yield` stays cooperative fiber;
- `thread fn` without `yield` automatically upgrades to real POSIX pthread;
- `spawn f(args)` creates scheduled fiber task from function value, returns
  handle; event loop advances it, wait with `await`/`join`;
- `join(task)` waits for fiber or pthread and returns result.

### 13.4 Real pthreads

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
  `pthread_create`, truly multi-core;
- Each worker has independent VM, heap, GC, value stack;
- Arguments, closure captures, arrays/objects deep-copied across threads; no
  ordinary heap sharing;
- Workers share synchronization state through `atomic`/`mutex`/`cond` handles;
- Worker errors rethrown at `join`/`pthread_join`.

Sync API:

```text
let a = atomic(0);
atomic_load(a)
atomic_store(a, value)
atomic_add(a, delta)
atomic_sub(a, delta)
atomic_exchange(a, value)
atomic_cas(a, expected, desired)
atomic_free(a)

let m = mutex();
mutex_lock(m)
mutex_trylock(m)
mutex_unlock(m)
mutex_free(m)

let cv = cond();
cond_wait(cv)
cond_signal(cv)
cond_broadcast(cv)
cond_free(cv)

pthread_self()
pthread_yield()
pthread_sleep_ms(ms)
```

Also compatibility aliases `pthread_mutex_*`, `pthread_cond_*`, `pthread_create`.

## 14. C FFI and Inline ARM64 Assembly

### 14.1 extern struct

```text
extern struct Vec {
  x: f64;
  y: f64;
}

let v = Vec(3.0, 4.0);
print(v.x, v.y);
```

`extern struct` maps to a native byte object with C ABI natural alignment. It
supports nested structs and field reads/writes:

```text
extern struct Inner { a: i32; b: i32; }
extern struct Outer { head: i32; inner: Inner; tail: i64; }
let o = Outer(1i32, Inner(2i32, 3i32), 4i64);
o.inner.a = 40i32;
```

### 14.2 extern fn

```text
extern fn vec_dot(a: Vec, b: Vec): f64 from "./libvec.dylib";
extern "c" fn strlen(s: cstr): u64;
extern fn malloc(n: u64): ptr from "c";
extern fn free(p: ptr) from "c";

let n = strlen("hello");
let mem = malloc(16u64);
free(mem);
```

Syntax variants:

```text
extern fn name(params): ReturnType from "library";
extern "library" fn name(params): ReturnType;
extern fn name(params): ReturnType;     // default: current process symbols
```

Supported FFI types: `i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/ptr/cstr/bool/void`
and extern struct parameters/nested structs. Common aliases include
`int`→`i32`, `uint`→`u32`, `double`→`f64`, `float`→`f32`, `char`→`i8`, etc.

`ptr` params / extern-struct `ptr` fields accept `raw_ptr<T>`/`raw_slice<T>`
directly (pass internal 64-bit address, no copy); also accept `u64`, typed-array
data pointer or C struct payload. C-returned `ptr` returns as `u64`; convert
with `raw_ptr_from_address<T>(addr)` / `raw_slice_from_address<T>(addr, len)`
into a typed raw view, which can then be indexed or passed back to FFI. Example:

```text
extern fn malloc(n: u64): ptr from "c";
extern fn free(p: ptr) from "c";
extern fn memset(p: ptr, c: i32, n: u64): ptr from "c";

let mem = malloc(16u64);
let bytes: raw_slice<u8> = raw_slice_from_address<u8>(mem, 16);
bytes[0] = 65;
memset(bytes, 0, 16u64);
raw_free_memory(bytes);   // equivalent to freeing the malloc-returned address once
```

Limitations:

- currently ARM64 native ABI thunks only; other architectures error;
- at most 8 parameters;
- struct parameters are passed to C by pointer;
- C functions cannot return structs by value (compile-time error);
- library names `"c"`/`""`/`"m"` and `from "path"` are lazily loaded via
  `dlopen`/`dlsym`.

### 14.3 Inline asm

`asm("instructions", arg0, ...)` is an expression taking up to 4 integer args
(passed as `i64` in `x0..x3`), returning `x0` as `i64`.

```text
let x = asm("mov x0, x0\nlsl x0, x0, #2\nadd x0, x0, x1", 10, 5);
```

Supported straight-line subset:

- `mov xd, xm` / `mov xd, #imm`;
- `add`, `sub`;
- `mul`, `sdiv`, `udiv`;
- `and`, `orr`, `eor`;
- `lsl`, `lsr`, `asr` (immediate or register);
- `cmp`, `csel`, `cset`, `neg`, `clz`, `rbit`, `nop`.

Registers only `x0..x17`; forbidden `x18..x30`, `sp`, `xzr`. No memory access,
branches or arbitrary ARM64 instructions. Multi-line via `\n` or `;`, `//`
comments supported.

# Part 2: Complete Syntax Specification

## 15. Lexical Rules

### 15.1 Whitespace and Comments

- Whitespace: space, tab, CR, LF;
- Line comment `// ...` to end of line;
- Block comment `/* ... */`, non-nested.

### 15.2 Identifiers

```text
identifier = (letter | "_") { letter | digit | "_" }
```

Keywords cannot be variable names, but may be property names (`obj.if`,
`{class: 1}`) and object-literal keys.

### 15.3 Keywords

```text
fn let asm if else while return for foreach in break continue
try catch throw async await coroutine yield thread pthread spawn parallel
class struct type new extern import module namespace as from export
true false nil
```

`print`, `sqrt`, `map`, etc. are builtins, not keywords.

### 15.4 Literals

```ebnf
integer     = digits [ int_suffix ]
int_suffix  = "i8" | "i16" | "i32" | "i64"
            | "u8" | "u16" | "u32" | "u64"

float       = digits [ "." digits ] [ exponent ] [ float_suffix ]
            | digits float_suffix
exponent    = ("e" | "E") [ "+" | "-" ] digits
float_suffix= "f32" | "f64"

string      = '"' { string_char | escape } '"'
escape      = "\n" | "\r" | "\t" | "\\" | "\""
            | "\0" | "\x" hex hex

regex       = "/" regex_body "/" { letter }
```

Notes:

- Unsuffixed integer defaults `int` (29-bit); float defaults `f64`;
- No hex/binary/octal integers or digit separators;
- Strings cannot span lines; no single-quoted/template/interpolated strings;
- `\xHH` must be exactly two hex digits; no other escapes;
- Regex literal recognized only at expression start; `/` inside expression is
  division.

### 15.5 Punctuation and Operators

```text
( ) { } [ ] , ; : . ? ... ->
+ - * / % ! = == != < <= > >= && ||
```

## 16. EBNF Grammar

`[x]` optional, `{x}` repetition, `'x'` literal token, `IDENT`/`INT`/`FLOAT`/
`STRING`/`REGEX` lexical tokens. Trailing commas allowed in lists (arrays,
objects, calls, params).

### 16.1 Program and Declarations

```ebnf
program        = { top_item } ;
top_item       = [ "export" ] (
                     fn_decl | type_decl | class_decl | module_decl
                   | extern_decl | import_decl | stmt
                 ) ;

fn_decl        = [ fn_modifiers ] "fn" IDENT fn_tail
               | fn_modifiers IDENT fn_tail ;      (* non-empty modifiers *)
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

Notes:

- `extern "lib" struct` invalid; library prefix only for `extern fn`;
- Both prefix library and `from` suffix on one `extern fn` errors;
- `pthread` cannot combine with `async`/`coroutine`/`thread`; pthread functions
  cannot contain `yield`;
- Without `fn`, a declaration may directly name a function only when at least one
  modifier precedes it (e.g. `coroutine gen(n) { ... }`).

### 16.2 Import Grammar

```ebnf
import_decl    = "import" STRING [ "as" IDENT ] ";"
               | "import" IDENT "from" STRING ";"
               | "import" "*" "as" IDENT "from" STRING ";"
               | "import" "{" import_name { "," import_name } "}"
                   "from" STRING ";" ;
import_name    = IDENT [ "as" IDENT ] ;
```

The dynamic form is parsed as an ordinary call in expression position:

```ebnf
dynamic_import = "import" "(" STRING ")" ;
```

Both are compile-time-expanded special forms; the path must be a string literal.

### 16.3 Statements

```ebnf
stmt           = let_stmt | if_stmt | while_stmt | for_stmt | foreach_stmt
               | break_stmt | continue_stmt | try_stmt | throw_stmt
               | return_stmt | yield_stmt | module_decl | block | expr_stmt ;
let_stmt       = "let" IDENT [ ":" type ] [ "=" expr ] ";"
               | "let" pattern [ ":" type ] "=" expr ";" ;
if_stmt        = "if" "(" expr ")" stmt [ "else" stmt ] ;
while_stmt     = "while" "(" expr ")" stmt ;
for_stmt       = [ "parallel" ] "for" "("
                     [ for_init ] ";" [ expr ] ";" [ expr ]
                 ")" stmt
               | [ "parallel" ] "for" "(" IDENT "in" expr ")" stmt
               | [ "parallel" ] "for" "(" "let" IDENT [ ":" type ] "in" expr ")" stmt
               | [ "parallel" ] "for" [ "let" ] IDENT "in" expr stmt ;
for_init       = "let" IDENT [ ":" type ] [ "=" expr ] | expr ;
foreach_stmt   = [ "parallel" ] "foreach" [ "(" ] [ "let" ] IDENT "in" expr [ ")" ] stmt ;
break_stmt     = "break" ";" ;
continue_stmt  = "continue" ";" ;
try_stmt       = "try" block "catch" [ "(" IDENT ")" ] block ;
throw_stmt     = "throw" expr ";" ;
return_stmt    = "return" [ expr ] ";" ;
yield_stmt     = "yield" [ expr ] ";" ;
expr_stmt      = expr ";" ;
block          = "{" { stmt } "}" ;
```

`parallel` only modifies loops. Loop variable/body scope and `break`/`continue`
follow ordinary loops.

### 16.4 Expressions

```ebnf
expr           = assign ;
assign         = or_expr [ "=" assign ] ;       (* lvalue ident/index/prop only *)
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
               | ( "async" | "coroutine" | "thread" | "pthread" ) "fn" fn_tail ;
array_literal  = "[" [ array_item { "," array_item } [ "," ] ] "]" ;
array_item     = "..." expr | expr ;
object_literal = "{" [ object_item { "," object_item } [ "," ] ] "}" ;
object_item    = "..." expr
               | "[" expr "]" ":" expr
               | property_name ":" expr
               | IDENT ;
property_name  = IDENT | STRING | keyword ;
```

Notes:

- `IDENT` in call position optimizes to named call; other expressions to
  function-value call;
- `yield` consumes full `expr` to its right (`yield i * 10` yields `i * 10`);
- `await`/`spawn` right-associative unary;
- `pthread`/`thread` may precede lambda or call expression (`pthread worker(10)`);
- No ternary `?:`, no `new` beyond constructor calls, no bitwise, compound
  assignment, `++/--`.

### 16.5 Patterns and Types

```ebnf
pattern        = IDENT [ "=" expr ]
               | "[" [ pattern_item { "," pattern_item } [ "," ] ] "]"
               | "{" [ obj_pattern_item { "," obj_pattern_item } [ "," ] ]
                   [ "..." IDENT ] "}" ;
pattern_item   = "..." IDENT | pattern [ "=" expr ] ;
obj_pattern_item = ( IDENT | STRING )
                   [ ":" pattern [ "=" expr ] ]
                   [ "=" expr ] ;
type           = [ "?" ] type_atom { "[" "]" } ;
type_atom      = "[" type "]"
               | [ "struct" | "class" ] qualified_name
                 [ "<" type { "," type } ">" ] ;
qualified_name = IDENT { "." IDENT } ;
```

Notes:

- `...rest` in array patterns must be last; `...rest` in object patterns must also
  be last;
- `[T]` and `T[]` are equivalent; `?T` allows `nil`;
- `array<T>`, `optional<T>`, `task<T>`, and `coroutine<T>` are built-in
  generic-style type spellings (the `coroutine` type keyword may also be followed
  directly by `<T>`); other names resolve as type/class names;
- `raw_ptr<T>` / `raw_slice<T>` (and `raw_memory_ptr<T>` / `raw_memory_slice<T>`)
  use the same `<T>` generic syntax, and `T` is restricted to concrete numeric
  types;
- type annotations are written as `let x: T`, `fn f(x: T): R` or
  `fn f(x: T) -> R`, and class/struct fields.

## 17. Value and Type Semantics

### 17.1 Runtime Value Layout

Every language value is 32-bit `TjValue`:

- tag 0: inline 29-bit signed `int`;
- tag 1: `nil`, `false`, `true` (internal `missing` sentinel too);
- tag 2: compact heap cell offset (string, array, object, Map, closure, wide
  number, typed array, raw wrapper, regex, fiber, C struct);
- tag 3: inline 4-bit subtype + 8/16-bit small integer (`i8/i16/u8/u16`).

Numeric types:

| Type | Range/precision | Storage |
| --- | --- | --- |
| `int` | `-268435456 .. 268435455` | tag 0 inline |
| `i8`/`i16` | signed 8/16-bit | tag 3 inline |
| `u8`/`u16` | unsigned 8/16-bit | tag 3 inline |
| `i32`/`u32` | 32-bit | heap 2 cells (8 B) |
| `i64`/`u64` | 64-bit | heap 3 cells (12 B) |
| `f32`/`f64` | IEEE-754 single/double | heap 2/3 cells (8/12 B) |

### 17.2 Numeric Operations

- Integer add/sub/mul/div/mod compute after width promotion; result out of target
  range is runtime error;
- Unsigned underflow errors; integer divide/modulo by zero errors;
- Integer `/` truncates toward zero; `%` sign follows dividend;
- Floats follow IEEE-754; `f32` with `f32` stays `f32`, any `f64` promotes to
  `f64`;
- Float divide by zero yields `inf`/`nan`; float `%` uses `fmod`;
- Unary `-` checks integer range; preserves IEEE sign rules for floats.

### 17.3 Truthiness

`tj_is_falsey(v)` only when `v == nil || v == false`. All other values truthy,
including numeric 0, empty string/array/object. `!x` returns `bool`. `&&`/`||`
short-circuit and normalize result to `bool` (not JS original operand).

### 17.4 `typeof`

Return values:

```text
"nil" "bool" "int" "i8" "i16" "i32" "i64"
"u8" "u16" "u32" "u64" "f32" "f64"
"string" "array" "object" "function" "regex" "coroutine"
"int_array"
"u8_array" "i8_array" "i16_array" "i32_array" "i64_array"
"u16_array" "u32_array" "u64_array" "f32_array" "f64_array"
"struct" (extern C struct)
```

`map` values report `"object"`; annotations can require `map`.

## 18. Expression and Statement Semantics

### 18.1 Variables and Scope

- Block `{ ... }` creates lexical scope, shadowing allowed;
- Duplicate declarations in same scope compile error;
- `let x;` initializes to `nil`;
- Top-level statements form entry function; top-level `fn` visible forward and
  supports recursion/mutual recursion;
- Function/type/class declarations live at top level or inside `module`/`namespace`;
  inside ordinary function bodies use lambdas for function values.

### 18.2 Closure Capture

Closure object stores capture slots. Current implementation uses snapshot
capture: creation copies captured values; writes inside a closure update only that
closure's own capture slot; multiple closures do not share mutable upvalues. Use
array, object, Map or module field for shared mutable state across calls.

### 18.3 Function Calls

- User functions record fixed param count, min param count and `variadic` flag;
- Omitted params use internal `TJ_MISSING` at entry; defaults evaluate only when
  missing;
- Explicit `nil` does not trigger default;
- Too few/many args error, messages distinguish fixed and default ranges;
- `...rest` collects extras into array;
- Spread arguments or dynamic function values use dynamic call path;
- Functions may recurse; falling off end returns `nil`.

### 18.4 Arrays, Strings, Indexing

- Ordinary array fixed-length, elements 4 B `TjValue`; `append` returns new array;
- Index must be integer; negative/out-of-range runtime error;
- Strings immutable, byte-indexed; `seq_get`/`foreach` return one-byte strings;
- `seq_get_opt` out-of-bounds returns internal `missing` sentinel (usable in
  destructuring default branch);
- Typed arrays range-check/convert on read/write.

### 18.5 Objects and Maps

- Pure static objects use fixed `HJ_OBJECT`, keys compile-time key ids;
- Computed properties or dynamic string-key access/add degrade object to
  `HJ_MAP`;
- `map(...)` always dynamic key-value Map;
- Map string keys compare by content, numeric keys by value;
- Object/Map spread mixing automatically creates Map;
- `len(array/string/typed array/object/map)` returns length/elements/fields/
  key-value pairs.

### 18.6 Loops

- `while (cond)` repeats while truthy;
- `for (init; cond; update)` runs init once then cond/update/body per iteration;
- `for`/`foreach x in iterable` traverses by `len` + `seq_get` in order;
- `break` exits nearest loop, `continue` goes to next iteration (`for` runs
  update);
- Loop variable/body have block scope;
- `parallel` loops execute in parallel for safe bodies and otherwise fall back
  to deterministic sequential order; the parallel marker is retained.

### 18.7 Assignment

Only `=`; lvalue must be identifier, index expression or property expression.
Index assignment modifies element; property assignment requires field exists;
dynamic object/Map may add key. `let` binding cannot be redeclared same scope, but
variable value can be reassigned with `=`.

## 19. Module, Type, Exception and Runtime Semantics

### 19.1 Type Declarations and Checking

- `type Name = Type;` compile-time alias, no runtime heap object;
- Every program passes always-on mandatory static type checking/inference (see
  9.1.1): `let`, function params, returns, class/struct fields, array elements,
  object fields, function calls and common builtins statically verified `--check`
  same;
- Dynamic boundaries (`any`, unknown dynamic types, dynamic objects/Maps, dynamic
  FFI/OS returns) keep runtime checks at annotations/function entry/return;
- Explicit annotations on `let`, params, returns, class/struct fields remain
  exact runtime checks;
- `T[]`/`[T]` recursively check array elements;
- `?T` allows `nil`, otherwise checks `T`;
- User class/struct instances carry hidden `__class` field matched by class name;
- Failure reports `type error: value does not match type ...`.

### 19.2 struct and class

- `struct` default constructor accepts positional args in field order; defaults
  apply when missing;
- `class` constructor defined by `init`, `constructor` or same-name method; no
  constructor means zero args;
- `new Name(...)` equivalent to `Name(...)`;
- Method names and field names stored in instance shape;
- No inheritance, static members, visibility modifiers, destructor or multiple
  inheritance syntax;
- `this` available inside constructors/methods.

### 19.3 Exceptions

- `try block catch [(e)] block`; catch required;
- Catch variable optional `catch { ... }`;
- `throw expr;` throws any value;
- `return`/`break`/`continue` leaving `try` auto-close handler;
- Ordinary runtime errors use VM `vm_fail` and terminate program, not entering
  `catch`;
- Uncaught explicit throw reports `uncaught throw`.

### 19.4 Modules and Imports

- `module Name { ... }` / `namespace Name { ... }` construct runtime module
  object;
- Module `let`s are mutable object fields; module functions capture module object;
- `module A.B { ... }` nests `A.B`;
- `import` expanded at compiler preprocessing; imported file becomes module
  object;
- `import "x" as M`, `import M from "x"`, `import * as M from "x"`,
  `import {a as b} from "x"` bind module/member;
- Literal `import("x")` returns module value; non-literal dynamic import compile
  error.

### 19.5 JIT, Memory and GC Semantics

- Interpreter covers all syntax; ARM64 JIT compiles hot functions/loops, supports
  OSR and type feedback;
- JIT must match interpreter semantics: failed guard deopts to interpreter and
  continues;
- Object identity, closure snapshots, numeric overflow, bounds checks, exception
  semantics consistent between interpreter/JIT;
- All values remain 4 B slots; ordinary array/object/string/Map/closure use packed
  heap;
- GC is non-moving mark-sweep + defrag/young-gen; closure captures, fiber stacks,
  module objects, root stack are roots;
- `raw_ptr`/`raw_slice` wrapper 4 cells (16 B) on GC heap; address fields stored
  as ordinary integers not scanned; `raw_alloc` memory comes from the host (`calloc`/large anonymous `mmap`), GC
  never moves/scans/auto-frees; caller must `raw_free_memory` once, no double
  free;
- Yield/try etc. translation failure falls back interpreter, language result
  unchanged;
- `parallel for/foreach` truly run safe bodies in parallel through the isolated-VM
  pthread worker pool; unsafe bodies keep deterministic sequential execution.

## 20. Concurrency and FFI Semantics

### 20.1 Coroutine / Async / Thread Semantics

| Construct | Execution model | Driven by |
| --- | --- | --- |
| `coroutine fn` / `coroutine name` | single-thread cooperative fiber | `resume`/`send`/`await` |
| `async fn` | single-thread event-loop task | automatic scheduler; `await`/combinators |
| `thread fn` with `yield` | single-thread cooperative fiber | `resume`/`join`/`await` |
| `thread fn` without `yield` | real POSIX pthread | `join`/`pthread_join` |
| `spawn f(args)` | single-thread event-loop fiber | automatic scheduler; `await`/`join` |
| `pthread fn` / `pthread` call / `pthread_spawn` | real POSIX pthread | `join`/`pthread_join` |

Cooperative fibers:

- Each fiber independent value stack, exception handler stack, 64 KiB native C
  stack;
- Yields CPU only at explicit `yield`/`await`/timer/fd wait/`resume`;
- Async tasks auto-driven by kqueue/epoll event loop, supporting task/timer/fd
  waits, cancel/timeout; errors rethrown at `await`, unobserved errors reported at
  drain end;
- Unreachable fibers reclaimed by GC; finished handles keep result metadata,
  64 KiB C stack and value stack freed immediately at completion return.

Real pthreads:

- Each worker independent VM, heap, GC, value stack, function metadata;
- Params/results deep-copied; ordinary heap objects not shared;
- Cross-thread communication via `atomic`/`mutex`/`cond` handles;
- Uncaught worker errors rethrown at parent `join`;
- Async waiting on pthread uses per-VM lazily created self-pipe (no polling);
  `mutex_lock`/`cond_wait` inside async also enter cooperative wait queues woken
  by unlock/signal without blocking main event loop; cancelling pthread wait only
  cancels waiting, does not kill OS thread.

### 20.2 FFI and asm Semantics

- `extern struct` layout follows C ABI natural alignment; nested extern structs
  inline field layout;
- `extern fn` calls C ABI; `cstr` return auto-converts string; `ptr` interops
  with `u64`, typed-array data pointer, C struct payload, `raw_ptr`/`raw_slice`;
- Library loading lazy and caches symbols; `"c"`/`""` current process, `"m"` libm;
- `extern fn` does not support C struct by-value return; max 8 params;
- `asm` emitted inline in JIT, same subset simulated in interpreter; only
  `x0..x17` and listed straight-line ALU instructions, no memory/branch/call.

# Part 3: Reference Manual

## 21. Builtin Function Reference

### 21.1 Core and I/O

| Function | Description |
| --- | --- |
| `print(...)` | print any number of values space-separated; containers recursively |
| `len(x)` | string bytes, array/typed-array/`raw_slice` length, object field count, Map key count |
| `append(arr, v)` | returns new array/typed array with element appended, original unchanged |
| `typeof(x)` | type name string |
| `str(x)` | scalar to string; containers return placeholder description |
| `assert(cond)` | runtime error when condition false |
| `array(n, fill)` | ordinary array length n filled with fill |
| `arg([i])` | i-th integer `--arg`, absent `nil` |
| `str_arg([i])` | i-th string `--str-arg`, absent `nil` |
| `random([n])` | no arg `[0,1)` f64; with n `[0,n)` int |

### 21.2 Strings and Sequences

| Function | Description |
| --- | --- |
| `char_code(s, i)` | byte 0..255 at i, out of range -1 |
| `str_slice(s, start, count)` | new string from byte slice |
| `str_find(s, needle, start)` | substring byte index or -1 |
| `str_count(s, needle)` | overlapping occurrence count (empty needle 0) |
| `str_replace(s, from, to)` | non-overlapping global replace |
| `seq_get(seq, i)` | array/typed array/`raw_slice`/`raw_ptr`/string/Map element |
| `seq_get_opt(seq, i)` | out of bounds returns internal missing sentinel |
| `seq_slice(seq, start)` | sequence slice |
| `array_concat(a, b)` | concatenate arrays/typed arrays |
| `seq_get` etc. | also supports typed arrays and Maps (Map takes keys) |

### 21.3 Dynamic Objects/Maps

| Function | Description |
| --- | --- |
| `map(...)` | create dynamic Map from key/value pairs |
| `map_set(m, k, v)` | set/add key |
| `map_get(m, k)` | read key, absent returns `nil` |
| `map_has(m, k)` | key presence |
| `map_delete(m, k)` | delete key |
| `map_keys(m)` / `map_values(m)` | key/value arrays |
| `obj_get_opt(obj, key_id)` | low-level optional field read |
| `obj_rest(...)` | internal object destructuring rest helper |
| `object_merge(a, b)` | object/Map spread merge |
| `object_put(obj, key_id, val)` | low-level field write |
| `nested_set(obj, path, val)` | low-level nested field set helper |
| `type_check(value, type_desc)` | low-level annotation check helper |

### 21.4 Conversions and Math

Type conversions:

```text
int(x)  i8(x) i16(x) i32(x) i64(x)
u8(x) u16(x) u32(x) u64(x) f32(x) f64(x)
```

Complete math function set:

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

Type rules summary:

- Unary float funcs: `f32` input returns `f32`, other numeric returns `f64`;
- Binary/ternary float funcs: any `f64` -> `f64`; else any `f32` -> `f32`; all
  integer -> `f64`;
- `abs` preserves integer type; `floor/ceil/round/trunc` integers unchanged;
  `min/max/clamp` return original selected argument type;
- `round` uses JavaScript `Math.round` (0.5 toward `+inf`, preserves `-0`);
- `frexp(x)` -> `[mantissa, exponent]`, `modf(x)` -> `[fraction, integer]`;
- `min/max/hypot/gcd/lcm` accept 0+ args; `log(x[, base])`,
  `isclose(a,b[,rel_tol[,abs_tol]])` optional args;
- `clz32`/`imul` ECMAScript ToUint32/ToInt32 semantics.

### 21.5 JSON, Regex, Encoding and Crypto

| Function | Description |
| --- | --- |
| `json_parse(s)` | parse JSON string |
| `json_stringify(v)` | serialize JSON; typed array as array |
| `md5_hex(data)` | 32-char hex; string/byte/typed array |
| `sha256_hex(data)` | SHA-256 hex string |
| `base64_encode(data)` / `base64_decode(s)` | Base64 |
| `url_encode(s)` / `url_decode(s)` | URL encoding |
| `random_bytes(n)` | n secure random bytes |
| `regex(pattern, flags)` | construct regex value |
| `regex_match(re, s)` | full-string match bool |
| `regex_search(re, s)` | anywhere match bool |
| `regex_find(re, s)` | first match string or nil |
| `regex_index(re, s)` | byte index or -1 |
| `regex_replace(re, s, repl)` | supports `g` global and `$1`/`\1` captures |
| `regex_split(re, s)` | array of strings |

### 21.6 Files, Paths, OS, Time, Processes and Network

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

Processes and pipes:

```text
proc_spawn(cmd) / proc_wait(pid) / proc_try_wait(pid) / proc_kill(pid, sig)
proc_run(program[, args][, opts_or_timeout])
proc_start(program[, args][, opts])
proc_wait_handle(handle[, timeout_ms])
proc_kill_handle(handle[, sig])
fd_read(fd[, max]) / fd_write(fd, data) / fd_close(fd)
```

`proc_run` returns `{code, stdout, stderr, timed_out}`; `proc_start` returns
handle Map with `pid/in/out/err`; options `{timeout_ms, cwd, env, stdin, args}`.
Inside async tasks `proc_wait` uses `pidfd_open` (Linux)/`EVFILT_PROC` (macOS),
`proc_run`/`proc_wait_handle` use multi-fd + child exit event state machine
reading/writing stdin/stdout/stderr without blocking other async tasks;
cancelling capture closes pipes, kills and reaps child. Non-async contexts remain
synchronous. `fork`/`exec` themselves synchronous.

Network and HTTP:

```text
tcp_listen(port) tcp_connect(port) sock_accept(fd)
sock_read(fd) sock_write(fd, s) sock_close(fd) sock_error(fd)
net_watch(fd, events) net_wait(timeout_ms) net_ready(i)
http_get(url[, timeout_ms]) http_post(url[, body][, timeout_ms])
```

`net_watch` events: `1` readable, `2` writable, `3` both, `0` unregister.
`http_get/http_post` return `{status, headers, body}`; inside async, plain HTTP
and https curl child-process fallback use event-driven waits.

### 21.7 Coroutines, Threads, Sync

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

Async scheduling notes:

- `async fn` calls auto-enter ready queue; event loop on kqueue(macOS)/epoll(Linux)
  waits for task completion, timer deadlines, fd readability/writability together;
- `await_all`/`await_any` don't auto-cancel other tasks; `await_timeout` and
  `task_cancel` cascade-cancel target child tasks and current await targets;
- Inside async tasks `sleep_ms`, `sock_*`, `tcp_connect`, plain `http_get/http_post`,
  https curl fallback, `proc_wait`, `proc_run`, `proc_wait_handle`,
  `fd_read/fd_write`, pthread waits and `mutex_lock`/`cond_wait` automatically
  suspend cooperatively; `mutex_lock_async`/`cond_wait_async` explicit aliases;
  non-async calls preserve original non-blocking/sync or OS-blocking semantics;
- Cancelling `cond_wait` in async leaves mutex released and does not reacquire;
  pthread worker itself isn't cancelled, only waiters' wait is released; later
  join/await or VM exit can reclaim it;
- Program end auto-drains remaining tasks; unobserved background task errors
  reported as uncaught throw;
- `task<T>` / `coroutine<T>` annotations; `await` unwraps to `T`.

### 21.8 Typed Array Constructors

```text
int_array, i8_array, i16_array, i32_array, i64_array
u8_array, u16_array, u32_array, u64_array
f32_array, f64_array, byte_array
uint_array, float_array, double_array
int8_array, int16_array, int32_array, int64_array
uint8_array, uint16_array, uint32_array, uint64_array
float32_array, float64_array
```

### 21.9 Raw Memory Builtins

| Function | Description |
| --- | --- |
| `raw_alloc<T>(n)` | allocate n zeroed T (`calloc` or anonymous `mmap` for >= 256 KiB), returns `raw_slice<T>`; T concrete numeric, n >= 0 |
| `raw_null<T>()` | null `raw_ptr<T>` (address 0) |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>`, no length |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + non-negative length -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(u64)` | wrap FFI/`u64` address into `raw_ptr<T>` |
| `raw_slice_from_address<T>(u64, len)` | wrap address+length into `raw_slice<T>` |
| `raw_address(raw)` | 64-bit address (`u64`) of raw_ptr/raw_slice |
| `raw_free_memory(raw)` | `free` internal address and zero this wrapper's address; does not clear aliases, caller must free once |

`raw_alloc<T>` / `raw_null<T>` / `raw_ptr_from_address<T>` /
`raw_slice_from_address<T>` require explicit `<T>`; missing/wrong type args are
compile errors. Raw supports `p[i]`, `s[i]`, `p +/- int`, `p == q`, `s == t`,
`len(s)`, `foreach (v in s)`, `seq_get`/`seq_get_opt`; raw_ptr indexing unchecked,
raw_slice bounds-checked. JIT inline fast path for `int/i8/i16/u8/u16` raw
GETIDX/SETIDX; negative/wide index, wide/float elements, `raw_free_memory`,
address/pointer ops, raw comparisons, FFI passing/error edges use shared cold
helpers with identical semantics.

## 22. Standard Library Modules

Located in `stdlib/std/`, import via `import "std/<name>"`:

| Module | Exports |
| --- | --- |
| `std/fs` | `read`, `write`, `append`, `stat`, `list`, `exists`, `remove`, `rename`, `mkdir`, `rmdir` and corresponding `*_file` names |
| `std/os` | `getenv`, `setenv`, `env`, `cwd`, `chdir`, `pid`, `platform`, `run`, `run_args`, `run_full`, `start`, `start_args`, `wait`, `kill`, `sleep`, `fd_read`, `fd_write`, `fd_close`, `proc_run`, `proc_start`, etc. |
| `std/path` | `join`, `dirname`, `basename`, `extname`, `is_absolute`, `normalize` and `path_*` aliases |
| `std/time` | `now_ms`, `now_us`, `monotonic_ms`, `sleep_ms` |
| `std/json` | `parse`, `stringify`, `json_parse`, `json_stringify` |
| `std/crypto` | `sha256_hex`, `md5_hex`, `base64_encode`, `base64_decode`, `random_bytes` |
| `std/map` | `new_map`, `set`, `get`, `has`, `remove`, `keys`, `values` |
| `std/url` | `encode`, `decode`, `url_encode`, `url_decode` |
| `std/http` | `get`, `get_timeout`, `post`, `post_timeout`, `http_get`, `http_post` |
| `std/net` | `listen`, `connect`, `accept`, `read`, `write`, `close`, `error`, `watch`, `wait`, `ready` |
| `std/kmp` | `bytes_of`, `build_prefix_bytes`, `search_bytes_from`, `search_bytes`, `count_bytes`, `prefix_function`, `search_from`, `search`, `count`, `kmp_prefix`, `kmp_search`, `kmp_count` |

## 23. CLI Options

```text
tj [options] file.tj
tj [options] -              # read source from stdin
```

| Option | Description |
| --- | --- |
| `--no-jit` | interpreter only |
| `--jit-threshold N` | JIT after N calls/loop backedges (default 64) |
| `--arg N` | integer argument, read via `arg()` |
| `--str-arg S` | string argument, read via `str_arg()` |
| `--stats` | human-readable memory/runtime report to stderr |
| `--json` | JSON stats |
| `--gc-end` | force full GC at end |
| `--dump-bytecode` | print bytecode disassembly |
| `--dump-jit` | print compiled functions and code sizes |
| `--dump-ir` | print transient compile-time SSA IR |
| `--check` | run mandatory static type check/inference and compile, don't execute |
| `--zygote SOCKET` | prewarm VM/modules then Unix socket Zygote server, fork per task |
| `--zygote-call SOCKET FN` | submit task function call to Zygote with `--arg`/`--str-arg` |
| `--cache-daemon SOCKET` | start artifact + shared JIT native-code cache daemon (two LRUs default 64 MiB each) |
| `--cache-socket SOCKET` | fetch validated mmap artifact from daemon and enable shared JIT code cache; fallback local compile/execution |
| `--cache-stats SOCKET` | query cache daemon module/JIT metrics as JSON |
| `--cache-max-bytes N` | limit cache bytes (daemon artifact/JIT blob each default 64 MiB; Phase 1 source cache default 16 MiB) |
| `--cache-dir DIR` | daemon persistent `ModuleArtifact` cache dir (0600 files, atomic rename) |
| `--cache-compile-jobs N` | concurrent daemon compile children (default 1, range 1-16; memory budget control) |
| `--cache-verify` | client forces full artifact hash recomputation (default trusts same-user local daemon; still checks header/dep stat) |
| `--compile-artifact OUT` | precompile source + imports to `ModuleArtifact` file |
| `--artifact FILE` | directly load and run precompiled artifact file |
| `--no-module-cache` | disable Phase 1 in-process source/expanded-source/path cache |
| `--help` / `--version` | help/version |

Persistent IPC client, binary protocol and cross-language examples:
[docs/ZYGOTE_IPC.md](ZYGOTE_IPC.md).
Two-level module cache (Phase 1 stat-validated source/expanded cache, Zygote
parent preload, Phase 2 artifact cache daemon/shared mmap/cascading invalidation/
metrics) and Scheme C shared JIT native code cache:
[docs/MODULE_CACHE.md](MODULE_CACHE.md).

Low-startup standalone client for shell-only agents:

```sh
tinyjit-ipc-cli SOCKET FUNCTION [--arg N]... [--str-arg S]
TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli FUNCTION [--arg N]...
```

Built by `make` or `make ipc-cli`; links no compiler/VM/JIT, implements only
Zygote IPC protocol v1, output/error/exit semantics identical to
`tj --zygote-call`.

## 24. Current Limitations and Missing Common Syntax

### 24.1 Language Limitations

- Native JIT ARM64 only (Apple Silicon verified; other archs fallback interpreter);
- Max 255 active register slots per function; 16-bit jump offsets; ordinary object
  literal fields limited by register window (~127 fields);
- Ordinary arrays fixed-length, `append` returns new array; static object fields
  fixed, dynamic keys require Map fallback/`map()`;
- Mandatory static type checking/inference always on (see 9.1.1); dynamic
  boundaries (`any`/unknown) keep runtime checks; no full Hindley-Milner generic
  syntax; unannotated params conflicting across call sites widen to dynamic `any`;
- `parallel for/foreach` parallelize parallel-safe bodies through the worker pool;
  other bodies remain single-VM sequential;
- Each fiber fixed 64 KiB native C stack; no preemptive scheduling; infinite loop
  doesn't yield automatically;
- Closure capture is snapshot-style, each closure own capture slot; no shared
  mutable upvalue across closures;
- `try/catch` cannot catch ordinary runtime errors (only explicit `throw`); no
  `finally`;
- `extern fn` ARM64 ABI only, max 8 params, cannot return C struct by value;
- `raw_ptr`/`raw_slice` underlying memory unmanaged by GC, requires manual
  `raw_free_memory`; cannot store addresses of movable GC heap objects; raw_ptr
  indexing no bounds check; double-free/dangling/wrong length caller
  responsibility;
- `asm` limited straight-line ALU subset on `x0..x17`, no memory/branch/call;
- Stdlib is not full POSIX/Node/Python-compatible library, only listed thin
  builtin wrappers.

### 24.2 Common Syntax NOT Implemented (Do Not Treat as Available)

- `const`, `var`, implicit variable declaration;
- compound assignment/increment `+=`, `-=`, `*=`, `++`, `--`;
- ternary `cond ? a : b`;
- `switch`/`case`, `do ... while`, `until`;
- `try ... finally`, catchable ordinary runtime errors;
- class `extends` inheritance, `super`, `static` members, visibility modifiers,
  interface/trait;
- template strings, single-quoted strings, multiline strings, string
  interpolation;
- hexadecimal/binary/octal integers, digit separators;
- language-level bitwise operators `& | ^ << >> ~` (use `asm`);
- user-defined operator overload, macros, generic function type parameters;
- runtime dynamic `eval` / dynamic `import(variable)` compilation;
- sharing ordinary heap objects across pthreads (use deep-copied params or
  atomic/mutex/cond handles).

When extending syntax, prioritize preserving existing value encoding, GC root
model, memory statistics and `tests/run.sh` regression semantics.
