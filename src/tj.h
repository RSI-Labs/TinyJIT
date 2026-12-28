#ifndef TINYJIT_TJ_H
#define TINYJIT_TJ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * TinyJIT — a deliberately small language whose entire runtime is built around
 * 32-bit values, packed heap cells, compact bytecode and a native ARM64 JIT.
 *
 * Value encoding (one uint32_t):
 *
 *   31      30 29  28                        0
 *   +---------+-----+--------------------------+
 *   |  tag    |            payload             |
 *   +---------+-----+--------------------------+
 *
 *   tag 0 (000): signed 29-bit integer, two's complement in the low 29 bits
 *   tag 1 (001): special: 0 = nil, 1 = false, 2 = true
 *   tag 2 (010): heap reference: cell offset into the VM heap
 *   tag 3 (011): inline typed small integer:
 *                bits 28..27 subkind (i8, i16, u8, u16),
 *                bits 26..0  two's-complement/unsigned value
 *   tag 4..7    : reserved and rejected by the runtime
 *
 * There are no 16-byte boxed values, no hidden object headers allocated by a
 * general-purpose allocator, and no per-value heap pointers.
 */
typedef uint32_t TjValue;

#define TJ_TAG_SHIFT 29u
#define TJ_TAG_MASK 0xE0000000u
#define TJ_PAYLOAD_MASK 0x1FFFFFFFu

enum {
  TJ_TAG_INT = 0u,
  TJ_TAG_SPECIAL = 1u,
  TJ_TAG_HEAP = 2u,
  TJ_TAG_SMALL_INT = 3u
};

enum {
  TJ_SMALL_I8 = 0u,
  TJ_SMALL_I16 = 1u,
  TJ_SMALL_U8 = 2u,
  TJ_SMALL_U16 = 3u
};

/*
 * Numeric kinds used by the runtime and constant pool.  NUM_INT29 is the
 * legacy inline 29-bit integer; the remaining kinds are the explicit fixed
 * width integer and IEEE-754 floating-point types.
 */
typedef enum {
  NUM_NONE = -1,
  NUM_INT29 = 0,
  NUM_I8,
  NUM_I16,
  NUM_I32,
  NUM_I64,
  NUM_U8,
  NUM_U16,
  NUM_U32,
  NUM_U64,
  NUM_F32,
  NUM_F64
} TjNumKind;

#define TJ_SPEC_NIL 0u
#define TJ_SPEC_FALSE 1u
#define TJ_SPEC_TRUE 2u
#define TJ_SPEC_MISSING 3u

#define TJ_INT_MIN (-(1 << 28))
#define TJ_INT_MAX ((1 << 28) - 1)

#define TJ_NIL ((TjValue)((TJ_TAG_SPECIAL << TJ_TAG_SHIFT) | TJ_SPEC_NIL))
#define TJ_FALSE ((TjValue)((TJ_TAG_SPECIAL << TJ_TAG_SHIFT) | TJ_SPEC_FALSE))
#define TJ_TRUE ((TjValue)((TJ_TAG_SPECIAL << TJ_TAG_SHIFT) | TJ_SPEC_TRUE))
#define TJ_MISSING \
  ((TjValue)((TJ_TAG_SPECIAL << TJ_TAG_SHIFT) | TJ_SPEC_MISSING))

static inline TjValue tj_make_int(int32_t value) {
  return ((uint32_t)value) & TJ_PAYLOAD_MASK;
}

static inline int32_t tj_as_int(TjValue value) {
  uint32_t payload = value & TJ_PAYLOAD_MASK;
  if (payload & (1u << 28)) {
    payload |= ~TJ_PAYLOAD_MASK;
  }
  return (int32_t)payload;
}

static inline uint32_t tj_tag(TjValue value) {
  return value >> TJ_TAG_SHIFT;
}

static inline bool tj_is_int(TjValue value) {
  return tj_tag(value) == TJ_TAG_INT;
}

static inline bool tj_is_heap(TjValue value) {
  return tj_tag(value) == TJ_TAG_HEAP;
}

static inline bool tj_is_small_int(TjValue value) {
  return tj_tag(value) == TJ_TAG_SMALL_INT;
}

static inline TjValue tj_make_small_int(uint32_t subkind, uint32_t value) {
  return (TJ_TAG_SMALL_INT << TJ_TAG_SHIFT) |
         ((subkind & 3u) << 27) | (value & 0x07FFFFFFu);
}

static inline uint32_t tj_small_subkind(TjValue value) {
  return (value >> 27) & 3u;
}

static inline int32_t tj_small_as_int(TjValue value) {
  uint32_t sub = tj_small_subkind(value);
  uint32_t payload = value & 0x07FFFFFFu;
  if (sub == TJ_SMALL_I8) {
    payload &= 0xFFu;
    if (payload & 0x80u) payload |= ~0xFFu;
  } else if (sub == TJ_SMALL_I16) {
    payload &= 0xFFFFu;
    if (payload & 0x8000u) payload |= ~0xFFFFu;
  } else if (sub == TJ_SMALL_U8) {
    payload &= 0xFFu;
  } else {
    payload &= 0xFFFFu;
  }
  return (int32_t)payload;
}

static inline TjValue tj_make_special(uint32_t spec) {
  return (TJ_TAG_SPECIAL << TJ_TAG_SHIFT) | (spec & TJ_PAYLOAD_MASK);
}

static inline TjValue tj_make_heap_ref(uint32_t cell) {
  return (TJ_TAG_HEAP << TJ_TAG_SHIFT) | (cell & TJ_PAYLOAD_MASK);
}

static inline uint32_t tj_heap_cell(TjValue value) {
  return value & TJ_PAYLOAD_MASK;
}

static inline bool tj_is_falsey(TjValue value) {
  return value == TJ_NIL || value == TJ_FALSE;
}

/* ------------------------------------------------------------------------- */
/* Bytecode                                                                   */
/* ------------------------------------------------------------------------- */

typedef enum {
  OP_CONST = 0, /* [op][dst:u8][const:u16]                     len 4 */
  OP_KEY,       /* [op][dst:u8][key_id:u16]                      len 4 */
  OP_MOV,       /* [op][dst:u8][src:u8]                          len 3 */
  OP_ADD,       /* [op][dst:u8][a:u8][b:u8]                      len 4 */
  OP_SUB,
  OP_MUL,
  OP_DIV,
  OP_MOD,
  OP_EQ,
  OP_NE,
  OP_LT,
  OP_LE,
  OP_GT,
  OP_GE,
  OP_NEG,       /* [op][dst:u8][src:u8]                          len 3 */
  OP_NOT,       /* [op][dst:u8][src:u8]                          len 3 */
  OP_JMP,       /* [op][rel:i16] relative to end of instruction  len 3 */
  OP_JZ,        /* [op][cond:u8][rel:i16] jump if falsey         len 4 */
  OP_JNZ,       /* [op][cond:u8][rel:i16] jump if truthy         len 4 */
  OP_CALL,      /* [op][dst:u8][base:u8][argc:u8][fn:u16]        len 6 */
  OP_RET,       /* [op][src:u8]                                  len 2 */
  OP_RETNIL,    /* [op]                                          len 1 */
  OP_ARRAY,     /* [op][dst:u8][base:u8][count:u8]               len 4 */
  OP_OBJ,       /* [op][dst:u8][base:u8][pairs:u8]               len 4 */
  OP_GETIDX,    /* [op][dst:u8][arr:u8][idx:u8]                  len 4 */
  OP_SETIDX,    /* [op][arr:u8][idx:u8][val:u8]                  len 4 */
  OP_GETPROP,   /* [op][dst:u8][obj:u8][key:u16]                 len 5 */
  OP_SETPROP,   /* [op][obj:u8][val:u8][key:u16]                 len 5 */
  OP_ASM,       /* [op][dst:u8][base:u8][argc:u8][snippet:u16]   len 6 */
  OP_CLOSURE,   /* [op][dst:u8][env_base:u8][env_count:u8][fid:u16] len 6 */
  OP_GETCAP,    /* [op][dst:u8][idx:u8]                            len 3 */
  OP_SETCAP,    /* [op][idx:u8][src:u8]                            len 3 */
  OP_CALLV,     /* [op][dst:u8][fn:u8][base:u8][argc:u8]          len 5 */
  OP_TRY,       /* [op][handler_rel:i16]                           len 3 */
  OP_TRY_END,   /* [op]                                            len 1 */
  OP_THROW,     /* [op][src:u8]                                    len 2 */
  OP_GETEXC,    /* [op][dst:u8]                                    len 2 */
  OP_CALLVA,    /* [op][dst:u8][fn:u8][args_array:u8]              len 4 */
  OP_GETGLOBAL, /* [op][dst:u8][key:u16]                           len 4 */
  OP_SETGLOBAL, /* [op][key:u16][src:u8]                           len 4 */
  OP_COUNT
} TjOp;

/* Function IDs >= TJ_BUILTIN_BASE call a builtin rather than user code. */
#define TJ_BUILTIN_BASE 0x8000u

enum {
  BI_PRINT = 0,
  BI_LEN,
  BI_APPEND,
  BI_TYPEOF,
  BI_STR,
  BI_ASSERT,
  BI_ARRAY,
  BI_CHAR_CODE,
  BI_STR_SLICE,
  BI_STR_FIND,
  BI_RANDOM,
  BI_ARG,
  BI_TCP_LISTEN,
  BI_TCP_CONNECT,
  BI_SOCK_ACCEPT,
  BI_SOCK_READ,
  BI_SOCK_WRITE,
  BI_SOCK_CLOSE,
  BI_SOCK_ERROR,
  BI_NET_WATCH,
  BI_NET_WAIT,
  BI_NET_READY,
  BI_INT,
  BI_I8,
  BI_I16,
  BI_I32,
  BI_I64,
  BI_U8,
  BI_U16,
  BI_U32,
  BI_U64,
  BI_F32,
  BI_F64,
  BI_SQRT,
  BI_STR_ARG,
  BI_READ_FILE,
  BI_MD5_HEX,
  BI_JSON_PARSE,
  BI_JSON_STRINGIFY,
  BI_ABS,
  BI_FABS,
  BI_FLOOR,
  BI_CEIL,
  BI_ROUND,
  BI_TRUNC,
  BI_SIGN,
  BI_CBRT,
  BI_EXP,
  BI_EXP2,
  BI_EXPM1,
  BI_LOG,
  BI_LOG2,
  BI_LOG10,
  BI_LOG1P,
  BI_SIN,
  BI_COS,
  BI_TAN,
  BI_ASIN,
  BI_ACOS,
  BI_ATAN,
  BI_ATAN2,
  BI_SINH,
  BI_COSH,
  BI_TANH,
  BI_ASINH,
  BI_ACOSH,
  BI_ATANH,
  BI_POW,
  BI_HYPOT,
  BI_FMOD,
  BI_REMAINDER,
  BI_COPYSIGN,
  BI_FMA,
  BI_LDEXP,
  BI_SCALBN,
  BI_FREXP,
  BI_MODF,
  BI_DEGREES,
  BI_DEG,
  BI_RADIANS,
  BI_RAD,
  BI_ISNAN,
  BI_ISINF,
  BI_ISFINITE,
  BI_SIGNBIT,
  BI_ERF,
  BI_ERFC,
  BI_GAMMA,
  BI_LGAMMA,
  BI_FROUND,
  BI_CLZ32,
  BI_IMUL,
  BI_NEXTAFTER,
  BI_ISCLOSE,
  BI_GCD,
  BI_LCM,
  BI_ISQRT,
  BI_CLAMP,
  BI_MIN,
  BI_MAX,
  BI_PROC_SPAWN,
  BI_PROC_WAIT,
  BI_PROC_TRY_WAIT,
  BI_PROC_KILL,
  BI_STR_REPLACE,
  BI_STR_COUNT,
  BI_SEQ_GET,
  BI_ARRAY_CONCAT,
  BI_SEQ_SLICE,
  BI_SEQ_GET_OPT,
  BI_OBJ_GET_OPT,
  BI_OBJ_REST,
  BI_OBJECT_MERGE,
  BI_OBJECT_PUT,
  BI_TYPE_CHECK,
  BI_REGEX_NEW,
  BI_REGEX_MATCH,
  BI_REGEX_SEARCH,
  BI_REGEX_FIND,
  BI_REGEX_INDEX,
  BI_REGEX_REPLACE,
  BI_REGEX_SPLIT,
  BI_AWAIT,
  BI_YIELD,
  BI_SPAWN,
  BI_RESUME,
  BI_SEND,
  BI_COROUTINE_DONE,
  BI_JOIN,
  BI_INT_ARRAY,
  BI_I8_ARRAY,
  BI_I16_ARRAY,
  BI_I32_ARRAY,
  BI_I64_ARRAY,
  BI_U8_ARRAY,
  BI_U16_ARRAY,
  BI_U32_ARRAY,
  BI_U64_ARRAY,
  BI_F32_ARRAY,
  BI_F64_ARRAY,
  BI_BYTE_ARRAY,
  BI_UINT_ARRAY,
  BI_FLOAT_ARRAY,
  BI_DOUBLE_ARRAY,
  BI_INT8_ARRAY,
  BI_INT16_ARRAY,
  BI_INT32_ARRAY,
  BI_INT64_ARRAY,
  BI_UINT8_ARRAY,
  BI_UINT16_ARRAY,
  BI_UINT32_ARRAY,
  BI_UINT64_ARRAY,
  BI_FLOAT32_ARRAY,
  BI_FLOAT64_ARRAY,
  BI_MAP_NEW,
  BI_MAP_SET,
  BI_MAP_GET,
  BI_MAP_HAS,
  BI_MAP_DELETE,
  BI_MAP_KEYS,
  BI_MAP_VALUES,
  BI_PROC_RUN,
  BI_PROC_START,
  BI_PROC_WAIT_HANDLE,
  BI_PROC_KILL_HANDLE,
  BI_FD_READ,
  BI_FD_WRITE,
  BI_FD_CLOSE,
  BI_ENV_GET,
  BI_ENV_SET,
  BI_ENV_ALL,
  BI_GETCWD,
  BI_CHDIR,
  BI_GETPID,
  BI_PLATFORM,
  BI_NOW_MS,
  BI_NOW_US,
  BI_MONOTONIC_MS,
  BI_SLEEP_MS,
  BI_WRITE_FILE,
  BI_APPEND_FILE,
  BI_FILE_STAT,
  BI_LIST_DIR,
  BI_PATH_EXISTS,
  BI_REMOVE_FILE,
  BI_RENAME_FILE,
  BI_MAKE_DIR,
  BI_REMOVE_DIR,
  BI_SHA256_HEX,
  BI_BASE64_ENCODE,
  BI_BASE64_DECODE,
  BI_URL_ENCODE,
  BI_URL_DECODE,
  BI_PATH_JOIN,
  BI_PATH_DIRNAME,
  BI_PATH_BASENAME,
  BI_PATH_EXTNAME,
  BI_PATH_IS_ABS,
  BI_PATH_NORMALIZE,
  BI_HTTP_GET,
  BI_HTTP_POST,
  BI_RANDOM_BYTES,
  BI_NESTED_SET,
  BI_PTHREAD_SPAWN,
  BI_PTHREAD_JOIN,
  BI_PTHREAD_SELF,
  BI_PTHREAD_YIELD,
  BI_MUTEX_NEW,
  BI_MUTEX_LOCK,
  BI_MUTEX_TRYLOCK,
  BI_MUTEX_UNLOCK,
  BI_MUTEX_FREE,
  BI_COND_NEW,
  BI_COND_WAIT,
  BI_COND_SIGNAL,
  BI_COND_BROADCAST,
  BI_COND_FREE,
  BI_ATOMIC_NEW,
  BI_ATOMIC_LOAD,
  BI_ATOMIC_STORE,
  BI_ATOMIC_ADD,
  BI_ATOMIC_SUB,
  BI_ATOMIC_EXCHANGE,
  BI_ATOMIC_CAS,
  BI_ATOMIC_FREE,
  BI_RUN_EVENT_LOOP,
  BI_SLEEP_ASYNC,
  BI_TASK_DONE,
  BI_TASK_CANCEL,
  BI_AWAIT_ALL,
  BI_AWAIT_ANY,
  BI_AWAIT_TIMEOUT,
  BI_ASYNC_PENDING,
  BI_RAW_ALLOC,
  BI_RAW_NULL,
  BI_RAW_PTR_OF,
  BI_RAW_SLICE_OF,
  BI_RAW_FREE_MEMORY,
  BI_RAW_ADDRESS,
  BI_RAW_PTR_FROM_ADDRESS,
  BI_RAW_SLICE_FROM_ADDRESS,
  BI_COUNT
};

/* ------------------------------------------------------------------------- */
/* Program (immutable after compilation)                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint32_t code_off;
  uint32_t code_len;
  uint32_t name_off;
  uint16_t name_len;
  uint8_t arity;
  uint8_t min_arity;
  uint8_t variadic;
  uint8_t nregs;
  uint8_t flags;
  uint8_t reserved;
  uint32_t reserved2;
} TjFunc;

_Static_assert(sizeof(TjFunc) == 24u,
               "TjFunc must stay a compact read-only metadata record");

enum {
  F_HAS_LOOP = 1u << 0,
  F_COMPILED = 1u << 1,
  F_JIT_DISABLED = 1u << 2,
  F_COMPILING = 1u << 3,
  F_DEFAULT_ARGS = 1u << 4,
  F_VARIADIC = 1u << 5,
  F_CLOSURE = 1u << 6,
  F_COROUTINE = 1u << 7
};

#define TJ_JIT_STATIC_FUNC_FLAGS \
  ((uint32_t)(F_HAS_LOOP | F_DEFAULT_ARGS | F_VARIADIC | F_CLOSURE | \
              F_COROUTINE))

typedef struct {
  uint32_t off;
  uint32_t len;
} TjKey;

typedef struct {
  uint32_t off;
  uint32_t count;
} TjAsmSnippet;

enum {
  TJ_FFI_VOID = 0,
  TJ_FFI_I8,
  TJ_FFI_I16,
  TJ_FFI_I32,
  TJ_FFI_I64,
  TJ_FFI_U8,
  TJ_FFI_U16,
  TJ_FFI_U32,
  TJ_FFI_U64,
  TJ_FFI_F32,
  TJ_FFI_F64,
  TJ_FFI_PTR,
  TJ_FFI_CSTRING,
  TJ_FFI_BOOL,
  TJ_FFI_STRUCT = 0x8000
};

#define TJ_FFI_MAX_ARGS 8u
#define TJ_FUNC_META_FFI_CTOR 0x20u
#define TJ_FUNC_META_FFI_FN 0x40u
#define TJ_FUNC_PTHREAD 0x10u
#define TJ_FUNC_NO_NILFILL 0x80u

typedef struct {
  uint32_t off;
  uint32_t size;
  uint16_t type;
  uint16_t key;
} TjFfiField;

typedef struct {
  uint32_t size;
  uint32_t align;
  uint32_t nfields;
  TjFfiField *fields;
} TjFfiStruct;

typedef struct {
  uint32_t lib_off;
  uint32_t sym_off;
  uint16_t lib_len;
  uint16_t sym_len;
  uint16_t ret_type;
  uint8_t nargs;
  uint8_t reserved;
  uint16_t arg_types[TJ_FFI_MAX_ARGS];
} TjExtern;

/*
 * Constant descriptor encoding (two uint32_t words):
 *   word1 == UINT32_MAX:
 *     inline TjValue in word0 (int29, small int, bool, nil)
 *   word1 & TJ_CONST_NUM_FLAG:
 *     explicit numeric constant; kind is stored in bits 30..27.
 *     For i32/u32/f32, word0 is the raw 32-bit payload.
 *     For i64/u64/f64, word0 is an offset into the literal byte blob
 *     (strings[]) holding the 8-byte little-endian payload.
 *   otherwise:
 *     string constant; word0 = byte offset into strings[], word1 = length
 */
#define TJ_CONST_NUM_FLAG 0x80000000u
#define TJ_CONST_NUM_KIND_SHIFT 27u
#define TJ_CONST_NUM_KIND_MASK 0x0Fu

typedef struct Program {
  uint8_t *code;
  uint32_t code_len;
  uint32_t code_cap;

  uint32_t *consts;
  uint32_t nconsts;
  uint32_t const_cap;
  /* String literal bytes plus 8-byte payloads for wide numeric constants. */
  uint8_t *strings;
  uint32_t strings_len;
  uint32_t strings_cap;

  uint8_t *names;
  uint32_t names_len;
  uint32_t names_cap;
  TjKey *keys;
  uint32_t nkeys;
  uint32_t key_cap;

  uint32_t *asm_words;
  uint32_t asm_len;
  uint32_t asm_cap;
  TjAsmSnippet *asm_snips;
  uint32_t nasm;
  uint32_t asm_snip_cap;

  TjFunc *funcs;
  uint32_t nfuncs;
  uint32_t func_cap;
  uint32_t entry_fn;
  uint32_t scalarized_objects;
  TjExtern *externs;
  uint32_t nexterns;
  uint32_t extern_cap;
  TjFfiStruct *ffi_structs;
  uint32_t nffi_structs;
  uint32_t ffi_struct_cap;
  void *artifact_map;
  size_t artifact_map_size;
  bool artifact_views;
  uint64_t jit_program_hash;
  bool jit_program_hash_valid;
} Program;

/* ------------------------------------------------------------------------- */
/* Runtime configuration, diagnostics and statistics                          */
/* ------------------------------------------------------------------------- */

#define TJ_MAX_ARGS 16u

typedef struct {
  bool enable_jit;
  bool jit_warmup;
  uint32_t jit_threshold;
  uint32_t nargs;
  int32_t args[TJ_MAX_ARGS];
  bool has_str_arg;
  const char *str_arg;
  bool dump_ir;
  const char *jit_cache_socket;
} TjConfig;

typedef struct {
  uint32_t stack_cap;
  uint32_t stack_peak_slots;
  uint32_t depth_peak;
  uint32_t jit_depth_peak;
  uint32_t fibers_live;
  uint64_t fiber_cstack_bytes;
  uint64_t fiber_value_stack_bytes;

  uint32_t heap_cap_words;
  uint32_t heap_used_words;
  uint32_t heap_peak_used_words;
  uint32_t heap_peak_cap_words;
  uint32_t heap_live_words;
  uint32_t heap_objects;
  uint32_t heap_allocs;
  uint32_t gc_count;
  uint32_t gc_minor_count;
  uint32_t gc_aux_peak_bytes;

  uint32_t funcs_total;
  uint32_t funcs_jit;
  bool jit_available;

  uint64_t bytecode_bytes;
  uint64_t const_desc_bytes;
  uint64_t string_literal_bytes;
  uint64_t name_blob_bytes;
  uint64_t key_table_bytes;
  uint64_t function_meta_bytes;
  uint64_t const_slots_bytes;
  uint64_t program_used_bytes;
  uint64_t program_capacity_bytes;

  uint64_t jit_code_bytes;
  uint64_t jit_arena_used_bytes;
  uint64_t jit_mapped_bytes;
  uint64_t jit_chunk_meta_bytes;
  uint32_t jit_chunks;
  uint64_t jit_calls;
  uint64_t interp_calls;
  uint64_t builtin_calls;
  uint64_t feedback_bytes;
  uint32_t feedback_funcs;
  uint64_t loop_specs;
  uint64_t jit_deopts;
  uint64_t jit_ir_funcs;
  uint64_t jit_ir_values;
  uint64_t jit_fast_funcs;
  uint64_t jit_shared_bytes;
  uint64_t jit_cache_hits;
  uint64_t jit_cache_misses;
  uint64_t jit_cache_puts;
  uint32_t scalarized_objects;
  uint64_t vm_struct_bytes;
} TjStats;

Program *tj_compile(const char *source, size_t length, char *error,
                    size_t error_cap);
Program *tj_compile_ex(const char *source, size_t length, const char *path,
                       char *error, size_t error_cap);
void tj_program_free(Program *program);
bool tj_builtin_arity_ok(uint32_t bid, uint32_t argc);

void tj_print_bytecode(const Program *program);

#endif /* TINYJIT_TJ_H */
