# TinyJIT 语言教程与语法规范

> 适用范围：`tinyjit/preview_1` 当前实现。
>
> 本文分为两部分：
>
> 1. **教程**：从零开始介绍如何编写 TinyJIT 程序。
> 2. **语言规范（Spec）**：给出词法、EBNF 语法、类型规则、运行时语义、并发/FFI 边界和标准库参考。

## 目录

- [第一部分：教程](#第一部分教程)
  - [1. 第一个程序](#1-第一个程序)
  - [2. 变量、作用域与赋值](#2-变量作用域与赋值)
  - [3. 值与数值类型](#3-值与数值类型)
  - [4. 运算符与表达式](#4-运算符与表达式)
  - [5. 控制流](#5-控制流)
  - [6. 函数、Lambda 与闭包](#6-函数lambda-与闭包)
  - [7. 数组、对象、Map、字符串与解构](#7-数组对象map字符串与解构)
  - [8. Typed Arrays 与 struct array](#8-typed-arrays-与-struct-array)
  - [9. type、struct 与 class](#9-typestruct-与-class)
  - [10. 异常处理](#10-异常处理)
  - [11. 模块、命名空间与 import](#11-模块命名空间与-import)
  - [12. 正则表达式](#12-正则表达式)
  - [13. 协程、async/await、线程与并行语法](#13-协程asyncawait线程与并行语法)
  - [14. C FFI 与内嵌 ARM64 汇编](#14-c-ffi-与内嵌-arm64-汇编)
- [第二部分：完整语法规范](#第二部分完整语法规范)
  - [15. 词法规范](#15-词法规范)
  - [16. EBNF 语法](#16-ebnf-语法)
  - [17. 值与类型语义](#17-值与类型语义)
  - [18. 表达式与语句语义](#18-表达式与语句语义)
  - [19. 模块、类型、异常与运行时语义](#19-模块类型异常与运行时语义)
  - [20. 并发与 FFI 语义](#20-并发与-ffi-语义)
- [第三部分：参考手册](#第三部分参考手册)
  - [21. 内建函数参考](#21-内建函数参考)
  - [22. 标准库模块](#22-标准库模块)
  - [23. CLI 选项](#23-cli-选项)
  - [24. 当前限制与未实现的常见语法](#24-当前限制与未实现的常见语法)

# 第一部分：教程

## 1. 第一个程序

源文件使用 `.tj` 扩展名。顶层语句会自动组成程序入口。

```text
print("hello, TinyJIT");
```

运行方式：

```sh
./tj hello.tj
./tj -                  # 从 stdin 读取源码
./tj --arg 1000 app.tj  # 传整数参数，用 arg() 读取
```

一个稍完整的例子：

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

说明：

- 顶层 `fn` 的名字全局可见，支持前向调用和相互递归；
- 函数内部不能再次用 `fn name(...) { ... }` 声明命名函数，但可以用 `fn(...) { ... }` 创建匿名函数值；
- 每条 `let`、表达式、`return`、`throw`、`break`、`continue`、`yield` 语句以 `;` 结尾；
- `if`、`while`、`for`、`foreach`、块、函数声明、`class`/`struct`、`module` 本身不需要在块后加分号。

## 2. 变量、作用域与赋值

变量使用 `let` 声明。没有 `const`、`var` 或隐式变量声明。

```text
let a = 1;
let b: f64 = 2.5;   // 可选类型标注
let c;              // 未初始化时为 nil
{
  let a = 99;       // 块级作用域，允许遮蔽外层同名变量
  print(a);
}
print(a);           // 1
```

赋值使用单个 `=`：

```text
let x = 0;
x = x + 1;
let arr = [10, 20];
arr[1] = 99;
let obj = {v: 1};
obj.v = 42;
```

注意：

- 没有 `+=`、`-=`、`++`、`--` 等复合赋值/自增运算符；
- 同一作用域重复声明同名变量是编译错误；
- 局部变量、循环变量和 `catch` 变量都有块级作用域；
- 闭包捕获变量时遵循下一节和图 6 节描述的捕获槽语义。

## 3. 值与数值类型

### 3.1 基本值

| 类型 | 示例 | 说明 |
| --- | --- | --- |
| `nil` | `nil` | 空值，也是唯一和 `false` 一起被视为假的值之一 |
| `bool` | `true`, `false` | 布尔值 |
| `int` | `42`, `-7` | 默认 29-bit 有符号整数，范围 `-268435456 .. 268435455` |
| `i8` / `i16` / `i32` / `i64` | `127i8`, `9000000000i64` | 固定宽度有符号整数 |
| `u8` / `u16` / `u32` / `u64` | `255u8`, `10u64` | 固定宽度无符号整数 |
| `f32` / `f64` | `3.14f32`, `3.14` | IEEE-754 单/双精度浮点；无后缀浮点默认 `f64` |
| `string` | `"abc"` | 不可变字节串，可包含 `\0` |
| `array` | `[1, "x", true]` | 定长混合值数组 |
| `object` | `{x: 1, y: 2}` | 紧凑字段对象；键在编译期确定 |
| `map` | `map("a", 1)` | 动态键值字典，可增删任意 key |
| `function` | `fn(x) { return x; }` | 一等函数/闭包 |
| `typed array` | `byte_array(16)` | 单块连续原始数值数组 |
| `raw_ptr<T>` | `raw_null<i32>()` | 无长度裸地址句柄，元素类型 `T` 必须是具体数值类型 |
| `raw_slice<T>` | `raw_alloc<i32>(8)` | `(addr, len)` 裸内存视图；底层内存不受 GC 管理 |
| `regex` | `/^a+b$/i` | 正则值 |
| `coroutine` | `gen(3)` | 协程/任务句柄 |

`typeof(x)` 返回类型名字符串。典型结果包括：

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

用户定义的 `class`/`struct` 实例是 `object`；`map` 的 `typeof` 也是 `"object"`，但类型标注中可以使用 `map` 类型。

### 3.2 数值字面量

整数：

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

浮点：

```text
3.14
1e3
3.14f32
3f64
```

只支持十进制数字；不支持 `0x` 十六进制、`0b` 二进制、`0o` 八进制和数字分隔符 `_`。负号是一元运算符，不是字面量的一部分。

### 3.3 类型转换

显式转换函数：

```text
int(x)
i8(x) i16(x) i32(x) i64(x)
u8(x) u16(x) u32(x) u64(x)
f32(x) f64(x)
```

规则：

- 浮点转整数向零截断；
- 超出目标整数范围、NaN 或无穷大转整数会报运行时错误；
- 整数溢出、无符号下溢、整数除零/模零都是运行时错误；
- 浮点除零不报错，遵循 IEEE-754，产生 `inf`/`nan`；
- 混合数值运算会自动提升类型：同符号取较宽类型；有符号/无符号混合提升到能容纳两者的有符号类型；`u64` 与有符号整数混合运算需要显式转换。

## 4. 运算符与表达式

### 4.1 运算符

```text
+  -  *  /  %         算术
== != <  <= >  >=     比较
&& || !               逻辑运算
-                     一元负号
```

没有语言级位运算符、三元运算符 `?:` 或 `**`；位运算可以通过 `asm(...)` 进行。

### 4.2 优先级（从低到高）

| 优先级 | 运算符 | 结合性 |
| ---: | --- | --- |
| 1 | `=` | 右结合，仅支持 `ident` / `index` / `prop` 作为左值 |
| 2 | `||` | 左结合，短路，结果为 `bool` |
| 3 | `&&` | 左结合，短路，结果为 `bool` |
| 4 | `==` `!=` | 左结合 |
| 5 | `<` `<=` `>` `>=` | 左结合 |
| 6 | `+` `-` | 左结合 |
| 7 | `*` `/` `%` | 左结合 |
| 8 | 一元 `-` `!` `await` `yield` `spawn` | 右结合 |
| 9 | 调用 `f(...)`、索引 `a[i]`、属性 `a.b` | 左结合 |

### 4.3 真值与逻辑

只有 `nil` 和 `false` 为假，其他值都为真，包括 `0`、`""`、`[]`、`{}`。

```text
print(!nil, !false, !true, !0); // true true false false
print(false && (1 / 0 == 0));   // false，右侧不执行
print(true || (1 / 0 == 0));    // true，右侧不执行
```

`&&`/`||` 的结果会被规范化成 `bool`，不是返回原始操作数。

### 4.4 比较与字符串拼接

```text
print(1 == 1, "a" == "a", "ab" + "cd");
```

- `+` 对两个数值做加法，对两个字符串做拼接，其他情况报错；
- 数值比较支持不同数值类型之间的精确比较；
- 字符串按内容比较；
- 数组、对象、Map 等引用类型按身份比较；
- 浮点 NaN 不等于自身。

## 5. 控制流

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

### 5.2 while、break 与 continue

```text
let i = 0;
let total = 0;
while (i < 10) {
  i = i + 1;
  if (i % 2 == 0) {
    continue;
  }
  if (i == 9) {
    break;
  }
  total = total + i;
}
print(total);
```

### 5.3 for

经典三段式：

```text
let out = [];
for (let i = 0; i < 5; i = i + 1) {
  out = append(out, i * i);
}
print(out);
```

初始化部分可以省略或使用表达式：

```text
for (;;) {
  break;
}
```

### 5.4 foreach 与 for-in

以下写法都对应可迭代循环：

```text
foreach (let x in [10, 20, 30]) {
  print(x);
}

foreach (x in "abc") {
  print(x);              // 每次得到单字节字符串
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

`foreach` 可遍历：

- 普通数组；
- typed array；
- 字符串（按字节遍历，元素为单字节字符串）；
- Map（按内部键值顺序遍历 key）。

`seq_get(seq, i)` 对数组/typed array/字符串/Map 按索引取值。

### 5.5 parallel 循环语法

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

`parallel` 只能直接出现在 `for` / `foreach` 前面。并行安全循环体（无 break/continue/print/
外层普通变量写入；atomic 句柄和 raw memory 可共享）会被抽取为闭包，通过 pthread worker pool
作为隔离 worker-VM 任务真正并行并 join；其余循环体按确定性顺序执行。普通共享堆变量不会
跨 worker 共享。

## 6. 函数、Lambda 与闭包

### 6.1 顶层函数与递归

```text
fn add(a, b) {
  return a + b;
}

fn fact(n: int): int {
  if (n <= 1) { return 1; }
  return n * fact(n - 1);
}
```

返回值类型可以用 `: T` 或 `-> T` 标注，两者等价。

### 6.2 一等函数与 Lambda

```text
let double = fn(x) { return x * 2; };
let apply = fn(f, x) { return f(x); };

print(double(4), apply(double, 5), apply(sqrt, 16));
```

命名函数也可以作为值传递：

```text
fn add(a, b) { return a + b; }
let f = add;
print(f(2, 3));
```

### 6.3 闭包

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

当前实现的闭包语义：

- 函数值以紧凑闭包对象保存捕获槽；
- 闭包捕获创建时的值快照；
- 闭包内部对捕获变量的写回只更新该闭包自己的捕获槽；
- 不创建多个闭包共享的可变 upvalue。

### 6.4 默认参数、可变参数与参数解构

```text
fn sum(a = 1, b = 2, ...rest) {
  let total = a + b;
  foreach (v in rest) {
    total = total + v;
  }
  return total;
}

fn combine(a, [b, c] = [5, 6], ...more) {
  return a + b + c + len(more);
}

print(sum(), sum(5), sum(1, 2, 3, 4));
print(combine(1), combine(1, [2, 3], 4, 5));
```

规则：

- 默认参数只在调用方**省略**该参数时求值；显式传入 `nil` 不会被当成“省略”；
- `...rest` 必须是最后一个参数，不能有默认值；
- 参数默认值只在需要时求值；
- 参数可以写类型标注：`fn f(x: f64 = 1.0): f64 { ... }`；
- 参数解构使用 `[a, b]` 或 `{x, y}` 模式。

### 6.5 调用时的展开

```text
fn add3(a, b, c) { return a + b + c; }
let args = [10, 20, 30];
print(add3(...args));
```

调用参数支持 `...expr` spread；spread 会构造紧凑参数数组并通过动态调用路径执行。

## 7. 数组、对象、Map、字符串与解构

### 7.1 数组

```text
let a = [1, 2, 3];
let b = a;             // 引用别名
b[1] = 20;
print(a[1]);           // 20

let c = append(a, 4);  // 返回新数组，不修改 a
print(len(a), len(c));
```

普通数组是定长的；`append` 返回新数组。索引必须是整数类型，越界会报运行时错误。

### 7.2 对象字面量

```text
let x = 5;
let y = 6;
let o = {x, y, "static": true};
print(o.x, o.y, o["static"]);
```

静态对象字面量支持：

- `key: value`；
- 标识符简写 `{x, y}`；
- 字符串键 `{"static": true}`；
- 关键字作为属性名；
- 展开 `...expr`；
- 计算属性 `[expr]: value`（会触发动态 Map 表示）。

如果程序对对象使用字符串键动态访问/新增字段，或对象字面量包含计算属性，编译器会使用动态 `HJ_MAP` 表示，从而支持任意新字段：

```text
let k = "answer";
let o = {[k]: 42, name: "demo"};
o["extra"] = 7;
print(o[k], o.name, o["extra"], len(o));
```

### 7.3 Map 字典

```text
let m = map("a", 1, "b", 2);
map_set(m, "c", 3);
print(map_get(m, "a"), map_has(m, "b"), map_keys(m), map_values(m));
map_delete(m, "a");
print(len(m));
```

Map 支持：

- `map(k1, v1, k2, v2, ...)` 构造；
- `map_set/get/has/delete/keys/values`；
- `len`；
- 字符串 key 按内容比较，数值 key 按数值比较；
- 对象/Map 混合展开 `{...obj, ...map, c: 3}`。

### 7.4 解构与展开

```text
let [a, b = 20, ...rest] = [1, 2, 3, 4];
let {x, y: renamed = 9, ...other} = {x: 5, w: 7};
let [[p, q], {name, tags: [t0, ...ts]}] =
    [[1, 2], {name: "n", tags: ["a", "b", "c"]}];

let base = {a: 1, b: 2};
let merged = {...base, b: 3, c: 4};
let arr2 = [0, ...[1, 2], 3];
```

解构支持：

- 数组模式 `[a, b = default, ...rest]`；
- 对象模式 `{x, y: alias = default, ...rest}`；
- 嵌套模式；
- 函数参数模式（`fn f([a, b], {x}) { ... }`）；
- 对象/数组/调用参数的 `...spread`。

对象 rest 和展开结果仍使用紧凑对象或 Map，不引入通用 hash table。

### 7.5 字符串

字符串不可变，按字节计长，可包含 NUL：

```text
let s = "a\nb";
print(len(s), char_code(s, 0), str_slice(s, 0, 1));
print(str_find("abcabc", "bc", 0));
print(str_count("aaaa", "aa"));
print(str_replace("a-b-c", "-", ":"));
```

常用操作：`len`、`char_code`、`str_slice`、`str_find`、`str_count`、`str_replace`、`str()`、`+` 拼接、`foreach` 遍历、`seq_get` 按字节取单字符字符串。

## 8. Typed Arrays 与 struct array

### 8.1 Typed Array 构造器

Typed array 把元素按原始宽度连续存储在一个紧凑堆对象中，不逐元素分配。

| 构造器 | 元素类型 | 每元素 |
| --- | --- | ---: |
| `int_array(n[, fill])` | `int`（29-bit） | 4 B |
| `i8_array` / `i16_array` / `i32_array` / `i64_array` | 有符号整数 | 1 / 2 / 4 / 8 B |
| `u8_array` / `u16_array` / `u32_array` / `u64_array` | 无符号整数 | 1 / 2 / 4 / 8 B |
| `f32_array` / `f64_array` | IEEE-754 浮点 | 4 / 8 B |
| `byte_array(n[, fill])` | `u8` | 1 B |

别名：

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

示例：

```text
let flags = byte_array(1024);
flags[7] = 1;

let a = i32_array([1, -2, 300000000]);
let b = u8_array(4, 255);
let c = f64_array(2, 1.25);
let d = i64_array(u32_array([1, 2, 3]));

print(flags[7], len(a), a[2], c[0]);
```

构造器形式：

- 一参数 `X_array(n)`：长度 `n`，填零；
- 二参数 `X_array(n, fill)`：长度 `n`，检查并转换 `fill`；
- 参数是数组/typed array/字符串时：复制并转换元素。

读写规则：

- 读取元素按声明宽度返回相应数值类型；
- 写入做范围检查并写回原始字节；
- `append` 返回新的同类型 typed array；
- `seq_slice` 返回同类型切片；
- 支持 `foreach`、`len`、`seq_get`、`seq_get_opt`、`print`、`str`、`json_stringify`、`[...ta]` 展开；
- `typeof` 返回具体类型名，例如 `"u8_array"`、`"i32_array"`、`"f64_array"`。

### 8.2 Struct/Class 数组类型标注

```text
struct Point {
  x: int;
  y: int;
}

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

`T[]` / `[T]` 在运行时递归检查数组元素；普通数组存储对象引用，元素本身是紧凑堆对象。类型别名也支持：

```text
type Score = int;
type Scores = [Score];
type Points = struct Point[];
```

### 8.3 Raw Memory：`raw_ptr<T>` 与 `raw_slice<T>`

普通数组、typed array 和对象都在 GC 管理的紧凑堆上；GC 可以移动它们，并自动回收。
当需要把大块缓冲区交给 C、避免 GC 扫描/分配开销，或希望手动控制生命周期时，使用
**非 GC 裸内存**接口：

```text
raw_alloc<i32>(n)              // 分配并清零 n 个 T（calloc 或大块匿名 mmap），返回 raw_slice<T>
raw_null<i32>()                // 空 raw_ptr<T>
raw_ptr_of(slice)              // raw_slice<T> -> raw_ptr<T>
raw_slice_of(ptr, len)         // raw_ptr<T> + 长度 -> raw_slice<T>
raw_ptr_from_address<i32>(u64) // FFI/u64 地址 -> raw_ptr<T>
raw_slice_from_address<i32>(u64, len) // 地址 + 长度 -> raw_slice<T>
raw_address(raw)               // raw_ptr/raw_slice -> u64 地址
raw_free_memory(raw)           // 手动 free 地址并把该 wrapper 的地址清空为 0
```

两种类型：

| 类型 | 别名 | 内容 | 索引检查 | 可用操作 |
| --- | --- | --- | --- | --- |
| `raw_ptr<T>` | `raw_memory_ptr<T>` | 仅 64-bit 地址，无长度 | **不检查边界**（只检查 null/地址溢出） | `p[i]` 读写、`p +/- int`、`==`/`!=`、传 FFI `ptr`、`raw_slice_of(p, len)` |
| `raw_slice<T>` | `raw_memory_slice<T>` | 64-bit 地址 + 长度 | `s[i]` 做 `0 <= i < len` 检查，越界报运行时错误 | `s[i]` 读写、`len(s)`、`foreach`、`seq_get`/`seq_get_opt`、转 `raw_ptr_of(s)`、传 FFI `ptr` |

`raw_memory_ptr<T>` 与 `raw_memory_slice<T>` 是 `raw_ptr<T>` / `raw_slice<T>` 的
完全别名：只是类型名更直观，编译结果、运行时 wrapper（4 cells / 16 B）和性能完全一致。

元素类型 `T` 必须是具体数值类型：`int`、`i8`、`i16`、`i32`、`i64`、`u8`、`u16`、
`u32`、`u64`、`f32`、`f64`（也支持解析到这些类型的 `type` 别名）。不能是 `string`、
`array`、struct/class 或 `any`；`raw_alloc<Point>(2)` 在编译期报错。

示例：

```text
let s: raw_slice<i32> = raw_alloc<i32>(4);   // 4 个 i32，初始为 0
s[0] = 10;
s[1] = -20;
s[2] = 300000000i32;
print(len(s), s[0], s[2]);                   // 4 10 300000000

let p: raw_ptr<i32> = raw_ptr_of(s);
p[1] = 99;                                   // raw_ptr 不检查长度，调用者负责
print(s[1], p[3]);                           // 99 0

let p2: raw_ptr<i32> = p + 2;                // 按元素宽度前进：地址 + 2*4 B
print(p2[0]);                                // 300000000
print(p + 1 == p + 1, raw_address(raw_null<i32>()) == 0u64);

let tail: raw_slice<i32> = raw_slice_of(p2, 2);
print(len(tail), tail[0], tail[1]);          // 2 300000000 0

let sum = 0;
foreach (v in s) { sum = sum + v; }
print(seq_get(s, 1), seq_get_opt(s, 99));    // 99 <missing>

raw_free_memory(s);                          // 手动释放，GC 不会回收这块内存
```

内存模型与限制：

- `raw_alloc<T>(n)` 用宿主清零分配（`calloc`，或 >= 256 KiB 使用匿名 `mmap`）提供**非移动、非 GC 扫描**的内存；`raw_slice<T>` /
  `raw_ptr<T>` 值本身仍是 4 B `TjValue`，其 wrapper 位于 GC 堆中，占 4 cells（16 B：
  header、raw marker、64-bit 地址）。GC 搬迁 wrapper 时只更新引用，不改写底层 malloc
  地址，所以裸内存指针不会悬空。
- **不能把 GC 堆内对象的地址保存成 `raw_ptr`**：普通数组、typed array、字符串、对象、
  struct/class、C struct 的载荷都可能被 GC 移动或回收。`raw_ptr_of(slice)` 只接受
  `raw_alloc`/`raw_slice_from_address` 产生的裸内存视图。
- `raw_free_memory(raw)` 直接调用 `free(addr)` 并把传入 wrapper 的地址清为 0；它不知道
  其他别名（`raw_ptr_of` 得到的指针、`raw_slice_of` 得到的视图等）。调用者必须保证
  同一块内存只释放一次、释放后不再通过任何别名访问；重复释放或使用悬空指针是未定义
  行为。GC 不会自动释放 raw memory，忘记调用会泄漏。
- `raw_ptr` 的索引/指针加减只检查 null、整数索引、地址溢出；不检查分配大小。指针
  加减和索引按元素宽度缩放；`raw_slice` 的 `len`/索引检查只覆盖视图声明的长度，不能
  验证真实分配大小（例如 `raw_slice_from_address`）。
- `raw_slice` 支持 `len`、索引、`foreach`、`seq_get`/`seq_get_opt`；`raw_ptr` 没有
  长度，因此 `len(raw_ptr)` 在编译期/运行时都会报错，`foreach` 也不接受 `raw_ptr`。
  `append`、`seq_slice`、`array_concat`、`json_stringify` 明确不支持 raw memory
  （不会复制或序列化裸地址）；需要复制时在循环中逐元素读取到普通数组/typed array。
- FFI 的 `ptr` 参数与 extern struct 的 `ptr` 字段直接接受 `raw_ptr`/`raw_slice`，
  传入内部 64-bit 地址；C 返回的 `ptr` 仍是 `u64`，用
  `raw_ptr_from_address<T>(addr)` / `raw_slice_from_address<T>(addr, len)` 转成带类型
  的 raw 视图（不要与 GC 堆地址混用）。
- `Target` 不匹配会被静态类型检查拒绝：例如
  `let s: raw_slice<i32> = raw_alloc<i64>(2);` 报
  `type error: value does not match type 'raw_slice<i32>' (got 'raw_slice<i64>')`。
- `typeof` 返回 `"raw_ptr"` / `"raw_slice"`（不包含元素宽度；元素宽度由静态标注/wrapper
  marker 保存，读取元素时返回对应的 `int/i32/i64/f32/f64/...` 值）。
- JIT：`raw_slice` 的 `len()` 可走内联 header count；`int/i8/i16/u8/u16/i32/u32/f32`
  元素的 `raw_ptr`/`raw_slice` `GETIDX`/`SETIDX` 有内联 fast path（marker/kind/非负
  tag-0 索引/非空地址/`raw_slice` bounds guard + 直接 load/store，2-cell 数值对象
  内联分配）；raw_ptr/raw_slice 反馈进入 guarded loop specialization（循环头校验
  marker/kind/非空地址/length 并提升 base/len），函数入口可一次性解码 raw 参数到
  `x22/w23/w24` 供整个函数复用，`(p + off)[idx]` 可融合为直接 base+scaled-index
  访问以消除临时 raw_ptr wrapper 分配；满足条件的简单 raw 自递归函数使用 native
  fast recursive entry（参数走 `w0..w3`、已解码 base/len 走 `x22/w23`、局部值放
  native stack slot，不再为每层递归建立 VM frame；边界 guard/越界/类型错误通过
  `tj_rt_fast_deopt` 物化 VM 帧回退解释器）；`i64/u64/f64` 元素、负索引/宽索引、
  指针加减和 raw 相等比较回退共享冷路径 helper，解释器与 JIT 输出完全一致。
- 线程/进程：`pthread` 参数深拷贝时复制的是裸地址值（不复制底层内存）；跨线程访问
  raw 内存需由调用者通过 `atomic`/手动同步保证互斥与生命周期。Zygote fork 后父子
  进程拥有独立的地址空间 COW；不要把 raw 地址当作跨进程共享内存或跨进程指针。
- 类型标注：`raw_ptr<T>`、`raw_slice<T>`、`raw_memory_ptr<T>`、
  `raw_memory_slice<T>` 可用于 `let`、函数参数/返回值和 module/class 字段；裸
  `raw_ptr`/`raw_slice`（不带 `<T>`）只做 wrapper 种类检查，不检查元素宽度，需要严格
  元素类型时始终写 `<T>`。

## 9. type、struct 与 class

### 9.1 类型别名与标注

```text
type Score = int;
type ScoreList = [Score];

let s: Score = 42;
let xs: ScoreList = [1, 2, 3];
let maybe: ?Score = nil;
```

类型标注可以用于：

- `let x: T = ...`；
- 函数/lambda 参数和返回值：`fn f(x: int): int { ... }` 或 `fn f(x: int) -> int { ... }`；
- `struct`/`class` 字段；
- 参数解构、变量解构。

内建类型名：

`any`、`number`、`float`、`int`、`i8/i16/i32/i64`、`u8/u16/u32/u64`、`f32/f64`、`bool`、`string`、`array`、`object`、`map`、`function`、`task<T>`、`coroutine<T>`、`raw_ptr<T>`、`raw_slice<T>`、`nil`。

复合写法：

- `T[]`、`[T]`：数组；
- `?T`：可空；
- `array<T>`、`optional<T>`、`task<T>`、`coroutine<T>`：泛型风格标注；
  `async fn` 调用推导为 `task<T>`，`coroutine`/含 `yield` 的 `thread` 调用推导为
  `coroutine<T>`，`await` 解包为 `T`；
- `raw_ptr<T>` / `raw_memory_ptr<T>`、`raw_slice<T>` / `raw_memory_slice<T>`：
  裸内存指针/切片，元素类型 `T` 必须是具体数值类型；
- `byte_array`、`u8_array`、`i32_array`、`f64_array` 等 typed array 类型名；
- `struct Point`、`class Counter`、`M.Item` 等限定类型名。

### 9.1.1 强制静态类型检查与类型推导（始终开启）

类型检查不是可选 lint，也不是只在运行时生效：每次编译（包括 `tj --check`、
`--no-jit`、JIT 运行、IPC/Zygote 预加载）都会在解析完成后、标量替换和字节码生成之前
执行强制静态类型检查与类型推导 pass。检查失败会在编译期报
`type error: ...`，不会启动 VM。

推导规则：

- 无标注 `let`/解构变量：从初始化表达式推导；空数组元素先视为未知，后续赋值/`append`
  保持可行的动态元素类型；
- 表达式：字面量、变量、算术/比较/逻辑、索引、属性、数组/对象字面量、lambda、
  `await`/`spawn`/`yield` 都会推导出静态类型；async 函数调用类型为 `task<返回类型>`，
  coroutine/含 yield thread 为 `coroutine<返回类型>`，`await_all` 保持元素任务的结果类型；
- 函数：显式参数/返回标注直接采用；未标注参数结合默认值、调用点实参多轮迭代推导；
  未标注返回值根据所有 `return` 表达式迭代推导；相互递归/前向调用最多 6 轮不动点；
- class/struct/FFI：字段、构造器参数、method 签名、类名类型、FFI 标量与 C struct
  参数/返回值都会纳入检查；
- 模块/命名空间：模块变量、函数、class、子模块和限定类型 `M.Item[]` 均参与推导与查找。

强制检查规则：

- 显式标注必须静态兼容，并且保持运行时的精确数值种类语义：不做隐式转换或窄化，
  `let x: i32 = 1;` 会报错（普通 `1` 是 `int`），必须写 `1i32` 或 `i32(1)`；
- 赋值（变量/数组元素/对象字段/class 与 FFI 字段）必须与目标类型兼容；无标注数值
  局部变量可在重新赋值时跨数值种类拓宽（如 `let x = 0; x = i32(41) + 1i32;`），
  因为运行时允许同一槽位保存不同的数值种类；
- 函数/lambda 实参与返回值、算术/比较/`+` 拼接、整数索引、解构形状、
  class/FFI 字段缺失、未知函数/变量、非函数调用和常见 builtin 参数错误都会在
  编译期被拒绝；
- 动态边界采用渐进式策略：`any` 标注、无法确定的内部未知类型（动态对象/Map、
  OS/FFI 动态返回值、类型冲突后拓宽的未标注参数等）允许通过静态检查，但仍保留
  运行时的 `type_check`/参数与返回检查，作为动态值的最后一道防线。

示例：

```text
let x = 1;
x = "bad";             // 编译期 type error

fn twice(x: int): int { return x * 2; }
twice("bad");          // 编译期 type error

fn add(a, b) { return a + b; }
let sum = add(2, 3);   // 推导为 int
sum = "bad";           // 编译期 type error

let ok: ?int = nil;    // 可空标注接受 nil
let y: any = 1;
y = "dynamic";         // any 边界允许，运行时动态处理
```

这个 pass 的临时类型图、形状、签名和作用域都分配在编译期 arena 中，编译完成即释放，
不会增加生成的字节码、`Program` 元数据、VM 内存或运行时堆占用。

### 9.2 struct

```text
struct Point {
  x: f64;
  y: f64 = 1.5;
}

let p = Point(2.0);       // y 使用默认值 1.5
let q = new Point(2.0, 3.0);
print(p.x, p.y, q.x, q.y);
```

没有显式 `init` 时，`struct` 构造器按字段声明顺序接收位置参数；字段默认值在参数省略时生效。

字段成员：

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

规则：

- 构造方法名可以是 `init`、`constructor` 或与类名相同；
- 也可以写方法简写 `inc(by = 1) { ... }`；
- `new Name(...)` 与 `Name(...)` 都可创建实例；
- 方法通过 `this` 访问实例字段；
- 创建时确定字段/方法形状，并设置隐藏 `__class` 字段用于类型标注检查；
- 没有继承、`super`、`static`、`private`/`protected` 或运算符重载语法。

## 10. 异常处理

```text
fn risky(x) {
  if (x < 0) {
    throw "negative";
  }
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

规则：

- 语法是 `try { ... } catch (e) { ... }`，`catch` 可省略变量：`catch { ... }`；
- 没有 `finally`；
- `throw value;` 可抛出任意值；
- `return`/`break`/`continue` 离开 `try` 块时会自动弹出异常处理帧；
- 只有显式 `throw` 会被 `catch` 捕获；普通运行时错误（如整数溢出、越界、类型错误）通过 VM 运行时错误通道处理，不会被当作可恢复异常；
- 未捕获的 `throw` 报 `uncaught throw` 运行时错误。

## 11. 模块、命名空间与 import

### 11.1 module / namespace

```text
module Math {
  let base: int = 10;

  fn add(a: int, b: int = 2): int {
    return a + b + base;
  }

  fn set_base(v: int) {
    base = v;
  }

  namespace Deep {
    fn square(x: int): int { return x * x; }
  }
}

print(Math.add(1), Math.Deep.square(6));
Math.set_base(20);
print(Math.add(0));
```

`namespace` 是 `module` 的同义关键字。模块成员可以包含 `let`、`fn`、`class`、`struct`、嵌套模块；内部 `let` 成为模块对象的可变字段，函数会捕获模块对象。也支持点分声明：

```text
module A.B {
  fn f() { return 1; }
}
print(A.B.f());
```

### 11.2 import / export

支持以下静态导入形式：

```text
import "lib.tj";
import "lib.tj" as Lib;
import Lib from "lib.tj";
import * as Helpers from "sub/helper.tj";
import { add, base as b } from "lib.tj";
```

以及字面量动态形式（在编译期展开为模块值）：

```text
let lib = import("lib.tj");
let lib2 = import("sub/helper.tj");
```

导出声明使用 `export` 前缀：

```text
export fn add(a, b) { return a + b; }
export let base = 10;
export struct Pair { a: int; b: int; }
```

导入规则：

- `import` 在源文件预处理/编译阶段展开，文件、stdin 和编译 API 共用这一逻辑；
- 相对路径相对于当前源文件；stdin 相对于当前工作目录；
- 导入文件被包装为模块对象，支持嵌套导入；
- 裸包名按 `TJ_PATH` 的 `:` 分隔目录、`stdlib/`、可执行文件旁 `stdlib/` 查找；
- 字面量 `import("...")` 会返回模块对象；非字面量动态路径在编译期报错。

仓库自带标准库模块：

```text
import "std/fs" as FS;
import * as Path from "std/path";
import { join } from "std/path";
import "std/crypto" as Crypto;
```

## 12. 正则表达式

正则字面量写法：

```text
let re = /^a+b$/i;
print(regex_match(re, "AAb"));        // true
print(regex_search(/b+/, "abbb"));     // true
print(regex_find(/[0-9]+/, "x123y"));  // "123"
print(regex_index(/world/, "hello world")); // 6
print(regex_replace(/([a-z]+)([0-9]+)/g, "a1 b22", "$2:$1"));
print(regex_split(/,+/, "a,,b,c"));
```

支持 flags：

- `i`：忽略大小写；
- `g`：全局匹配/替换；
- `m`：多行。

相关 builtin：`regex(...)`、`regex_match`、`regex_search`、`regex_find`、`regex_index`、`regex_replace`、`regex_split`。实现基于 POSIX `regcomp`/`regexec`，每次调用编译并释放正则，不常驻缓存。

## 13. 协程、async/await、线程与并行语法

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

规则：

- `coroutine fn f(...) {}` 或 `coroutine f(...) {}` 声明协程；
- 调用时只创建 fiber 句柄，不立即执行函数体；
- `yield expr` 是表达式，也可以写 `yield;` 或 `let x = yield expr;`；
- `resume(c[, value])` / `send(c, value)` 恢复协程；
- `coroutine_done(c)` 查询是否结束；
- 协程当前是单线程协作式 fiber，不会抢占 CPU。

### 13.2 async / await

```text
async fn leaf(x) { return x * x; }
async fn mid(x) {
  return await leaf(x) + await leaf(x + 1);
}

let task = mid(3);
print(await task);   // 25
print(await 9);      // 9，普通值原样返回
let lam = async fn(x) { return x + 1; };
print(await lam(10));

let a = leaf(2);
let b = leaf(3);
print(await_all([a, b]));        // [4, 9]
print(await_timeout(mid(9), 100));
```

规则：

- `async fn f(...) {}` / `async f(...)` 声明 async 函数；调用立即返回任务句柄并把任务
  排入事件循环 ready queue，由调度器自动推进，而不是只靠 `await` 手动驱动；
- `await expr` 对任务句柄协作式等待至完成并返回结果；对普通值直接返回该值；等待
  pthread 句柄时在 async 任务内等待 per-VM self-pipe 完成通知（无定时轮询）；
- 被等待任务抛出的错误（包括原始 `throw` 值和运行时错误文本）会在 `await` 处重新抛出，
  可被 `try/catch` 捕获；没有观察者的后台任务错误会在事件循环 drain / 程序退出时报错；
- 任务遇到 `await`、`sleep_async`/`sleep_ms`、async socket/HTTP/fd 等待时挂起并让出
  CPU；任务体是单线程非抢占式协作调度，CPU 死循环仍会阻塞同一 VM；
- 调度器使用 kqueue（macOS）/epoll（Linux），同时跟踪 task 完成、timer deadline 和
  fd 可读/可写；无 ready task、timer、fd 可推进剩余等待任务时报 `async deadlock`；
- `async fn(...) { ... }` 可作为 lambda；async 函数也可作为 class method、module 成员
  和闭包使用；
- 顶层代码结束后会自动 drain 剩余 async/spawn 任务；`run_event_loop([timeout_ms])`
  可在中途排空事件循环并返回完成的任务数，timeout 到点会返回并保留剩余任务；
- 组合器：`await_all(tasks)` 返回全部结果数组；`await_any(tasks)`/`await_race(tasks)`
  返回最先完成者；`await_timeout(task, ms)`/`with_timeout` 超时抛出 `"await timeout"`
  并取消目标链；`task_done(task)` 查询完成；`task_cancel(task)` 取消任务并级联取消其
  子任务与当前 await 目标；`async_pending()` 返回已调度未结束任务数；`sleep_async(ms)`
  / `async_sleep(ms)` 是可等待 timer；
- `await_all` / `await_any` 不会自动取消其余任务；需要时显式调用 `task_cancel`；
- 类型标注：`task<T>` 表示 async 任务句柄，`coroutine<T>` 表示 coroutine / yield-thread
  句柄；`await` 静态结果类型为 `T`。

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

- 函数体含 `yield` 的 `thread fn` 保持协作式 fiber；
- 不含 `yield` 的 `thread fn` 自动升级为真正的 POSIX pthread；
- `spawn f(args)` 用函数值创建已调度的 fiber 任务并返回句柄；任务由事件循环自动推进，
  可用 `await` / `join` 等待结果；
- `join(task)` 等待 fiber 或 pthread 并返回结果。

### 13.4 真正的 pthread

```text
let counter = atomic(0);

pthread fn worker(n, counter) {
  let i = 0;
  while (i < n) {
    atomic_add(counter, 1);
    i = i + 1;
  }
  return n * 2;
}

let h1 = worker(500, counter);
let h2 = pthread worker(700, counter);
print(pthread_join(h1), join(h2), atomic_load(counter));
```

- `pthread fn` / `pthread f(args)` / `pthread_spawn` / `pthread_create` 使用 POSIX `pthread_create`，可真正利用多核；
- 每个 worker 有独立 VM、堆、GC 和值栈；
- 参数、闭包捕获、数组/对象等跨线程时按值深拷贝，普通堆对象不共享；
- worker 之间通过 `atomic`、`mutex`、`cond` 句柄共享同步状态；
- worker 错误在 `join`/`pthread_join` 时重新抛出。

同步 API：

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

也提供兼容别名 `pthread_mutex_*`、`pthread_cond_*`、`pthread_create`。

## 14. C FFI 与内嵌 ARM64 汇编

### 14.1 extern struct

```text
extern struct Vec {
  x: f64;
  y: f64;
}

let v = Vec(3.0, 4.0);
print(v.x, v.y);
```

`extern struct` 按 C ABI 自然对齐布局映射为原生字节对象。支持嵌套 struct 和字段读写：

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

语法变体：

```text
extern fn name(params): ReturnType from "library";
extern "library" fn name(params): ReturnType;
extern fn name(params): ReturnType;     // 默认在当前进程符号中查找
```

FFI 支持类型：`i8/i16/i32/i64/u8/u16/u32/u64/f32/f64/ptr/cstr/bool/void` 以及 extern struct 参数/嵌套 struct。常用别名包括 `int`→`i32`、`uint`→`u32`、`double`→`f64`、`float`→`f32`、`char`→`i8` 等。

`ptr` 参数/extern struct 的 `ptr` 字段可以直接传入 `raw_ptr<T>` 或 `raw_slice<T>`
（传内部 64-bit 地址，不复制内存）；也可以传 `u64`、typed-array 数据指针或 C struct
载荷。C 函数返回的 `ptr` 以 `u64` 返回，可用
`raw_ptr_from_address<T>(addr)` / `raw_slice_from_address<T>(addr, len)` 转成带类型
raw 视图，再继续索引或传回 FFI。示例：

```text
extern fn malloc(n: u64): ptr from "c";
extern fn free(p: ptr) from "c";
extern fn memset(p: ptr, c: i32, n: u64): ptr from "c";

let mem = malloc(16u64);
let bytes: raw_slice<u8> = raw_slice_from_address<u8>(mem, 16);
bytes[0] = 65;
memset(bytes, 0, 16u64);
raw_free_memory(bytes);   // 等价于只释放一次 malloc 返回的地址
```

限制：

- 当前 ARM64 原生 ABI thunk；其他架构报错；
- 最多 8 个参数；
- struct 参数按指针传给 C；
- C 函数不能直接按值返回 struct（编译期报错）；
- 库名 `"c"`/`""`/`"m"` 及 `from "path"` 通过 `dlopen`/`dlsym` 懒加载。

### 14.3 内嵌 asm

`asm("instructions", arg0, ...)` 是表达式，最多 4 个整数参数（按 `i64` 传入 `x0..x3`），执行后返回 `x0` 的 `i64` 值。

```text
let x = asm("mov x0, x0\nlsl x0, x0, #2\nadd x0, x0, x1", 10, 5);
```

支持的直通式指令子集：

- `mov xd, xm` / `mov xd, #imm`；
- `add`、`sub`；
- `mul`、`sdiv`、`udiv`；
- `and`、`orr`、`eor`；
- `lsl`、`lsr`、`asr`（立即数或寄存器）；
- `cmp`、`csel`、`cset`、`neg`、`clz`、`rbit`、`nop`。

寄存器只允许 `x0..x17`；禁止 `x18..x30`、`sp`、`xzr`。不支持内存访问、分支或任意 ARM64 指令。多行可用 `\n` 或 `;` 分隔，支持 `//` 注释。

# 第二部分：完整语法规范

## 15. 词法规范

### 15.1 空白与注释

- 空白：空格、制表符、回车、换行；
- 行注释：`// ...` 直到行尾；
- 块注释：`/* ... */`，不得嵌套。

### 15.2 标识符

```text
identifier = (letter | "_") { letter | digit | "_" }
```

关键字不能作为变量名，但可以作为属性名（`obj.if`、`{class: 1}`）以及对象字面量键。

### 15.3 关键字

```text
fn let asm if else while return for foreach in break continue
try catch throw async await coroutine yield thread pthread spawn parallel
class struct type new extern import module namespace as from export
true false nil
```

`print`、`sqrt`、`map` 等是内建函数而不是关键字。

### 15.4 字面量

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

说明：

- 无后缀整数默认 `int`（29-bit）；浮点默认 `f64`；
- 不支持十六进制/二进制/八进制整数和数字分隔符；
- 字符串不能跨行，不支持单引号字符串、模板字符串或字符串插值；
- 不支持 `<>` 等其他转义；`\xHH` 必须恰好两位十六进制；
- 正则字面量只在表达式开始位置被识别；`/` 在表达式中间可能被识别为除法。

### 15.5 标点与运算符

```text
( ) { } [ ] , ; : . ? ... ->
+ - * / % ! = == != < <= > >= && ||
```

## 16. EBNF 语法

以下 EBNF 中 `[x]` 表示可选，`{x}` 表示重复，`'x'` 是字面 token，`IDENT` / `INT` / `FLOAT` / `STRING` / `REGEX` 是词法 token。列表允许可选的尾逗号（数组、对象、调用、参数处）。

### 16.1 程序与声明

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
               | fn_modifiers IDENT fn_tail ;      (* 此分支修饰符非空 *)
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

补充：

- `extern "lib" struct` 非法；库前缀只能用于 `extern fn`；
- `extern fn` 同时使用前缀库和 `from` 后缀会报错；
- `pthread` 不能与 `async`/`coroutine`/`thread` 组合，且 pthread 函数内不能有 `yield`；
- 没有 `fn` 时，只有已经出现修饰符（`async`/`coroutine`/`thread`/`pthread`）才允许直接跟函数名，例如 `coroutine gen(n) { ... }`。

### 16.2 import 语法

```ebnf
import_decl    = "import" STRING [ "as" IDENT ] ";"
               | "import" IDENT "from" STRING ";"
               | "import" "*" "as" IDENT "from" STRING ";"
               | "import" "{" import_name { "," import_name } "}"
                   "from" STRING ";" ;
import_name    = IDENT [ "as" IDENT ] ;
```

动态形式在表达式位置作为普通调用解析：

```ebnf
dynamic_import = "import" "(" STRING ")" ;
```

它们是编译期展开的特殊形式；路径必须是字符串字面量。

### 16.3 语句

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

`for`/`foreach` 的 scope 和 `break`/`continue` 与普通循环一致；`parallel` 只能修饰循环。

### 16.4 表达式

```ebnf
expr           = assign ;
assign         = or_expr [ "=" assign ] ;       (* 左值仅限 ident/index/prop *)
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
array_item     = "..." expr | expr ;

object_literal = "{" [ object_item { "," object_item } [ "," ] ] "}" ;
object_item    = "..." expr
               | "[" expr "]" ":" expr
               | property_name ":" expr
               | IDENT ;

property_name  = IDENT | STRING | keyword ;
```

说明：

- `IDENT` 在函数调用位置会被优化为命名调用，其他表达式被优化为函数值调用；
- `yield` 后的表达式消耗整个 `expr`，例如 `yield i * 10` 表示 yield `(i * 10)`；
- `await` 和 `spawn` 是右结合的 unary 运算符；
- `pthread` / `thread` 后面可以跟 lambda，也可以跟调用表达式（例如 `pthread worker(10)`）；
- 没有三元 `?:`、`new` 之外的 `new` 语法、位运算符、复合赋值、`++/--`。

### 16.5 模式与类型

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

说明：

- array pattern 的 `...rest` 必须最后；object pattern 的 `...rest` 也必须最后；
- `[T]` 与 `T[]` 等价；`?T` 表示可空；
- `array<T>`、`optional<T>`、`task<T>`、`coroutine<T>` 是内建泛型风格类型写法
  （`coroutine` 作为类型关键字也可直接跟 `<T>`）；其他名字按类型名/类名解析；
- `raw_ptr<T>` / `raw_slice<T>`（及 `raw_memory_ptr<T>` / `raw_memory_slice<T>`）
  同样使用 `<T>` 泛型写法，且 `T` 限制为具体数值类型；
- 类型标注写成 `let x: T`、`fn f(x: T): R` 或 `fn f(x: T) -> R`，以及 class/struct 字段。

## 17. 值与类型语义

### 17.1 运行时值布局

所有语言值是 32-bit `TjValue`：

- tag 0：内联 29-bit 有符号 `int`；
- tag 1：`nil`、`false`、`true`（内部还有 `missing` 哨兵）；
- tag 2：指向紧凑堆对象的 cell 偏移（字符串、数组、对象、Map、闭包、wide number、typed array、regex、fiber、C struct）；
- tag 3：内联 4-bit 子类型 + 8/16-bit 小整数（`i8/i16/u8/u16`）。

数值类型：

| 类型 | 范围/精度 | 存储 |
| --- | --- | --- |
| `int` | `-268435456 .. 268435455` | tag 0 内联 |
| `i8` / `i16` | 8/16-bit 有符号 | tag 3 内联 |
| `u8` / `u16` | 8/16-bit 无符号 | tag 3 内联 |
| `i32` / `u32` | 32-bit | 堆 2 cell（8 B） |
| `i64` / `u64` | 64-bit | 堆 3 cell（12 B） |
| `f32` / `f64` | IEEE-754 单/双精度 | 堆 2/3 cell（8/12 B） |

### 17.2 数值运算

- 整数加、减、乘、除、模按宽度提升后计算；结果超出目标类型范围报运行时错误；
- 无符号整数下溢报错；整数除零/模零报错；
- 整数 `/` 向零截断，`%` 符号跟随被除数；
- 浮点运算遵循 IEEE-754；`f32` 与 `f32` 运算保持 `f32`，只要有一个操作数是 `f64` 就提升为 `f64`；
- 浮点除零产生 `inf`/`nan`；浮点 `%` 使用 `fmod`；
- 一元 `-` 对整数检查范围；对浮点保留 IEEE 符号规则。

### 17.3 真值

`tj_is_falsey(v)` 仅当 `v == nil || v == false`。其余值都为真，包括数值 0、空字符串、空数组、空对象。

`!x` 返回 `bool`。`&&` / `||` 短路求值，最终结果规范化为 `bool`（不是 JS 的原始值透传）。

### 17.4 `typeof`

主要返回值：

```text
"nil" "bool" "int" "i8" "i16" "i32" "i64"
"u8" "u16" "u32" "u64" "f32" "f64"
"string" "array" "object" "function" "regex" "coroutine"
"int_array"
"u8_array" "i8_array" "i16_array" "i32_array" "i64_array"
"u16_array" "u32_array" "u64_array" "f32_array" "f64_array"
"struct"（extern C struct）
```

`map` 值的 `typeof` 为 `"object"`；类型标注中可以用 `map` 明确要求动态 Map。

## 18. 表达式与语句语义

### 18.1 变量与作用域

- 块 `{ ... }` 创建词法作用域，允许遮蔽外层变量；
- 同一作用域重复声明报编译错误；
- `let x;` 初始化为 `nil`；
- 顶层语句自动组成入口函数，顶层 `fn` 前向可见并支持递归；
- 函数/类型/class 声明位于顶层或 `module`/`namespace` 内部；普通函数体内部用 lambda 创建函数值。

### 18.2 闭包捕获

闭包对象保存捕获变量的槽位。当前实现采用快照式捕获：创建闭包时复制捕获值；闭包内写回只修改该闭包自己的捕获槽，多个闭包之间不共享可变 upvalue。需要跨调用共享可变状态时，使用数组、对象、Map 或模块对象字段。

### 18.3 函数调用

- 用户函数声明固定参数个数、最小参数个数和 `variadic` 标记；
- 省略参数在函数入口用内部 `TJ_MISSING` 标记，默认值只在缺失时求值；
- 显式传 `nil` 不触发默认值；
- 参数不足/过多报错，错误消息区分固定参数和默认参数区间；
- `...rest` 收集额外实参为数组；
- 实参带 spread 或函数值是动态值时走动态调用路径；
- 函数可递归调用，返回未指定值时返回 `nil`。

### 18.4 数组、字符串与索引

- 普通 `array` 定长，元素是 4 B `TjValue`；`append` 返回新数组；
- 索引必须是整数类型，负数/越界报运行时错误；
- 字符串不可变，按字节索引；`seq_get`/`foreach` 返回单字节字符串；
- `seq_get_opt` 越界返回内部 `missing` 哨兵（可用于解构默认值分支）；
- typed array 读写做元素范围检查和数值转换。

### 18.5 对象与 Map

- 纯静态对象使用定长 `HJ_OBJECT`，字段键是编译期 key id；
- 包含计算属性或使用动态字符串键访问/新增时，对象降级为 `HJ_MAP`；
- `map(...)` 始终是动态键值 Map；
- Map 的字符串 key 按内容比较，数值 key 按数值比较；
- 对象/Map 展开混合时自动构造 Map；
- `len(array/string/typed array/object/map)` 分别返回长度/元素数/字段数/键值对数。

### 18.6 循环

- `while (cond)` 在条件为真时重复执行；
- `for (init; cond; update)` 依次执行 init、每轮 cond/update/body；
- `for`/`foreach x in iterable` 按 `len` + `seq_get` 顺序遍历；
- `break` 跳出最近循环，`continue` 进入最近循环的下一轮（`for` 会执行 update）；
- 循环变量与循环体拥有块作用域；
- `parallel` 循环对安全循环体真正并行，其余回退确定性顺序执行，并保留 parallel 标记。

### 18.7 赋值

只有 `=`，且左值只能是标识符、索引表达式或属性表达式。数组索引赋值修改元素，对象属性赋值要求字段存在；动态对象/Map 可新增键。`let` 绑定不可被同名再声明覆盖，但变量值可以通过 `=` 重新赋值。

## 19. 模块、类型、异常与运行时语义

### 19.1 类型声明与检查

- `type Name = Type;` 是编译期别名，运行时无独立堆对象；
- 每个程序在编译期先通过始终开启的强制静态类型检查/推导 pass（见 9.1.1）：
  `let`、函数参数、返回值、class/struct 字段、数组元素、对象字段、函数调用和
  常见 builtin 都会被静态验证；`--check` 同样执行该检查；
- 动态边界（`any`、未知动态类型、动态对象/Map、动态 FFI/OS 返回值等）在运行时
  继续由类型标注检查和函数入口/返回检查兜底；
- `let`、函数参数、返回值、class/struct 字段的显式类型标注在运行时仍做精确检查；
- `T[]`/`[T]` 对数组元素递归检查；
- `?T` 允许 `nil`，其他值按 `T` 检查；
- 用户 class/struct 实例带隐藏 `__class` 字段，用类名匹配；
- 检查失败报 `type error: value does not match type ...`。

### 19.2 struct 与 class

- `struct` 默认构造器按字段顺序接收位置参数；字段默认值在参数缺失时使用；
- `class` 构造器由 `init`、`constructor` 或同名方法定义；无构造器时零参数；
- `new Name(...)` 与 `Name(...)` 等价；
- 方法名和字段名一起存入实例形状；
- 没有继承、静态成员、可见性修饰符、析构器或多重继承语法；
- `this` 在构造器/方法内部可用。

### 19.3 异常

- `try block catch [(e)] block`，catch 必须存在；
- 捕获变量可省略：`catch { ... }`；
- `throw expr;` 抛出任意值；
- `return`/`break`/`continue` 离开 `try` 时自动关闭 handler；
- 普通运行时错误通过 VM `vm_fail` 报错并终止程序，不进入 `catch`；
- 未捕获显式 throw 报 `uncaught throw`。

### 19.4 模块与导入

- `module Name { ... }` / `namespace Name { ... }` 构造运行时模块对象；
- 模块内 `let` 是可变对象字段，模块内函数捕获该模块对象；
- `module A.B { ... }` 等价嵌套模块 `A.B`；
- `import` 是编译器预处理阶段展开，导入文件形成模块对象；
- `import "x" as M`、`import M from "x"`、`import * as M from "x"`、`import {a as b} from "x"` 都绑定模块/命名成员；
- 字面量 `import("x")` 返回模块值；非字面量动态导入在编译期报错。

### 19.5 JIT、内存与 GC 语义

- 解释器覆盖全部语法；ARM64 JIT 对热点函数/循环编译，支持 OSR 和类型反馈；
- JIT 在语义上必须与解释器一致：失败 guard 会 deopt 到解释器继续执行；
- 省略编译/解释器细节时，语言可见的对象身份、闭包快照、数值溢出、边界检查、异常处理语义保持一致；
- 所有值仍是 4 B 槽；普通数组/对象/字符串/Map/闭包使用紧凑 packed heap；
- GC 是非移动 mark-sweep + 碎片整理/年轻代策略；闭包捕获、fiber 栈、模块对象、根栈均作为 GC 根；
- `raw_ptr<T>` / `raw_slice<T>` 的 wrapper 在 GC 堆中占 4 cells（16 B），地址字段按
  普通整数存储、不参与 GC 扫描；底层 `raw_alloc` 内存来自宿主（`calloc`/大块匿名 `mmap`），GC 不移动、
  不扫描、不自动回收；`raw_free_memory` 必须由调用者手动调用且不能重复释放；
- 含 `yield`/`try` 等动态特性导致 JIT 翻译失败时自动回退解释器，不改变语言结果；
- `parallel for/foreach` 对安全循环体通过隔离 VM 的 pthread worker pool 真正并行；
  不安全循环体保持确定性顺序执行。

## 20. 并发与 FFI 语义

### 20.1 协程/async/线程语义

| 构造 | 执行模型 | 驱动方式 |
| --- | --- | --- |
| `coroutine fn` / `coroutine name` | 单线程协作 fiber | `resume`/`send`/`await` |
| `async fn` | 单线程事件循环 task | 自动调度；`await`/组合器等待 |
| 含 `yield` 的 `thread fn` | 单线程协作 fiber | `resume`/`join`/`await` |
| 无 `yield` 的 `thread fn` | 真正的 POSIX pthread | `join`/`pthread_join` |
| `spawn f(args)` | 单线程事件循环 fiber | 自动调度；`await`/`join` |
| `pthread fn` / `pthread` 调用 / `pthread_spawn` | 真正的 POSIX pthread | `join`/`pthread_join` |

协作式 fiber：

- 每个 fiber 有独立值栈、异常 handler 栈和 64 KiB 原生 C 栈；
- 只有显式 `yield`/`await`/timer/fd wait/`resume` 等挂起点才会让出 CPU；
- async 任务由 kqueue/epoll 事件循环自动驱动，支持 task/timer/fd 等待和取消/超时；
  任务错误在 `await` 处重抛，未观察错误在 drain 结束时报告；
- 不可到达的 fiber 可由 GC 回收其资源；完成后的句柄保留结果元数据，其 64 KiB C 栈和
  值栈在完成返回时立即释放。

真实 pthread：

- 每个 worker 独立 VM、堆、GC、值栈和函数元数据；
- 参数和返回值深拷贝，普通堆对象不共享；
- 通过 `atomic`/`mutex`/`cond` 句柄跨线程通信；
- worker 内的未捕获错误在父线程 join 时抛出；
- async task 中等待 pthread 用 per-VM 懒创建 self-pipe 通知完成，不用定时轮询；
  async task 中 `mutex_lock`/`cond_wait` 也自动进入协作式等待队列，由 unlock/signal
  唤醒，不阻塞主 VM 事件循环；取消等待中的 pthread 只解除等待，不杀死 OS 线程。

### 20.2 FFI 与 asm 语义

- `extern struct` 的布局按 C ABI 自然对齐；嵌套 extern struct 按内联字段布局；
- `extern fn` 按 C ABI 调用；`cstr` 返回值自动转字符串；`ptr` 可与 `u64`、typed-array 数据指针、C struct 载荷、`raw_ptr<T>`/`raw_slice<T>` 互传；
- 库加载是懒加载并缓存符号；`"c"`/`""` 查当前进程，`"m"` 查 libm；
- `extern fn` 参数/返回值不支持 C struct by-value 返回，限制最多 8 个参数；
- `asm` 片段在 JIT 中直接内联发出，在解释器中使用同一子集模拟执行；只能使用 `x0..x17` 和列出的直通 ALU 指令，不能访问内存/分支/调用。

# 第三部分：参考手册

## 21. 内建函数参考

### 21.1 核心与 I/O

| 函数 | 说明 |
| --- | --- |
| `print(...)` | 空格分隔打印任意数量值，递归打印容器 |
| `len(x)` | 字符串字节数、数组/typed array/`raw_slice` 长度、对象字段数、Map 键值数 |
| `append(arr, v)` | 返回追加元素的新数组/typed array，不修改原值 |
| `typeof(x)` | 返回类型名字符串 |
| `str(x)` | 标量转字符串；容器返回占位描述 |
| `assert(cond)` | 条件不满足时触发运行时错误 |
| `array(n, fill)` | 创建长度 n、全部填充 fill 的普通数组 |
| `arg([i])` | 读取 `--arg` 传入的第 i 个整数；不存在为 `nil` |
| `str_arg([i])` | 读取 `--str-arg` 传入的第 i 个字符串；不存在为 `nil` |
| `random([n])` | 无参数返回 `[0,1)` f64；传 n 返回 `[0,n)` int |

### 21.2 字符串与序列

| 函数 | 说明 |
| --- | --- |
| `char_code(s, i)` | 返回第 i 字节 0..255，越界返回 -1 |
| `str_slice(s, start, count)` | 字节切片返回新字符串 |
| `str_find(s, needle, start)` | 查找子串返回字节下标或 -1 |
| `str_count(s, needle)` | 统计重叠出现次数（空 needle 返回 0） |
| `str_replace(s, from, to)` | 非重叠全局替换 |
| `seq_get(seq, i)` | 数组/typed array/`raw_slice`/`raw_ptr`/字符串/Map 按索引取元素 |
| `seq_get_opt(seq, i)` | 越界返回内部 missing 哨兵 |
| `seq_slice(seq, start)` | 序列切片 |
| `array_concat(a, b)` | 连接数组/typed array |
| `seq_get` 等 | 也支持 typed array 与 Map（Map 取 key） |

### 21.3 动态对象/Map

| 函数 | 说明 |
| --- | --- |
| `map(...)` | 创建动态 Map，参数为 `key, value` 对 |
| `map_set(m, k, v)` | 设置/新增键 |
| `map_get(m, k)` | 读取键；不存在时返回 `nil` |
| `map_has(m, k)` | 是否存在键 |
| `map_delete(m, k)` | 删除键 |
| `map_keys(m)` / `map_values(m)` | 返回键/值数组 |
| `obj_get_opt(obj, key_id)` | 低层按 key id 读可选字段 |
| `obj_rest(...)` | 对象解构剩余字段的内部 helper |
| `object_merge(a, b)` | 对象/Map 展开合并 |
| `object_put(obj, key_id, val)` | 低层对象字段写入 |
| `nested_set(obj, path, val)` | 低层嵌套字段设置 helper |
| `type_check(value, type_desc)` | 低层类型标注检查 helper |

### 21.4 类型转换与数学

类型转换：

```text
int(x)  i8(x) i16(x) i32(x) i64(x)
u8(x) u16(x) u32(x) u64(x) f32(x) f64(x)
```

数学函数完整集合：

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

数学函数类型规则摘要：

- 单参数浮点函数输入 `f32` 返回 `f32`，其他数值输入返回 `f64`；
- 二元/三元浮点函数只要存在 `f64` 返回 `f64`，否则存在 `f32` 返回 `f32`，全整数返回 `f64`；
- `abs` 保持整数类型；`floor/ceil/round/trunc` 对整数原样返回；`min/max/clamp` 返回选中参数原始类型；
- `round` 使用 JavaScript `Math.round` 语义（0.5 向 `+∞`，保留 `-0`）；
- `frexp(x)` 返回 `[mantissa, exponent]`，`modf(x)` 返回 `[fraction, integer]`；
- `min/max/hypot/gcd/lcm` 支持 0 个或多个参数；`log(x[, base])`、`isclose(a,b[,rel_tol[,abs_tol]])` 支持可选参数；
- `clz32`/`imul` 使用 ECMAScript ToUint32/ToInt32 语义。

### 21.5 JSON、正则、编码与加密

| 函数 | 说明 |
| --- | --- |
| `json_parse(s)` | 解析 JSON 字符串 |
| `json_stringify(v)` | 序列化 JSON；typed array 输出数组 |
| `md5_hex(data)` | 返回 32 位 hex 字符串；支持字符串/byte/typed array |
| `sha256_hex(data)` | 返回 SHA-256 hex 字符串 |
| `base64_encode(data)` / `base64_decode(s)` | Base64 |
| `url_encode(s)` / `url_decode(s)` | URL 编解码 |
| `random_bytes(n)` | 返回 n 字节安全随机数据 |
| `regex(pattern, flags)` | 构造正则值（通常直接用正则字面量） |
| `regex_match(re, s)` | 整串匹配，返回 bool |
| `regex_search(re, s)` | 任意位置查找，返回 bool |
| `regex_find(re, s)` | 返回首个匹配字符串或 nil |
| `regex_index(re, s)` | 返回字节下标或 -1 |
| `regex_replace(re, s, repl)` | 支持 `g` 全局和 `$1`/`\1` 捕获组 |
| `regex_split(re, s)` | 返回字符串数组 |

### 21.6 文件、路径、OS、时间、进程与网络

文件系统：

```text
read_file(path)
write_file(path, data)
append_file(path, data)
file_stat(path)       // {size, mode, mtime, is_dir, is_file, uid}
list_dir(path)
path_exists(path)
remove_file(path)
rename_file(src, dst)
make_dir(path)
remove_dir(path)
```

路径：

```text
path_join(...)
path_dirname(path)
path_basename(path)
path_extname(path)
path_is_abs(path)
path_normalize(path)
```

环境、目录与时间：

```text
env_get(name) env_set(name, value) env_all()
getcwd() chdir(path) getpid() platform()
now_ms() now_us() monotonic_ms() sleep_ms(ms)
```

子进程与管道：

```text
proc_spawn(cmd) / proc_wait(pid) / proc_try_wait(pid) / proc_kill(pid, sig)
proc_run(program[, args][, opts_or_timeout])
proc_start(program[, args][, opts])
proc_wait_handle(handle[, timeout_ms])
proc_kill_handle(handle[, sig])
fd_read(fd[, max]) / fd_write(fd, data) / fd_close(fd)
```

`proc_run` 返回 `{code, stdout, stderr, timed_out}`；`proc_start` 返回含 `pid/in/out/err` 的 handle Map；options 支持 `{timeout_ms, cwd, env, stdin, args}`。
async task 中 `proc_wait` 使用 `pidfd_open`（Linux）/`EVFILT_PROC`（macOS）等待退出，
`proc_run`/`proc_wait_handle` 使用多 fd + 子进程退出事件的状态机，同时读写 stdin/
stdout/stderr，不阻塞其他 async 任务；取消捕获会关闭 pipe、终止并回收 child。
非 async 上下文保持同步捕获语义。`fork`/`exec` 本身仍是同步调用。

网络与 HTTP：

```text
tcp_listen(port)
tcp_connect(port)
sock_accept(fd)
sock_read(fd)
sock_write(fd, s)
sock_close(fd)
sock_error(fd)
net_watch(fd, events)
net_wait(timeout_ms)
net_ready(i)
http_get(url[, timeout_ms])
http_post(url[, body][, timeout_ms])
```

`net_watch` events：`1` 可读、`2` 可写、`3` 两者、`0` 注销。`http_get/http_post` 返回 `{status, headers, body}`；async task 内明文 HTTP 和 https curl 子进程回退都走事件驱动等待。

### 21.7 协程、线程与同步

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

async 调度说明：

- `async fn` 调用自动进入 ready queue；事件循环在 kqueue（macOS）/epoll（Linux）
  上统一等待 task 完成、timer deadline 和 fd 可读/可写；
- `await_all` / `await_any` 不自动取消其余任务；`await_timeout` 与 `task_cancel`
  会级联取消目标任务的子任务和当前 await 目标；
- async task 内的 `sleep_ms`、`sock_*`、`tcp_connect`、明文 `http_get/http_post`、
  https curl 回退、`proc_wait`、`proc_run`、`proc_wait_handle`、`fd_read/fd_write`、
  pthread 等待以及 `mutex_lock`/`cond_wait` 会自动合作式挂起；`mutex_lock_async` /
  `cond_wait_async` 是显式别名，非 async 调用保持原有非阻塞/同步或 OS 阻塞语义；
- async task 取消 `cond_wait` 时 mutex 已释放且不会自动重新持有；pthread worker 本身
  不会被取消，只解除等待者的等待，之后仍可 `join`/`await` 或在 VM 退出时回收；
- 程序结束前自动 drain 剩余任务；未观察的后台任务错误会作为 uncaught throw 报出；
- `task<T>` / `coroutine<T>` 可作为类型标注，`await` 解包为 `T`。

### 21.8 Typed Array 构造器

```text
int_array, i8_array, i16_array, i32_array, i64_array
u8_array, u16_array, u32_array, u64_array
f32_array, f64_array, byte_array
uint_array, float_array, double_array
int8_array, int16_array, int32_array, int64_array
uint8_array, uint16_array, uint32_array, uint64_array
float32_array, float64_array
```

### 21.9 Raw Memory 内建函数

| 函数 | 说明 |
| --- | --- |
| `raw_alloc<T>(n)` | 分配并清零 `n` 个 `T`（`calloc`，或 >= 256 KiB 使用匿名 `mmap`），返回 `raw_slice<T>`；`T` 必须是具体数值类型，`n >= 0` |
| `raw_null<T>()` | 返回空 `raw_ptr<T>`（地址 0） |
| `raw_ptr_of(slice)` | `raw_slice<T>` -> `raw_ptr<T>`，无长度 |
| `raw_slice_of(ptr, len)` | `raw_ptr<T>` + 非负长度 -> `raw_slice<T>` |
| `raw_ptr_from_address<T>(u64)` | 把 FFI/`u64` 地址包装成 `raw_ptr<T>` |
| `raw_slice_from_address<T>(u64, len)` | 把地址 + 长度包装成 `raw_slice<T>` |
| `raw_address(raw)` | 返回 `raw_ptr`/`raw_slice` 的 64-bit 地址（`u64`） |
| `raw_free_memory(raw)` | `free` 内部地址并把该 wrapper 的地址清 0；不清理其他别名，必须保证只释放一次 |

`raw_alloc<T>` / `raw_null<T>` / `raw_ptr_from_address<T>` / `raw_slice_from_address<T>`
要求显式写出 `<T>`；缺少类型参数、`T` 非具体数值类型或参数数量错误会在编译期报错。
`raw_ptr`/`raw_slice` 支持 `p[i]`、`s[i]`、`p +/- int`、`p == q`、`s == t`、`len(s)`、
`foreach (v in s)`、`seq_get`/`seq_get_opt`；`raw_ptr` 索引不检查长度，`raw_slice` 索引
做 bounds check。JIT 为 `int/i8/i16/u8/u16` 的 raw `GETIDX`/`SETIDX` 生成内联 fast
path；负索引/宽索引、宽整数/浮点元素、`raw_free_memory`、地址/指针运算、raw 比较、
FFI 传参和错误边回退共享 cold helper，语义与解释器一致。

## 22. 标准库模块

标准库位于 `stdlib/std/`，通过 `import "std/<name>"` 导入：

| 模块 | 导出内容 |
| --- | --- |
| `std/fs` | `read`, `write`, `append`, `stat`, `list`, `exists`, `remove`, `rename`, `mkdir`, `rmdir` 以及对应 `*_file` 名称 |
| `std/os` | `getenv`, `setenv`, `env`, `cwd`, `chdir`, `pid`, `platform`, `run`, `run_args`, `run_full`, `start`, `start_args`, `wait`, `kill`, `sleep`, `fd_read`, `fd_write`, `fd_close`, `proc_run`, `proc_start` 等 |
| `std/path` | `join`, `dirname`, `basename`, `extname`, `is_absolute`, `normalize` 及 `path_*` 别名 |
| `std/time` | `now_ms`, `now_us`, `monotonic_ms`, `sleep_ms` |
| `std/json` | `parse`, `stringify`, `json_parse`, `json_stringify` |
| `std/crypto` | `sha256_hex`, `md5_hex`, `base64_encode`, `base64_decode`, `random_bytes` |
| `std/map` | `new_map`, `set`, `get`, `has`, `remove`, `keys`, `values` |
| `std/url` | `encode`, `decode`, `url_encode`, `url_decode` |
| `std/http` | `get`, `get_timeout`, `post`, `post_timeout`, `http_get`, `http_post` |
| `std/net` | `listen`, `connect`, `accept`, `read`, `write`, `close`, `error`, `watch`, `wait`, `ready` |
| `std/kmp` | `bytes_of`, `build_prefix_bytes`, `search_bytes_from`, `search_bytes`, `count_bytes`, `prefix_function`, `search_from`, `search`, `count`, `kmp_prefix`, `kmp_search`, `kmp_count` |

## 23. CLI 选项

```text
tj [options] file.tj
tj [options] -              # 从 stdin 读取
```

| 选项 | 说明 |
| --- | --- |
| `--no-jit` | 只运行字节码解释器 |
| `--jit-threshold N` | 达到 N 次调用/循环回边后触发 JIT 编译（默认 64） |
| `--arg N` | 传入整数参数，`arg()` 读取 |
| `--str-arg S` | 传入字符串参数，`str_arg()` 读取 |
| `--stats` | 输出可读内存/运行时统计到 stderr |
| `--json` | 输出 JSON 统计 |
| `--gc-end` | 结束时强制完整 GC |
| `--dump-bytecode` | 打印字节码反汇编 |
| `--dump-jit` | 打印已编译函数和代码大小 |
| `--dump-ir` | 打印编译期瞬态 SSA IR |
| `--check` | 执行强制静态类型检查/推导并编译，不执行 |
| `--zygote SOCKET` | 预热 VM/公共模块后启动 Unix socket Zygote 服务，每个任务 fork 子进程 |
| `--zygote-call SOCKET FN` | 向 Zygote 服务提交任务函数调用，配合 `--arg`/`--str-arg` 传参 |
| `--cache-daemon SOCKET` | 启动 artifact + 共享 JIT native code cache daemon（两个 LRU 各默认 64 MiB） |
| `--cache-socket SOCKET` | 从 daemon 获取校验后的 mmap artifact，并启用共享 JIT native code cache；失败时回退本地编译/执行 |
| `--cache-stats SOCKET` | 查询 cache daemon 的 module 与 JIT 指标并输出 JSON |
| `--cache-max-bytes N` | 限制缓存字节数（daemon artifact / JIT blob 各默认 64 MiB；Phase 1 源缓存默认 16 MiB） |
| `--cache-dir DIR` | daemon 持久化 `ModuleArtifact` 缓存目录（0600 文件、原子 rename） |
| `--cache-compile-jobs N` | daemon 同时运行的编译子进程数（默认 1，范围 1–16；用于内存预算控制） |
| `--cache-verify` | 客户端强制完整重算 artifact hash（默认信任同用户本地 daemon；仍校验 header/依赖 stat） |
| `--compile-artifact OUT` | 将源文件及其 import 预编译为 `ModuleArtifact` 文件 |
| `--artifact FILE` | 直接加载并运行预编译 artifact 文件 |
| `--no-module-cache` | 关闭 Phase 1 进程内源文件/展开源码/路径解析缓存 |
| `--help` / `--version` | 帮助/版本 |

Zygote 的常驻 IPC 客户端用法、二进制协议和跨语言实现示例见
[docs/ZYGOTE_IPC.md](ZYGOTE_IPC.md)。

`import` 的两级模块缓存（Phase 1 stat-validated 源/展开缓存、Zygote 父进程预加载、
Phase 2 artifact cache daemon / 共享 mmap / 依赖级联失效 / 指标）以及 Scheme C
共享 JIT native code cache 见 [docs/MODULE_CACHE.md](MODULE_CACHE.md)。

面向 shell-only agent 的低启动延迟独立客户端：

```sh
tinyjit-ipc-cli SOCKET FUNCTION [--arg N]... [--str-arg S]
TINYJIT_SOCKET=SOCKET tinyjit-ipc-cli FUNCTION [--arg N]...
```

它由 `make` 或 `make ipc-cli` 构建，不链接编译器/VM/JIT，仅实现 Zygote IPC
协议 v1，输出、错误与退出码语义与 `tj --zygote-call` 一致。

## 24. 当前限制与未实现的常见语法

### 24.1 语言限制

- 原生 JIT 仅实现 ARM64（Apple Silicon 验证；其他架构回退解释器）；
- 每个函数最多 255 个活跃寄存器槽；跳转偏移为 16-bit；普通对象字面量字段受寄存器窗口限制（约 127 字段）；
- 普通数组定长，`append` 返回新数组；对象静态字段定长，需要任意动态 key 时使用对象 Map 降级或 `map()`；
- 强制静态类型检查/类型推导始终开启（见 9.1.1）；动态边界（`any`/未知类型）仍保留
  运行时检查，不提供完整 Hindley-Milner 泛型语法；未标注参数在调用点类型冲突时
  自动拓宽为动态 `any`；
- `parallel for/foreach` 对安全循环体通过 pthread worker pool 真正并行，其余回退单 VM
  确定性顺序执行；
- 每个 fiber 固定 64 KiB 原生 C 栈；没有抢占式调度；死循环不会自动让出；
- 闭包捕获是快照式、每个闭包独立捕获槽，不提供跨闭包共享可变 upvalue；
- `try/catch` 不能捕获普通运行时错误（只捕获显式 `throw`）；无 `finally`；
- `extern fn` 仅 ARM64 ABI、最多 8 参数、不能按值返回 C struct；
- `raw_ptr<T>` / `raw_slice<T>` 的底层内存不受 GC 管理，需要手动 `raw_free_memory`；
  不能把可能被 GC 移动的 GC 堆对象地址保存为 raw 指针；`raw_ptr` 索引不做边界检查，
  重复释放/悬空指针/错误长度由调用者负责；
- `asm` 只支持 `x0..x17` 的有限直通 ALU 指令子集，不支持内存访问/分支/调用；
- 标准库不是完整 POSIX/Node/Python 兼容库，而是当前列出的薄封装 builtin 集合。

### 24.2 尚未实现的常见语法（不要当作可用特性）

当前实现**没有**：

- `const`、`var`、隐式变量声明；
- `+=`、`-=`、`*=`、`++`、`--` 等复合赋值/自增；
- 三元 `cond ? a : b`；
- `switch` / `case`、`do ... while`、`until`；
- `try ... finally`、catchable 的普通 runtime error；
- `class` 继承 `extends`、`super`、`static` 成员、访问修饰符、接口/trait；
- 模板字符串、单引号字符串、多行字符串、字符串插值；
- 十六进制/二进制/八进制整数、数字分隔符；
- 语言级位运算符 `& | ^ << >> ~`（只能通过 `asm`）；
- 用户自定义运算符重载、宏、泛型函数类型参数；
- 运行时动态 `eval` / 动态 `import(variable)` 编译；
- 普通语言变量的跨 pthread 共享堆对象（需通过深拷贝参数或 atomic/mutex/cond 句柄）。

如需扩展这些语法，应优先保持现有值编码、GC 根模型、内存统计和 `tests/run.sh` 回归语义不变。
