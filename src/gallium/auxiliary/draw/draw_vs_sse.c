/* SPDX-License-Identifier: MIT */

/*
 * Compiles vertex shaders to SSE2 code, with a few instructions of SSE4.1 if the processor has them.
 * blendvps is not among them: it was no faster than three logical instructions on a Core 2.
 *
 * Four vertices are shaded at once. Each channel of each register has a slot of four floats in the
 * machine, and the SSE registers cache slots. Conditions are masks: both branches run, and writes
 * only change the vertices whose mask is set. Loops really jump.
 *
 * Before that, a walk over the shader (see trace) finds everything that only depends on constants.
 * It is calculated once for each draw. Branches and loops with such a condition, like the one over
 * the lights in the fixed function shaders of Direct3D, disappear: there is code for each way
 * through the shader that was needed, and it is only used where the same conditions are met.
 *
 * The code is for x86, or for x86-64 with the calling convention of Windows.
 */

#include "draw_vs_sse.h"

#include "util/detect.h"

#if (DETECT_ARCH_X86 || (DETECT_ARCH_X86_64 && DETECT_OS_WINDOWS)) && defined(__SSE2__)

#include <emmintrin.h>
#include <math.h>

#include "draw_private.h"
#include "rtasm/rtasm_x86sse.h"
#include "tgsi/tgsi_exec.h"
#include "tgsi/tgsi_info.h"
#include "tgsi/tgsi_parse.h"
#include "tgsi/tgsi_scan.h"
#include "tgsi/tgsi_util.h"
#include "util/u_cpu_detect.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#define MAX_SLOTS 16384
#define MAX_STEPS 2048   /* Without loops */
#define MAX_VALUES 8192
#define MAX_VARIANTS 16
#define MAX_NESTING 32
#define MAX_GATHERS 64
#define LOOP_LIMIT 65536
#define FAR 1000000u

#define X64 DETECT_ARCH_X86_64
#define NUM_REGS (X64 ? 16 : 8)
#define NUM_LOST (X64 ? 6 : 8) /* The first ones do not survive a call. */

/* Head of the machine. Slots of 16 bytes follow. */
struct head {
   const char *in;
   char *out;
   intptr_t in_stride, out_stride;
   intptr_t in_step, out_step;
   int groups;
   const struct vs_sse_clip *clip;
   struct tgsi_sampler *sampler;
   char *end;
   const char *base[PIPE_MAX_CONSTANT_BUFFERS]; /* For indirect addressing */
   unsigned vectors[PIPE_MAX_CONSTANT_BUFFERS];
};

struct constant {
   unsigned short buffer, slot;
   unsigned offset; /* Bytes */
};

typedef void (*helper)(float *dst, const float *a, const float *b);

/* A number that is the same for all vertices of a draw. This calculates one, or checks one that the
 * code depends on.
 */
enum {
   OP_CONSTANT = 0x1000, /* src[0] is the buffer, extra the offset */
   OP_IS_TRUE,           /* extra is the result */
   OP_IS_SET,
   OP_IS_NEGATIVE,
   OP_IS_EQUAL,          /* extra is the other number */
};

struct calculation {
   unsigned short op; /* TGSI_OPCODE_x or OP_x */
   unsigned short dst, src[3];
   unsigned char absolute, negate; /* Masks of sources */
   unsigned extra;
};

struct filled {
   unsigned short slot, value;
};

/* Code for one way through the shader */
struct variant {
   struct variant *next;
   struct calculation *calculations;
   struct filled *filled;
   uint32_t *values;
   unsigned num_calculations, num_filled;
   struct x86_function code;
   void (*run)(void *machine);
   char *machine;
   struct constant *constants;
   unsigned num_constants;
   unsigned indirect_buffers;
   int live, instance, vertex, vertex_nobase, base_vertex; /* Slots, or -1 */
   int viewport; /* Three scales and three translations */
};

struct vs_sse {
   const struct tgsi_shader_info *info;
   struct vs_sse_options options;
   struct tgsi_full_instruction *instructions;
   unsigned num_instructions;
   uint32_t *immediates;
   struct variant *variants; /* The one of the last draw is first */
   unsigned num_variants;
   struct variant *any_way;  /* With real branches and loops */
   struct variant *last;
};

/* What a register holds */
struct cached {
   int slot;     /* -1: nothing */
   bool dirty;   /* The slot in memory is older */
   bool locked;
   unsigned stamp;
};

/* A slot is read or written. In a list for each slot, first the earliest. */
struct event {
   unsigned when; /* Instruction */
   bool read;     /* Before a write in the same instruction */
   int next;
};

struct gather {
   int slot;     /* Of four channels */
   int addr, index, buffer;
   bool valid;
};

struct value {
   enum { VALUE_KNOWN, VALUE_CONSTANT, VALUE_CALCULATED } kind;
   unsigned buffer, offset;
   int slot; /* Or -1 */
};

/* An instruction that is really compiled */
struct step {
   struct tgsi_full_instruction inst;
   short value[3][4]; /* For each channel of each source: a value, and later its slot. Or -1 */
   bool everyone;     /* Whatever the mask is */
};

struct compiler {
   struct vs_sse *shader;
   struct variant *vs;
   const struct tgsi_shader_info *info;
   struct x86_function *f;
   const struct vs_sse_options *options;
   bool sse41;
   bool failed;
   unsigned now;                  /* Instruction */
   unsigned stamp;
   struct cached reg[NUM_REGS];
   unsigned touched;              /* Mask of the registers that the code changes */

   unsigned num_slots, max_slots;
   uint32_t *init;                /* First contents of all slots */
   struct event *events;
   unsigned num_events, max_events;
   int *first, *last;             /* Events of all slots, or -1 */
   bool *tracked;                 /* The events are known */
   int in, out, temp, addr, imm, sys;
   int *const_slot;               /* Hash: see constant_slot */
   unsigned max_constants;

   int zero, one, sign, abs, half, big, ones, half_neg;
   int result, args, coords;
   int cond, loop, cont, exec;
   int cond_stack[MAX_NESTING], loop_stack[MAX_NESTING][3];
   int loop_label[MAX_NESTING];
   unsigned depth, loops;
   bool has_loops, has_conditions;

   struct step *steps, *step;     /* All, and the current one */
   unsigned num_steps, max_steps;
   struct value *values;
   uint32_t *bits;                /* Of the values */
   unsigned num_values, max_calculations, max_filled;
   const struct draw_buffer_info *constants;
   bool checks;                   /* The way depends on constants. */
   short *state;                  /* Of each channel of the registers that can be written: a value, or -1 */
   unsigned num_state, state_out, state_addr;
   int *out_slot;                 /* Of each channel */
   unsigned char *copied;         /* For each half of an output: 1 + the half of the input it comes from */
   bool *used;                    /* Channels of the inputs */
   bool *loaded;                  /* Halves of the inputs */
   bool pointers;                 /* The addresses of the input are in registers. */

   struct gather gather[MAX_GATHERS];
   unsigned num_gathers;
};

#define SLOT_OFFSET(s) (align(sizeof(struct head), 16) + (s) * 16)

/*
 * Mathematics that takes more than a few instructions
 */

static inline __m128
select_ps(__m128 mask, __m128 a, __m128 b)
{
   return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
}

static inline __m128
exp2_ps(__m128 x)
{
   const __m128 nan = _mm_cmpunord_ps(x, x), in = x;
   const __m128 low = _mm_cmplt_ps(x, _mm_set1_ps(-126.0f));
   const __m128 high = _mm_cmpge_ps(x, _mm_set1_ps(128.0f));
   x = _mm_min_ps(_mm_max_ps(x, _mm_set1_ps(-126.0f)), _mm_set1_ps(127.99999f));
   const __m128i whole = _mm_cvtps_epi32(x);
   const __m128 f = _mm_sub_ps(x, _mm_cvtepi32_ps(whole));
   __m128 p = _mm_set1_ps(1.5403530e-4f);
   p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(1.3333558e-3f));
   p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(9.6181291e-3f));
   p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(5.5504109e-2f));
   p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(2.4022651e-1f));
   p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(6.9314718e-1f));
   p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(1.0f));
   /* In two steps, because 2^128 has no exponent field */
   const __m128i part = _mm_srai_epi32(whole, 1);
   const __m128i bias = _mm_set1_epi32(127);
   p = _mm_mul_ps(p, _mm_castsi128_ps(_mm_slli_epi32(_mm_add_epi32(part, bias), 23)));
   p = _mm_mul_ps(p, _mm_castsi128_ps(_mm_slli_epi32(_mm_add_epi32(_mm_sub_epi32(whole, part), bias), 23)));
   p = _mm_andnot_ps(low, p);
   p = select_ps(high, _mm_set1_ps(INFINITY), p);
   return select_ps(nan, in, p);
}

static inline __m128
log2_ps(__m128 x)
{
   const __m128i bits = _mm_castps_si128(x);
   __m128i e = _mm_sub_epi32(_mm_srli_epi32(bits, 23), _mm_set1_epi32(127));
   __m128 m = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(bits, _mm_set1_epi32(0x7fffff)),
                                            _mm_set1_epi32(0x3f800000)));
   const __m128 upper = _mm_cmpgt_ps(m, _mm_set1_ps(1.41421356f));
   m = select_ps(upper, _mm_mul_ps(m, _mm_set1_ps(0.5f)), m);
   e = _mm_sub_epi32(e, _mm_castps_si128(upper));
   const __m128 one = _mm_set1_ps(1.0f);
   const __m128 t = _mm_div_ps(_mm_sub_ps(m, one), _mm_add_ps(m, one)), t2 = _mm_mul_ps(t, t);
   __m128 p = _mm_set1_ps(0.32059889f);
   p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.41219858f));
   p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.57707802f));
   p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.96179669f));
   p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(2.88539008f));
   p = _mm_add_ps(_mm_mul_ps(p, t), _mm_cvtepi32_ps(e));
   const __m128 tiny = _mm_cmplt_ps(x, _mm_set1_ps(1.17549435e-38f));
   const __m128 negative = _mm_cmplt_ps(x, _mm_setzero_ps());
   const __m128 same = _mm_or_ps(_mm_cmpunord_ps(x, x), _mm_cmpeq_ps(x, _mm_set1_ps(INFINITY)));
   p = select_ps(tiny, _mm_set1_ps(-INFINITY), p);
   p = select_ps(negative, _mm_set1_ps(NAN), p);
   return select_ps(same, x, p);
}

static inline __m128
pow_ps(__m128 x, __m128 y)
{
   const __m128 p = exp2_ps(_mm_mul_ps(log2_ps(x), y));
   return select_ps(_mm_cmpeq_ps(y, _mm_setzero_ps()), _mm_set1_ps(1.0f), p);
}

static inline __m128
sin_ps(__m128 x, int quarter)
{
   const __m128i q = _mm_cvtps_epi32(_mm_mul_ps(x, _mm_set1_ps(0.63661977f)));
   const __m128 n = _mm_cvtepi32_ps(q);
   __m128 r = _mm_sub_ps(x, _mm_mul_ps(n, _mm_set1_ps(1.5703125f)));
   r = _mm_sub_ps(r, _mm_mul_ps(n, _mm_set1_ps(4.8375129699707031e-4f)));
   r = _mm_sub_ps(r, _mm_mul_ps(n, _mm_set1_ps(7.5497899548918822e-8f)));
   const __m128 r2 = _mm_mul_ps(r, r);
   __m128 s = _mm_set1_ps(2.6083159e-6f);
   s = _mm_add_ps(_mm_mul_ps(s, r2), _mm_set1_ps(-1.9810692e-4f));
   s = _mm_add_ps(_mm_mul_ps(s, r2), _mm_set1_ps(8.3330255e-3f));
   s = _mm_add_ps(_mm_mul_ps(s, r2), _mm_set1_ps(-1.6666657e-1f));
   s = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(s, r2), r), r);
   __m128 c = _mm_set1_ps(2.4433157e-5f);
   c = _mm_add_ps(_mm_mul_ps(c, r2), _mm_set1_ps(-1.3887316e-3f));
   c = _mm_add_ps(_mm_mul_ps(c, r2), _mm_set1_ps(4.1666646e-2f));
   c = _mm_add_ps(_mm_mul_ps(c, r2), _mm_set1_ps(-0.5f));
   c = _mm_add_ps(_mm_mul_ps(c, r2), _mm_set1_ps(1.0f));
   const __m128i turn = _mm_add_epi32(q, _mm_set1_epi32(quarter));
   const __m128 odd = _mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(turn, _mm_set1_epi32(1)), _mm_set1_epi32(1)));
   const __m128 flip = _mm_castsi128_ps(_mm_slli_epi32(_mm_and_si128(turn, _mm_set1_epi32(2)), 30));
   return _mm_xor_ps(select_ps(odd, c, s), flip);
}

static void
sin_or_cos(float *dst, const float *a, bool cosine)
{
   const __m128 x = _mm_load_ps(a);
   const __m128 size = _mm_andnot_ps(_mm_set1_ps(-0.0f), x);
   const int small = _mm_movemask_ps(_mm_cmplt_ps(size, _mm_set1_ps(8192.0f)));
   float in[4];
   memcpy(in, a, sizeof(in));
   _mm_store_ps(dst, sin_ps(x, cosine));
   for (unsigned i = 0; small != 15 && i < 4; i++) /* The reduction above is not exact enough */
      if (!(small & (1 << i)))
         dst[i] = cosine ? cosf(in[i]) : sinf(in[i]);
}

static void h_sin(float *d, const float *a, const float *b) { sin_or_cos(d, a, false); }
static void h_cos(float *d, const float *a, const float *b) { sin_or_cos(d, a, true); }
static void h_ex2(float *d, const float *a, const float *b) { _mm_store_ps(d, exp2_ps(_mm_load_ps(a))); }
static void h_lg2(float *d, const float *a, const float *b) { _mm_store_ps(d, log2_ps(_mm_load_ps(a))); }
static void h_pow(float *d, const float *a, const float *b)
{
   _mm_store_ps(d, pow_ps(_mm_load_ps(a), _mm_load_ps(b)));
}

/* LIT.z without the test of the first channel: max(a, 0) ^ clamp(b) */
static void h_lit(float *d, const float *a, const float *b)
{
   const __m128 e = _mm_max_ps(_mm_min_ps(_mm_load_ps(b), _mm_set1_ps(128.0f)), _mm_set1_ps(-128.0f));
   _mm_store_ps(d, pow_ps(_mm_max_ps(_mm_load_ps(a), _mm_setzero_ps()), e));
}

#define INTEGERS(name, type, expression)                          \
   static void name(float *dst, const float *a, const float *b)   \
   {                                                              \
      type x[4], y[4], r[4];                                      \
      memcpy(x, a, sizeof(x));                                    \
      memcpy(y, b, sizeof(y));                                    \
      for (unsigned i = 0; i < 4; i++)                            \
         r[i] = (expression);                                     \
      memcpy(dst, r, sizeof(r));                                  \
   }

INTEGERS(h_umul, uint32_t, x[i] * y[i])
INTEGERS(h_umod, uint32_t, y[i] ? x[i] % y[i] : ~0u)
INTEGERS(h_udiv, uint32_t, y[i] ? x[i] / y[i] : ~0u)
INTEGERS(h_idiv, int32_t, y[i] == -1 ? (int32_t)(0u - (uint32_t)x[i]) : y[i] ? x[i] / y[i] : 0)
INTEGERS(h_umin, uint32_t, MIN2(x[i], y[i]))
INTEGERS(h_umax, uint32_t, MAX2(x[i], y[i]))
INTEGERS(h_imin, int32_t, MIN2(x[i], y[i]))
INTEGERS(h_imax, int32_t, MAX2(x[i], y[i]))
INTEGERS(h_shl, uint32_t, x[i] << (y[i] & 31))
INTEGERS(h_ushr, uint32_t, x[i] >> (y[i] & 31))
INTEGERS(h_ishr, int32_t, x[i] >> (y[i] & 31))
INTEGERS(h_u2f, uint32_t, fui((float)x[i]))
INTEGERS(h_f2u, uint32_t, uif(x[i]) >= 4294967296.0f ? ~0u : uif(x[i]) > 0 ? (uint32_t)uif(x[i]) : 0)

/*
 * Registers and slots
 */

static struct x86_reg xmm(int r) { return x86_make_reg(file_XMM, r); }
static struct x86_reg gpr(enum x86_reg_name r) { return x86_make_reg(file_REG32, r); }
static struct x86_reg head(size_t offset) { return x86_make_disp(gpr(reg_SI), offset); }
static struct x86_reg memory(int slot) { return x86_make_disp(gpr(reg_SI), SLOT_OFFSET(slot)); }

/* These work on whole pointers, the functions of rtasm without them on 32 bits. */
static void
mov_pointer(struct x86_function *f, struct x86_reg dst, struct x86_reg src)
{
   x64_rexw(f);
   x86_mov(f, dst, src);
}

static void
add_pointer(struct x86_function *f, struct x86_reg dst, struct x86_reg src)
{
   x64_rexw(f);
   x86_add(f, dst, src);
}

static void
lea_pointer(struct x86_function *f, struct x86_reg dst, struct x86_reg src)
{
   x64_rexw(f);
   x86_lea(f, dst, src);
}

static void
call_address(struct x86_function *f, uintptr_t function)
{
   if (X64)
      x64_mov64_imm(f, gpr(reg_AX), function);
   else
      x86_mov_reg_imm(f, gpr(reg_AX), (int)function);
   x86_call(f, gpr(reg_AX));
}

static int
new_slots(struct compiler *c, unsigned n)
{
   if (c->num_slots + n > c->max_slots) {
      c->failed = true;
      return 0;
   }
   const int slot = c->num_slots;
   c->num_slots += n;
   return slot;
}

static int
new_value(struct compiler *c, uint32_t bits)
{
   const int slot = new_slots(c, 1);
   for (unsigned i = 0; i < 4; i++)
      c->init[slot * 4 + i] = bits;
   return slot;
}

static void
add_event(struct compiler *c, int slot, bool read)
{
   if (c->num_events == c->max_events) {
      const unsigned more = MAX2(c->max_events * 2, 1024);
      struct event *e = REALLOC(c->events, c->max_events * sizeof(*e), more * sizeof(*e));
      if (!e) {
         c->failed = true;
         return;
      }
      c->events = e;
      c->max_events = more;
   }
   c->events[c->num_events] = (struct event){.when = c->now, .read = read, .next = -1};
   if (c->last[slot] >= 0)
      c->events[c->last[slot]].next = c->num_events;
   else
      c->first[slot] = c->num_events;
   c->last[slot] = c->num_events++;
   c->tracked[slot] = true;
}

/* How many instructions later a slot is read, from the instruction "from" on. FAR if it never is, or
 * gets another value before that.
 */
static unsigned
distance(struct compiler *c, int slot, unsigned from)
{
   if (!c->tracked[slot])
      return 8; /* Somewhere in the middle */
   int e = c->first[slot];
   while (e >= 0 && c->events[e].when < from)
      e = c->events[e].next;
   if (from <= c->now)
      c->first[slot] = e; /* Never needed again */
   return e >= 0 && c->events[e].read ? c->events[e].when - c->now : FAR;
}

/* The slot has got the value that this instruction gives it. */
static void
skip_events(struct compiler *c, int slot)
{
   int e = c->first[slot];
   while (e >= 0 && c->events[e].when <= c->now)
      e = c->events[e].next;
   c->first[slot] = e;
}

static void
spill(struct compiler *c, int r)
{
   struct cached *k = &c->reg[r];
   if (k->slot >= 0 && k->dirty && distance(c, k->slot, c->now) != FAR)
      sse_movaps(c->f, memory(k->slot), xmm(r));
   k->dirty = false;
}

static int
find(const struct compiler *c, int slot)
{
   for (int r = 0; r < NUM_REGS; r++)
      if (c->reg[r].slot == slot)
         return r;
   return -1;
}

/* A register for a new value. It stays locked until it gets a slot or is released. */
static int
grab(struct compiler *c)
{
   int best = -1;
   unsigned best_score = 0;
   for (int r = 0; r < NUM_REGS; r++) {
      const struct cached *k = &c->reg[r];
      if (k->locked)
         continue;
      /* The value that is needed last, or a little earlier if it need not be stored */
      unsigned score = FAR * 4;
      if (k->slot >= 0) {
         const unsigned d = distance(c, k->slot, c->now);
         score = d == FAR ? FAR * 3 : (d * (k->dirty ? 4 : 6) + 1) * 16 + MIN2(c->stamp - k->stamp, 15);
      }
      if (score > best_score) {
         best_score = score;
         best = r;
      }
   }
   if (best < 0) {
      assert(!"out of registers");
      c->failed = true;
      return 0;
   }
   spill(c, best);
   c->reg[best].slot = -1;
   c->reg[best].locked = true;
   c->touched |= 1u << best;
   return best;
}

static void
release(struct compiler *c, int r)
{
   c->reg[r].slot = -1;
   c->reg[r].dirty = false;
   c->reg[r].locked = false;
}

/* The slot gets the value of the register, which must be locked. */
static void
assign(struct compiler *c, int slot, int r)
{
   const int old = find(c, slot);
   if (old >= 0)
      release(c, old);
   c->reg[r].slot = slot;
   c->reg[r].dirty = true;
   c->reg[r].locked = false;
   c->reg[r].stamp = ++c->stamp;
}

/* The addresses of four vertices */
static void
vertex_pointers(struct compiler *c, size_t first, size_t stride)
{
   static const enum x86_reg_name v[4] = {reg_AX, reg_CX, reg_DX, reg_BX};
   mov_pointer(c->f, gpr(v[0]), head(first));
   mov_pointer(c->f, gpr(reg_DI), head(stride));
   for (unsigned i = 1; i < 4; i++) {
      mov_pointer(c->f, gpr(v[i]), gpr(v[i - 1]));
      add_pointer(c->f, gpr(v[i]), gpr(reg_DI));
   }
}

/* Inputs only come into registers when an instruction needs them. */
static void
need(struct compiler *c, int slot)
{
   if (slot < c->in || slot >= c->in + (int)c->info->num_inputs * 4 || c->loaded[(slot - c->in) / 2])
      return;
   const int half = (slot - c->in) / 2, at = half * 8;
   const bool *used = &c->used[half * 2];
   struct x86_function *f = c->f;
   c->loaded[half] = true;
   if (!c->pointers)
      vertex_pointers(c, offsetof(struct head, in), offsetof(struct head, in_stride));
   c->pointers = true;
   const int x = grab(c), t = grab(c);
   sse2_movsd(f, xmm(x), x86_make_disp(gpr(reg_AX), at));
   sse_movhps(f, xmm(x), x86_make_disp(gpr(reg_CX), at));
   sse2_movsd(f, xmm(t), x86_make_disp(gpr(reg_DX), at));
   sse_movhps(f, xmm(t), x86_make_disp(gpr(reg_BX), at));
   if (used[0] && used[1]) {
      const int y = grab(c);
      sse_movaps(f, xmm(y), xmm(x));
      sse_shufps(f, xmm(y), xmm(t), SHUF(1, 3, 1, 3));
      assign(c, c->in + half * 2 + 1, y);
   }
   if (used[0])
      sse_shufps(f, xmm(x), xmm(t), SHUF(0, 2, 0, 2));
   else
      sse_shufps(f, xmm(x), xmm(t), SHUF(1, 3, 1, 3));
   release(c, t);
   assign(c, c->in + half * 2 + !used[0], x);
}

/* Where to read a slot without changing it. Valid until the next grab. */
static struct x86_reg
place(struct compiler *c, int slot)
{
   need(c, slot);
   const int r = find(c, slot);
   if (r < 0)
      return memory(slot);
   c->reg[r].stamp = ++c->stamp;
   return xmm(r);
}

static int
copy(struct compiler *c, int slot)
{
   need(c, slot);
   const int r = grab(c);
   sse_movaps(c->f, xmm(r), place(c, slot));
   return r;
}

/* For the last use in a group of vertices: takes the register over if there is one */
static int
take(struct compiler *c, int slot)
{
   need(c, slot);
   const int r = find(c, slot);
   if (r < 0)
      return copy(c, slot);
   c->reg[r].slot = -1;
   c->reg[r].dirty = false;
   c->reg[r].locked = true;
   return r;
}

static void
write_back(struct compiler *c, int slot)
{
   const int r = find(c, slot);
   if (r >= 0)
      spill(c, r);
}

/* Before code that knows nothing about the registers */
static void
forget_all(struct compiler *c)
{
   for (int r = 0; r < NUM_REGS; r++) {
      assert(!c->reg[r].locked);
      spill(c, r);
      release(c, r);
   }
}

/* Before a call that reads or writes some slots */
static void
forget_lost(struct compiler *c, int slot, int n)
{
   for (int r = 0; r < NUM_REGS; r++) {
      assert(!c->reg[r].locked);
      if (r < NUM_LOST || (c->reg[r].slot >= slot && c->reg[r].slot < slot + n)) {
         spill(c, r);
         release(c, r);
      }
   }
}

static void
forget_gathers(struct compiler *c, int addr)
{
   for (unsigned i = 0; i < c->num_gathers; i++)
      if (addr < 0 || c->gather[i].addr == addr)
         c->gather[i].valid = false;
}

/*
 * Operands
 */

static int
constant_slot(struct compiler *c, unsigned buffer, unsigned index, unsigned chan)
{
   struct variant *vs = c->vs;
   const unsigned offset = index * 16 + chan * 4;
   for (unsigned i = vs->num_constants; i-- > 0;)
      if (vs->constants[i].buffer == buffer && vs->constants[i].offset == offset)
         return vs->constants[i].slot;
   if (vs->num_constants == c->max_constants) {
      const unsigned more = MAX2(c->max_constants * 2, 64);
      struct constant *k = REALLOC(vs->constants, c->max_constants * sizeof(*k), more * sizeof(*k));
      if (!k) {
         c->failed = true;
         return 0;
      }
      vs->constants = k;
      c->max_constants = more;
   }
   const int slot = new_slots(c, 1);
   vs->constants[vs->num_constants++] = (struct constant){.buffer = buffer, .slot = slot, .offset = offset};
   return slot;
}

static int
system_slot(struct compiler *c, unsigned index)
{
   struct variant *vs = c->vs;
   int *slot;
   switch (index < c->info->num_system_values ? c->info->system_value_semantic_name[index] : ~0u) {
   case TGSI_SEMANTIC_INSTANCEID: slot = &vs->instance; break;
   case TGSI_SEMANTIC_VERTEXID: slot = &vs->vertex; break;
   case TGSI_SEMANTIC_VERTEXID_NOBASE: slot = &vs->vertex_nobase; break;
   case TGSI_SEMANTIC_BASEVERTEX: slot = &vs->base_vertex; break;
   default:
      c->failed = true;
      return 0;
   }
   if (*slot < 0)
      *slot = new_slots(c, 1);
   return *slot;
}

static int
source_slot(struct compiler *c, const struct tgsi_full_src_register *s, unsigned chan)
{
   const unsigned swizzle = tgsi_util_get_full_src_register_swizzle(s, chan);
   const int index = s->Register.Index;
   const unsigned buffer = s->Register.Dimension ? s->Dimension.Index : 0;
   const int known = c->step->value[s - c->step->inst.Src][chan];
   if (known >= 0)
      return known;
   if (s->Register.Indirect) {
      const int addr = c->addr + s->Indirect.Index * 4 + s->Indirect.Swizzle;
      for (unsigned i = 0; i < c->num_gathers; i++) {
         const struct gather *g = &c->gather[i];
         if (g->valid && g->addr == addr && g->index == index && g->buffer == (int)buffer)
            return g->slot + swizzle;
      }
      assert(c->failed);
      return 0;
   }
   switch (s->Register.File) {
   case TGSI_FILE_CONSTANT: return constant_slot(c, buffer, index, swizzle);
   case TGSI_FILE_INPUT: return c->in + index * 4 + swizzle;
   case TGSI_FILE_OUTPUT: return c->out + index * 4 + swizzle;
   case TGSI_FILE_TEMPORARY: return c->temp + index * 4 + swizzle;
   case TGSI_FILE_IMMEDIATE: return c->imm + index * 4 + swizzle;
   case TGSI_FILE_ADDRESS: return c->addr + index * 4 + swizzle;
   case TGSI_FILE_SYSTEM_VALUE: return system_slot(c, index);
   default:
      c->failed = true;
      return 0;
   }
}

static bool
supported_source(const struct tgsi_full_src_register *s, enum tgsi_opcode_type type)
{
   if (s->Register.Dimension && (s->Dimension.Indirect || s->Dimension.Dimension ||
                                 (s->Register.File != TGSI_FILE_CONSTANT && s->Dimension.Index)))
      return false;
   if (s->Register.File == TGSI_FILE_CONSTANT && s->Register.Dimension && s->Dimension.Index >= PIPE_MAX_CONSTANT_BUFFERS)
      return false;
   if (s->Register.Indirect && (s->Register.File != TGSI_FILE_CONSTANT || s->Indirect.File != TGSI_FILE_ADDRESS))
      return false;
   if (!s->Register.Indirect && s->Register.Index < 0)
      return false;
   return !(s->Register.Negate || s->Register.Absolute) || type == TGSI_TYPE_FLOAT || type == TGSI_TYPE_UNTYPED;
}

/* Read the four vectors that an address register selects, and turn them into channels. */
static void
fetch_indirect(struct compiler *c, const struct tgsi_full_src_register *s)
{
   const int addr = c->addr + s->Indirect.Index * 4 + s->Indirect.Swizzle;
   const int index = s->Register.Index;
   const unsigned buffer = s->Register.Dimension ? s->Dimension.Index : 0;
   struct gather *g = NULL;
   for (unsigned i = 0; i < c->num_gathers; i++) {
      if (c->gather[i].addr == addr && c->gather[i].index == index && c->gather[i].buffer == (int)buffer) {
         if (c->gather[i].valid)
            return;
         g = &c->gather[i];
      }
   }
   if (!g) {
      if (c->num_gathers == MAX_GATHERS) {
         c->failed = true;
         return;
      }
      g = &c->gather[c->num_gathers++];
      *g = (struct gather){.slot = new_slots(c, 4), .addr = addr, .index = index, .buffer = buffer};
   }
   g->valid = true;
   c->vs->indirect_buffers |= 1u << buffer;
   c->pointers = false;

   struct x86_function *f = c->f;
   write_back(c, addr);
   lea_pointer(f, gpr(reg_CX), memory(c->zero));
   int r[4];
   for (unsigned i = 0; i < 4; i++) {
      r[i] = grab(c);
      x86_mov(f, gpr(reg_AX), x86_make_disp(memory(addr), i * 4));
      if (index)
         x86_add_imm(f, gpr(reg_AX), index);
      x86_mov(f, gpr(reg_DX), gpr(reg_AX));
      x86_shl_imm(f, gpr(reg_DX), 4);
      add_pointer(f, gpr(reg_DX), head(offsetof(struct head, base) + buffer * sizeof(char *)));
      x86_cmp(f, gpr(reg_AX), head(offsetof(struct head, vectors) + buffer * sizeof(unsigned)));
      x64_rexw(f);
      x86_cmovcc(f, gpr(reg_DX), gpr(reg_CX), cc_AE); /* Zero behind the end */
      sse_movups(f, xmm(r[i]), x86_deref(gpr(reg_DX)));
   }
   const int t = grab(c), u = grab(c);
   sse_movaps(f, xmm(t), xmm(r[0]));
   sse_unpcklps(f, xmm(r[0]), xmm(r[1])); /* x0 x1 y0 y1 */
   sse_unpckhps(f, xmm(t), xmm(r[1]));    /* z0 z1 w0 w1 */
   sse_movaps(f, xmm(u), xmm(r[2]));
   sse_unpcklps(f, xmm(r[2]), xmm(r[3]));
   sse_unpckhps(f, xmm(u), xmm(r[3]));
   sse_movaps(f, xmm(r[1]), xmm(r[0]));
   sse_movlhps(f, xmm(r[0]), xmm(r[2]));  /* x */
   sse_movhlps(f, xmm(r[2]), xmm(r[1]));  /* y */
   sse_movaps(f, xmm(r[3]), xmm(t));
   sse_movlhps(f, xmm(t), xmm(u));        /* z */
   sse_movhlps(f, xmm(u), xmm(r[3]));     /* w */
   release(c, r[1]);
   release(c, r[3]);
   assign(c, g->slot + 0, r[0]);
   assign(c, g->slot + 1, r[2]);
   assign(c, g->slot + 2, t);
   assign(c, g->slot + 3, u);
}

/* A copy of a source with its modifiers, in a locked register */
static int
load(struct compiler *c, const struct tgsi_full_src_register *s, unsigned chan)
{
   const int r = copy(c, source_slot(c, s, chan));
   if (s->Register.Absolute)
      sse_andps(c->f, xmm(r), place(c, c->abs));
   if (s->Register.Negate)
      sse_xorps(c->f, xmm(r), place(c, c->sign));
   return r;
}

typedef void (*sse_op)(struct x86_function *, struct x86_reg, struct x86_reg);

/* r = r op source */
static void
apply(struct compiler *c, sse_op op, int r, const struct tgsi_full_src_register *s, unsigned chan)
{
   if (s->Register.Absolute || s->Register.Negate) {
      const int t = load(c, s, chan);
      op(c->f, xmm(r), xmm(t));
      release(c, t);
   } else {
      const int slot = source_slot(c, s, chan);
      op(c->f, xmm(r), place(c, slot));
   }
}

static void
with_slot(struct compiler *c, sse_op op, int r, int slot)
{
   op(c->f, xmm(r), place(c, slot));
}

/* All ones where r cc source */
static void
compare(struct compiler *c, enum sse_cc cc, int r, const struct tgsi_full_src_register *s, unsigned chan)
{
   if (!s->Register.Absolute && !s->Register.Negate) {
      const int slot = source_slot(c, s, chan);
      sse_cmpps(c->f, xmm(r), place(c, slot), cc);
      return;
   }
   const int t = load(c, s, chan);
   sse_cmpps(c->f, xmm(r), xmm(t), cc);
   release(c, t);
}

/* mask = mask ? a : b, where a and b are untouched. a is a locked register that is lost. */
static void
blend(struct compiler *c, int mask, int a, struct x86_reg b)
{
   sse_andps(c->f, xmm(a), xmm(mask));
   sse_andnps(c->f, xmm(mask), b);
   sse_orps(c->f, xmm(mask), xmm(a));
   release(c, a);
}

static int
call(struct compiler *c, helper h, int a, int b)
{
   struct x86_function *f = c->f;
   if (b >= 0)
      assign(c, c->args + 1, b);
   assign(c, c->args, a);
   forget_lost(c, c->args, 2);
   c->pointers = false;
   lea_pointer(f, gpr(reg_AX), memory(c->args + 1));
   if (X64) {
      x64_mov64(f, x86_fn_arg(f, 3), gpr(reg_AX));
      lea_pointer(f, x86_fn_arg(f, 2), memory(c->args));
      x64_mov64(f, x86_fn_arg(f, 1), x86_fn_arg(f, 2)); /* The result replaces the first argument */
      call_address(f, (uintptr_t)h);
   } else {
      x86_push(f, gpr(reg_AX));
      x86_lea(f, gpr(reg_AX), memory(c->args));
      x86_push(f, gpr(reg_AX));
      x86_push(f, gpr(reg_AX));
      call_address(f, (uintptr_t)h);
      x86_add_imm(f, gpr(reg_SP), 12);
      f->stack_offset -= 12;
   }
   return copy(c, c->args);
}

/* Not round_up without SSE4.1 */
static void
round_register(struct compiler *c, int r, enum sse_round mode)
{
   struct x86_function *f = c->f;
   if (c->sse41) {
      sse41_roundps(f, xmm(r), xmm(r), mode);
      return;
   }
   const int u = grab(c), m = grab(c);
   if (mode == round_nearest)
      sse2_cvtps2dq(f, xmm(u), xmm(r));
   else
      sse2_cvttps2dq(f, xmm(u), xmm(r));
   sse2_cvtdq2ps(f, xmm(u), xmm(u));
   if (mode == round_down) {
      sse_movaps(f, xmm(m), xmm(r));
      sse_cmpps(f, xmm(m), xmm(u), cc_LessThan);
      with_slot(c, sse_andps, m, c->one);
      sse_subps(f, xmm(u), xmm(m));
   }
   /* Numbers from 2^23 on have no fraction, and the conversion fails for the largest ones. */
   sse_movaps(f, xmm(m), xmm(r));
   with_slot(c, sse_andps, m, c->abs);
   sse_cmpps(f, xmm(m), place(c, c->big), cc_LessThan);
   sse_andps(f, xmm(u), xmm(m));
   sse_andnps(f, xmm(m), xmm(r));
   sse_orps(f, xmm(u), xmm(m));
   with_slot(c, sse_andps, r, c->sign); /* Keeps -0 */
   sse_orps(f, xmm(r), xmm(u));
   release(c, u);
   release(c, m);
}

/* A rounded copy of a source, in a locked register */
static int
load_rounded(struct compiler *c, const struct tgsi_full_src_register *s, unsigned chan, enum sse_round mode)
{
   if (c->sse41 && !s->Register.Absolute && !s->Register.Negate) {
      const int slot = source_slot(c, s, chan);
      need(c, slot);
      const int r = grab(c);
      sse41_roundps(c->f, xmm(r), place(c, slot), mode);
      return r;
   }
   const int r = load(c, s, chan);
   round_register(c, r, mode);
   return r;
}

/* Integers that are not above the numbers */
static void
floor_to_int(struct compiler *c, int r)
{
   struct x86_function *f = c->f;
   if (c->sse41) {
      sse41_roundps(f, xmm(r), xmm(r), round_down);
      sse2_cvttps2dq(f, xmm(r), xmm(r));
      return;
   }
   const int t = grab(c), u = grab(c);
   sse2_cvttps2dq(f, xmm(t), xmm(r));
   sse2_cvtdq2ps(f, xmm(u), xmm(t));
   sse_cmpps(f, xmm(r), xmm(u), cc_LessThan);
   sse2_paddd(f, xmm(r), xmm(t));
   release(c, t);
   release(c, u);
}

/*
 * Results
 */

/* Results wait in slots of their own, because an instruction may read what it writes. */
static void
result(struct compiler *c, unsigned chan, int r)
{
   assign(c, c->result + chan, r);
}

static bool
masked(const struct compiler *c)
{
   return c->depth || c->loops;
}

/* Overwrites a register of the shader */
static void
write_masked(struct compiler *c, int slot, int r)
{
   if (masked(c) && !c->step->everyone) {
      const int m = copy(c, c->exec);
      blend(c, m, r, place(c, slot));
      r = m;
   }
   assign(c, slot, r);
   skip_events(c, slot);
}

static int
destination(struct compiler *c, const struct tgsi_full_dst_register *d)
{
   switch (d->Register.File) {
   case TGSI_FILE_TEMPORARY: return c->temp + d->Register.Index * 4;
   case TGSI_FILE_OUTPUT: return c->out + d->Register.Index * 4;
   case TGSI_FILE_ADDRESS: return c->addr + d->Register.Index * 4;
   default: c->failed = true; return 0;
   }
}

static void
write_channel(struct compiler *c, const struct tgsi_full_instruction *inst, int slot, int r)
{
   if (inst->Instruction.Saturate) {
      with_slot(c, sse_maxps, r, c->zero);
      with_slot(c, sse_minps, r, c->one);
   }
   write_masked(c, slot, r);
   if (inst->Dst[0].Register.File == TGSI_FILE_ADDRESS)
      forget_gathers(c, slot);
}

/* Does the instruction read a slot for the channels in the mask, except for one operand? */
static bool
reads_slot(struct compiler *c, const struct tgsi_full_instruction *inst, int slot, unsigned mask,
           int except_source, unsigned except_chan)
{
   for (unsigned i = 0; i < inst->Instruction.NumSrcRegs; i++)
      for (unsigned chan = 0; chan < 4; chan++)
         if ((mask & (1 << chan)) && !((int)i == except_source && chan == except_chan) &&
             source_slot(c, &inst->Src[i], chan) == slot)
            return true;
   return false;
}

static void
write_results(struct compiler *c, const struct tgsi_full_instruction *inst, bool same)
{
   const int base = destination(c, &inst->Dst[0]);
   const unsigned mask = inst->Dst[0].Register.WriteMask;
   for (unsigned chan = 0; chan < 4; chan++) {
      if (!(mask & (1 << chan)))
         continue;
      const bool more = same && (mask >> (chan + 1));
      const int from = c->result + (same ? 0 : chan);
      const int r = more ? copy(c, from) : take(c, from);
      write_channel(c, inst, base + chan, r);
   }
}

static void
set_slot_from(struct compiler *c, int to, int from)
{
   assign(c, to, copy(c, from));
}

static void
update_exec(struct compiler *c)
{
   const int r = copy(c, c->cond);
   if (c->loops) {
      with_slot(c, sse_andps, r, c->loop);
      with_slot(c, sse_andps, r, c->cont);
   }
   assign(c, c->exec, r);
}

static bool
compile_control(struct compiler *c, const struct tgsi_full_instruction *inst)
{
   struct x86_function *f = c->f;
   int r;
   switch (inst->Instruction.Opcode) {
   case TGSI_OPCODE_IF:
   case TGSI_OPCODE_UIF:
      if (c->depth == MAX_NESTING) {
         c->failed = true;
         return true;
      }
      if (!c->cond_stack[c->depth])
         c->cond_stack[c->depth] = new_slots(c, 1);
      r = load(c, &inst->Src[0], 0);
      if (inst->Instruction.Opcode == TGSI_OPCODE_IF) {
         sse_cmpps(f, xmm(r), place(c, c->zero), cc_NotEqual);
      } else {
         with_slot(c, sse2_pcmpeqd, r, c->zero);
         with_slot(c, sse_xorps, r, c->ones);
      }
      set_slot_from(c, c->cond_stack[c->depth++], c->cond);
      with_slot(c, sse_andps, r, c->cond);
      assign(c, c->cond, r);
      update_exec(c);
      return true;
   case TGSI_OPCODE_ELSE:
      if (!c->depth) {
         c->failed = true;
         return true;
      }
      r = copy(c, c->cond);
      with_slot(c, sse_andnps, r, c->cond_stack[c->depth - 1]);
      assign(c, c->cond, r);
      update_exec(c);
      return true;
   case TGSI_OPCODE_ENDIF:
      if (!c->depth) {
         c->failed = true;
         return true;
      }
      set_slot_from(c, c->cond, c->cond_stack[--c->depth]);
      update_exec(c);
      return true;
   case TGSI_OPCODE_BGNLOOP: {
      if (c->loops == MAX_NESTING) {
         c->failed = true;
         return true;
      }
      int *stack = c->loop_stack[c->loops];
      for (unsigned i = 0; i < 3; i++)
         if (!stack[i])
            stack[i] = new_slots(c, 1);
      set_slot_from(c, stack[0], c->loop);
      set_slot_from(c, stack[1], c->cont);
      c->loops++;
      update_exec(c);
      forget_all(c);
      forget_gathers(c, -1);
      x86_mov_imm(f, memory(stack[2]), LOOP_LIMIT);
      c->loop_label[c->loops - 1] = x86_get_label(f);
      return true;
   }
   case TGSI_OPCODE_BRK:
   case TGSI_OPCODE_CONT: {
      if (!c->loops) {
         c->failed = true;
         return true;
      }
      const int slot = inst->Instruction.Opcode == TGSI_OPCODE_BRK ? c->loop : c->cont;
      r = copy(c, c->exec);
      with_slot(c, sse_andnps, r, slot);
      assign(c, slot, r);
      update_exec(c);
      return true;
   }
   case TGSI_OPCODE_ENDLOOP: {
      if (!c->loops) {
         c->failed = true;
         return true;
      }
      const int *stack = c->loop_stack[c->loops - 1];
      set_slot_from(c, c->cont, stack[1]);
      update_exec(c);
      sse_movmskps(f, gpr(reg_AX), place(c, c->exec));
      /* The flags have to survive the stores, which do not change any. */
      forget_all(c);
      forget_gathers(c, -1);
      x86_test(f, gpr(reg_AX), gpr(reg_AX));
      const int done = x86_jcc_forward(f, cc_E);
      x86_mov(f, gpr(reg_AX), memory(stack[2]));
      x86_dec(f, gpr(reg_AX));
      x86_mov(f, memory(stack[2]), gpr(reg_AX));
      x86_jcc(f, cc_NE, c->loop_label[c->loops - 1]);
      x86_fixup_fwd_jump(f, done);
      c->loops--;
      set_slot_from(c, c->loop, stack[0]);
      update_exec(c);
      return true;
   }
   default:
      return false;
   }
}

static helper
binary_helper(enum tgsi_opcode op)
{
   switch (op) {
   case TGSI_OPCODE_UMUL: return h_umul;
   case TGSI_OPCODE_UMOD: return h_umod;
   case TGSI_OPCODE_UDIV: return h_udiv;
   case TGSI_OPCODE_IDIV: return h_idiv;
   case TGSI_OPCODE_UMIN: return h_umin;
   case TGSI_OPCODE_UMAX: return h_umax;
   case TGSI_OPCODE_IMIN: return h_imin;
   case TGSI_OPCODE_IMAX: return h_imax;
   case TGSI_OPCODE_SHL: return h_shl;
   case TGSI_OPCODE_USHR: return h_ushr;
   case TGSI_OPCODE_ISHR: return h_ishr;
   default: return NULL;
   }
}

/* Integer instructions that came with SSE4.1 */
static sse_op
integer_op(enum tgsi_opcode op)
{
   switch (op) {
   case TGSI_OPCODE_UMUL: return sse41_pmulld;
   case TGSI_OPCODE_UMIN: return sse41_pminud;
   case TGSI_OPCODE_UMAX: return sse41_pmaxud;
   case TGSI_OPCODE_IMIN: return sse41_pminsd;
   case TGSI_OPCODE_IMAX: return sse41_pmaxsd;
   default: return NULL;
   }
}

/* Like load for the first operand, without a copy if nobody needs the old value any more */
static bool
can_take(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned source, unsigned chan)
{
   const int slot = source_slot(c, &inst->Src[source], chan);
   need(c, slot);
   if (!c->tracked[slot] || find(c, slot) < 0)
      return false;
   const unsigned later = inst->Dst[0].Register.WriteMask & (0xeu << chan);
   const int written = slot - destination(c, &inst->Dst[0]);
   /* The write to the destination does not count as the end if a mask keeps some of the values. */
   const bool replaced = !masked(c) && written >= 0 && written < 4 && (inst->Dst[0].Register.WriteMask & (1 << written));
   return (replaced || distance(c, slot, c->now + 1) == FAR) &&
          !reads_slot(c, inst, slot, later | (1 << chan), source, chan);
}

static int
take_modified(struct compiler *c, const struct tgsi_full_src_register *s, unsigned chan)
{
   const int r = take(c, source_slot(c, s, chan));
   if (s->Register.Absolute)
      sse_andps(c->f, xmm(r), place(c, c->abs));
   if (s->Register.Negate)
      sse_xorps(c->f, xmm(r), place(c, c->sign));
   return r;
}

static int
load_first(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned source, unsigned chan)
{
   const struct tgsi_full_src_register *s = &inst->Src[source];
   return can_take(c, inst, source, chan) ? take_modified(c, s, chan) : load(c, s, chan);
}

/* Is a slot in a register, and will only this instruction read it? */
static bool
ends_here(struct compiler *c, int slot)
{
   need(c, slot);
   return c->tracked[slot] && find(c, slot) >= 0 && distance(c, slot, c->now + 1) == FAR;
}

/* Like load_first for an instruction with one result, that still reads the channels in the mask */
static int
load_scalar(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned source, unsigned chan, unsigned mask)
{
   const struct tgsi_full_src_register *s = &inst->Src[source];
   const int slot = source_slot(c, s, chan);
   return ends_here(c, slot) && !reads_slot(c, inst, slot, mask, source, chan) ? take_modified(c, s, chan) :
                                                                                 load(c, s, chan);
}

/* A part of a dot product. The mask has this channel and the later ones. */
static int
product(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned chan, unsigned mask)
{
   const struct tgsi_full_src_register *a = &inst->Src[0], *b = &inst->Src[1];
   const int slot = source_slot(c, a, chan);
   int r;
   if (slot == source_slot(c, b, chan) && a->Register.Absolute == b->Register.Absolute &&
       a->Register.Negate == b->Register.Negate) { /* A square does not depend on the sign. */
      const bool last = ends_here(c, slot) && !reads_slot(c, inst, slot, mask & ~(1u << chan), -1, 0);
      r = last ? take(c, slot) : copy(c, slot);
      sse_mulps(c->f, xmm(r), xmm(r));
   } else {
      r = load_scalar(c, inst, 0, chan, mask);
      apply(c, sse_mulps, r, b, chan);
   }
   return r;
}

/* Which source of a sum or product should be loaded first? One that is not needed any more, or one
 * from memory if the other is in a register.
 */
static unsigned
first_source(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned chan)
{
   if (can_take(c, inst, 0, chan))
      return 0;
   if (can_take(c, inst, 1, chan))
      return 1;
   const struct tgsi_full_src_register *a = &inst->Src[0];
   return !a->Register.Absolute && !a->Register.Negate && find(c, source_slot(c, a, chan)) >= 0 &&
          find(c, source_slot(c, &inst->Src[1], chan)) < 0;
}

/* One channel of an instruction that treats all channels alike. -1 if it is another one. */
static int
compile_channel(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned chan)
{
   struct x86_function *f = c->f;
   const struct tgsi_full_src_register *a = &inst->Src[0], *b = &inst->Src[1], *d = &inst->Src[2];
   const enum tgsi_opcode op = inst->Instruction.Opcode;
   int r, m, t;
   switch (op) {
   case TGSI_OPCODE_MOV:
   case TGSI_OPCODE_UARL:
      return load_first(c, inst, 0, chan);
   case TGSI_OPCODE_ADD:
      t = first_source(c, inst, chan);
      r = load_first(c, inst, t, chan);
      apply(c, sse_addps, r, t ? a : b, chan);
      return r;
   case TGSI_OPCODE_MUL:
      t = first_source(c, inst, chan);
      r = load_first(c, inst, t, chan);
      apply(c, sse_mulps, r, t ? a : b, chan);
      return r;
   case TGSI_OPCODE_DIV: r = load_first(c, inst, 0, chan); apply(c, sse_divps, r, b, chan); return r;
   case TGSI_OPCODE_MIN: r = load_first(c, inst, 0, chan); apply(c, sse_minps, r, b, chan); return r;
   case TGSI_OPCODE_MAX: r = load_first(c, inst, 0, chan); apply(c, sse_maxps, r, b, chan); return r;
   case TGSI_OPCODE_MAD:
      t = first_source(c, inst, chan);
      r = load_first(c, inst, t, chan);
      apply(c, sse_mulps, r, t ? a : b, chan);
      apply(c, sse_addps, r, d, chan);
      return r;
   case TGSI_OPCODE_LRP: /* b * a + d * (1 - a), exact at both ends */
      r = load(c, b, chan);
      apply(c, sse_mulps, r, a, chan);
      t = copy(c, c->one);
      apply(c, sse_subps, t, a, chan);
      apply(c, sse_mulps, t, d, chan);
      sse_addps(f, xmm(r), xmm(t));
      release(c, t);
      return r;
   case TGSI_OPCODE_SLT:
   case TGSI_OPCODE_SGT:
   case TGSI_OPCODE_SLE:
   case TGSI_OPCODE_SGE:
   case TGSI_OPCODE_SEQ:
   case TGSI_OPCODE_SNE:
   case TGSI_OPCODE_FSLT:
   case TGSI_OPCODE_FSGE:
   case TGSI_OPCODE_FSEQ:
   case TGSI_OPCODE_FSNE: {
      const bool swap = op == TGSI_OPCODE_SGT || op == TGSI_OPCODE_SGE || op == TGSI_OPCODE_FSGE;
      const enum sse_cc cc = op == TGSI_OPCODE_SLT || op == TGSI_OPCODE_SGT || op == TGSI_OPCODE_FSLT ? cc_LessThan :
                             op == TGSI_OPCODE_SEQ || op == TGSI_OPCODE_FSEQ ? cc_Equal :
                             op == TGSI_OPCODE_SNE || op == TGSI_OPCODE_FSNE ? cc_NotEqual : cc_LessThanEqual;
      r = load(c, swap ? b : a, chan);
      compare(c, cc, r, swap ? a : b, chan);
      if (op != TGSI_OPCODE_FSLT && op != TGSI_OPCODE_FSGE && op != TGSI_OPCODE_FSEQ && op != TGSI_OPCODE_FSNE)
         with_slot(c, sse_andps, r, c->one);
      return r;
   }
   case TGSI_OPCODE_SSG:
      r = load(c, a, chan);
      m = grab(c);
      sse_movaps(f, xmm(m), xmm(r));
      sse_cmpps(f, xmm(m), place(c, c->zero), cc_NotEqual);
      t = grab(c); /* NaN gives zero */
      sse_movaps(f, xmm(t), xmm(r));
      sse_cmpps(f, xmm(t), xmm(t), cc_Ordered);
      sse_andps(f, xmm(m), xmm(t));
      release(c, t);
      with_slot(c, sse_andps, r, c->sign);
      with_slot(c, sse_orps, r, c->one);
      sse_andps(f, xmm(r), xmm(m));
      release(c, m);
      return r;
   case TGSI_OPCODE_CMP:
      m = load(c, a, chan);
      sse_cmpps(f, xmm(m), place(c, c->zero), cc_LessThan);
      r = load(c, b, chan);
      t = load(c, d, chan);
      blend(c, m, r, xmm(t));
      release(c, t);
      return m;
   case TGSI_OPCODE_UCMP:
      m = load(c, a, chan);
      with_slot(c, sse2_pcmpeqd, m, c->zero);
      r = load(c, d, chan);
      t = load(c, b, chan);
      blend(c, m, r, xmm(t));
      release(c, t);
      return m;
   case TGSI_OPCODE_FLR: return load_rounded(c, a, chan, round_down);
   case TGSI_OPCODE_TRUNC: return load_rounded(c, a, chan, round_zero);
   case TGSI_OPCODE_ROUND: return load_rounded(c, a, chan, round_nearest);
   case TGSI_OPCODE_CEIL:
      if (c->sse41)
         return load_rounded(c, a, chan, round_up);
      r = load(c, a, chan);
      with_slot(c, sse_xorps, r, c->sign);
      round_register(c, r, round_down);
      with_slot(c, sse_xorps, r, c->sign);
      return r;
   case TGSI_OPCODE_FRC:
      m = load_rounded(c, a, chan, round_down);
      r = load(c, a, chan);
      sse_subps(f, xmm(r), xmm(m));
      release(c, m);
      return r;
   case TGSI_OPCODE_ARL: r = load(c, a, chan); floor_to_int(c, r); return r;
   case TGSI_OPCODE_ARR:
      r = load(c, a, chan);
      with_slot(c, sse_addps, r, c->half);
      floor_to_int(c, r);
      return r;
   case TGSI_OPCODE_F2I: r = load(c, a, chan); sse2_cvttps2dq(f, xmm(r), xmm(r)); return r;
   case TGSI_OPCODE_I2F: r = load(c, a, chan); sse2_cvtdq2ps(f, xmm(r), xmm(r)); return r;
   case TGSI_OPCODE_U2F: return call(c, h_u2f, load(c, a, chan), -1);
   case TGSI_OPCODE_F2U: return call(c, h_f2u, load(c, a, chan), -1);
   case TGSI_OPCODE_AND: r = load(c, a, chan); apply(c, sse_andps, r, b, chan); return r;
   case TGSI_OPCODE_OR: r = load(c, a, chan); apply(c, sse_orps, r, b, chan); return r;
   case TGSI_OPCODE_XOR: r = load(c, a, chan); apply(c, sse_xorps, r, b, chan); return r;
   case TGSI_OPCODE_NOT: r = load(c, a, chan); with_slot(c, sse_xorps, r, c->ones); return r;
   case TGSI_OPCODE_UADD: r = load(c, a, chan); apply(c, sse2_paddd, r, b, chan); return r;
   case TGSI_OPCODE_INEG: r = copy(c, c->zero); apply(c, sse2_psubd, r, a, chan); return r;
   case TGSI_OPCODE_USEQ: r = load(c, a, chan); apply(c, sse2_pcmpeqd, r, b, chan); return r;
   case TGSI_OPCODE_USNE:
      r = load(c, a, chan);
      apply(c, sse2_pcmpeqd, r, b, chan);
      with_slot(c, sse_xorps, r, c->ones);
      return r;
   case TGSI_OPCODE_ISLT: r = load(c, b, chan); apply(c, sse2_pcmpgtd, r, a, chan); return r;
   case TGSI_OPCODE_ISGE:
      r = load(c, b, chan);
      apply(c, sse2_pcmpgtd, r, a, chan);
      with_slot(c, sse_xorps, r, c->ones);
      return r;
   case TGSI_OPCODE_USLT:
   case TGSI_OPCODE_USGE:
      r = load(c, b, chan);
      with_slot(c, sse_xorps, r, c->sign);
      t = load(c, a, chan);
      with_slot(c, sse_xorps, t, c->sign);
      sse2_pcmpgtd(f, xmm(r), xmm(t));
      release(c, t);
      if (op == TGSI_OPCODE_USGE)
         with_slot(c, sse_xorps, r, c->ones);
      return r;
   case TGSI_OPCODE_UMAD:
      r = load(c, a, chan);
      if (c->sse41)
         apply(c, sse41_pmulld, r, b, chan);
      else
         r = call(c, h_umul, r, load(c, b, chan));
      apply(c, sse2_paddd, r, d, chan);
      return r;
   default:
      if (c->sse41 && integer_op(op)) {
         r = load_first(c, inst, 0, chan);
         apply(c, integer_op(op), r, b, chan);
         return r;
      }
      if (binary_helper(op)) {
         r = load(c, a, chan);
         return call(c, binary_helper(op), r, load(c, b, chan));
      }
      return -1;
   }
}

/* Instructions with one result for all channels. -1 if it is another one. */
static int
compile_scalar(struct compiler *c, const struct tgsi_full_instruction *inst)
{
   struct x86_function *f = c->f;
   const struct tgsi_full_src_register *a = &inst->Src[0], *b = &inst->Src[1];
   int r, t;
   unsigned size = 0;
   switch (inst->Instruction.Opcode) {
   case TGSI_OPCODE_DP4: size++; FALLTHROUGH;
   case TGSI_OPCODE_DP3: size++; FALLTHROUGH;
   case TGSI_OPCODE_DP2:
      size += 2;
      r = product(c, inst, 0, (1u << size) - 1);
      for (unsigned i = 1; i < size; i++) {
         t = product(c, inst, i, ((1u << size) - 1) & (~0u << i));
         sse_addps(f, xmm(r), xmm(t));
         release(c, t);
      }
      return r;
   case TGSI_OPCODE_RCP: r = copy(c, c->one); apply(c, sse_divps, r, a, 0); return r;
   case TGSI_OPCODE_SQRT: r = load_scalar(c, inst, 0, 0, 1); sse_sqrtps(f, xmm(r), xmm(r)); return r;
   case TGSI_OPCODE_RSQ:
      t = load_scalar(c, inst, 0, 0, 1);
      sse_sqrtps(f, xmm(t), xmm(t));
      r = copy(c, c->one);
      sse_divps(f, xmm(r), xmm(t));
      release(c, t);
      return r;
   case TGSI_OPCODE_EX2: return call(c, h_ex2, load(c, a, 0), -1);
   case TGSI_OPCODE_LG2: return call(c, h_lg2, load(c, a, 0), -1);
   case TGSI_OPCODE_SIN: return call(c, h_sin, load(c, a, 0), -1);
   case TGSI_OPCODE_COS: return call(c, h_cos, load(c, a, 0), -1);
   case TGSI_OPCODE_POW:
      r = load(c, a, 0);
      return call(c, h_pow, r, load(c, b, 0));
   default:
      return -1;
   }
}

/* Old instructions whose channels all differ */
static bool
compile_special(struct compiler *c, const struct tgsi_full_instruction *inst)
{
   struct x86_function *f = c->f;
   const struct tgsi_full_src_register *a = &inst->Src[0], *b = &inst->Src[1];
   const unsigned mask = inst->Dst[0].Register.WriteMask;
   int r, t;
   switch (inst->Instruction.Opcode) {
   case TGSI_OPCODE_LIT:
      if (mask & 4) {
         r = load(c, a, 1);
         r = call(c, h_lit, r, load(c, a, 3));
         t = copy(c, c->zero);
         compare(c, cc_LessThan, t, a, 0);
         sse_andps(f, xmm(r), xmm(t));
         release(c, t);
         result(c, 2, r);
      }
      if (mask & 2) {
         r = load(c, a, 0);
         with_slot(c, sse_maxps, r, c->zero);
         result(c, 1, r);
      }
      break;
   case TGSI_OPCODE_EXP:
      if (mask & 1) {
         r = load_rounded(c, a, 0, round_down);
         result(c, 0, call(c, h_ex2, r, -1));
      }
      if (mask & 2) {
         t = load_rounded(c, a, 0, round_down);
         r = load(c, a, 0);
         sse_subps(f, xmm(r), xmm(t));
         release(c, t);
         result(c, 1, r);
      }
      if (mask & 4)
         result(c, 2, call(c, h_ex2, load(c, a, 0), -1));
      break;
   case TGSI_OPCODE_LOG:
      if (!(mask & 7))
         break; /* Then the source counts as unused, and may not have been fetched. */
      r = load(c, a, 0);
      with_slot(c, sse_andps, r, c->abs);
      result(c, 2, call(c, h_lg2, r, -1));
      if (mask & 3) {
         r = copy(c, c->result + 2);
         round_register(c, r, round_down);
         result(c, 0, r);
      }
      if (mask & 2) {
         t = call(c, h_ex2, copy(c, c->result), -1);
         r = load(c, a, 0);
         with_slot(c, sse_andps, r, c->abs);
         sse_divps(f, xmm(r), xmm(t));
         release(c, t);
         result(c, 1, r);
      }
      break;
   case TGSI_OPCODE_DST:
      if (mask & 2) {
         r = load(c, a, 1);
         apply(c, sse_mulps, r, b, 1);
         result(c, 1, r);
      }
      if (mask & 4)
         result(c, 2, load(c, a, 2));
      if (mask & 8)
         result(c, 3, load(c, b, 3));
      if (mask & 1)
         result(c, 0, copy(c, c->one));
      return true;
   default:
      return false;
   }
   /* LIT, EXP and LOG */
   if (mask & 8)
      result(c, 3, copy(c, c->one));
   if ((mask & 1) && inst->Instruction.Opcode == TGSI_OPCODE_LIT)
      result(c, 0, copy(c, c->one));
   return true;
}

static bool
texture_supported(const struct tgsi_full_instruction *inst)
{
   const struct tgsi_full_src_register *unit = &inst->Src[1];
   if (inst->Instruction.NumSrcRegs != 2 || inst->Texture.NumOffsets || unit->Register.File != TGSI_FILE_SAMPLER ||
       unit->Register.Indirect || unit->Register.Dimension || unit->Register.Index < 0 || unit->Register.Index > 31)
      return false;
   switch (inst->Texture.Texture) {
   case TGSI_TEXTURE_1D:
   case TGSI_TEXTURE_2D:
   case TGSI_TEXTURE_RECT:
   case TGSI_TEXTURE_3D:
   case TGSI_TEXTURE_CUBE:
   case TGSI_TEXTURE_SHADOW1D:
   case TGSI_TEXTURE_SHADOW2D:
   case TGSI_TEXTURE_SHADOWRECT:
   case TGSI_TEXTURE_SHADOWCUBE:
      break;
   default:
      return false;
   }
   switch (inst->Instruction.Opcode) {
   case TGSI_OPCODE_TXF:
      return inst->Texture.Texture != TGSI_TEXTURE_CUBE && !tgsi_is_shadow_target(inst->Texture.Texture);
   case TGSI_OPCODE_TXL:
   case TGSI_OPCODE_TXB:
      return inst->Texture.Texture != TGSI_TEXTURE_SHADOWCUBE;
   case TGSI_OPCODE_TEX:
      return true;
   default:
      return false;
   }
}

static void
read_texture(struct tgsi_sampler *sampler, float (*out)[4], float (*in)[4], unsigned what)
{
   static const float none[4];
   static const int8_t offset[3];
   const unsigned unit = what & 0xff, target = what >> 8 & 0xff, op = what >> 16;
   if (!sampler) {
      memset(out, 0, 4 * sizeof(*out));
      return;
   }
   if (op == TGSI_OPCODE_TXF) {
      int at[4][4];
      memcpy(at, in, sizeof(at));
      sampler->get_texel(sampler, unit, at[0], at[1], at[2], at[3], offset, out);
      return;
   }
   const bool cube = target == TGSI_TEXTURE_CUBE || target == TGSI_TEXTURE_SHADOWCUBE;
   const enum tgsi_sampler_control control = op == TGSI_OPCODE_TXL ? TGSI_SAMPLER_LOD_EXPLICIT :
                                             op == TGSI_OPCODE_TXB ? TGSI_SAMPLER_LOD_BIAS : TGSI_SAMPLER_LOD_NONE;
   sampler->get_samples(sampler, unit, unit, in[0], in[1], in[2], cube ? in[3] : none,
                        control == TGSI_SAMPLER_LOD_NONE ? none : in[3], NULL, offset, control, out);
}

static void
compile_texture(struct compiler *c, const struct tgsi_full_instruction *inst)
{
   struct x86_function *f = c->f;
   const unsigned used = tgsi_util_get_src_usage_mask(inst->Instruction.Opcode, 0, TGSI_WRITEMASK_XYZW,
                                                      TGSI_SWIZZLE_X, TGSI_SWIZZLE_Y, TGSI_SWIZZLE_Z, TGSI_SWIZZLE_W,
                                                      inst->Texture.Texture, TGSI_TEXTURE_UNKNOWN);
   for (unsigned chan = 0; chan < 4; chan++)
      assign(c, c->coords + chan, used & (1 << chan) ? load(c, &inst->Src[0], chan) : copy(c, c->zero));
   forget_lost(c, c->coords, 4);
   forget_lost(c, c->result, 4);
   c->pointers = false;
   x86_mov_reg_imm(f, gpr(reg_AX), inst->Src[1].Register.Index | inst->Texture.Texture << 8 |
                                   inst->Instruction.Opcode << 16);
   if (X64) {
      x64_mov64(f, x86_fn_arg(f, 4), gpr(reg_AX));
      lea_pointer(f, gpr(reg_AX), memory(c->coords));
      x64_mov64(f, x86_fn_arg(f, 3), gpr(reg_AX));
      lea_pointer(f, x86_fn_arg(f, 2), memory(c->result));
      mov_pointer(f, x86_fn_arg(f, 1), head(offsetof(struct head, sampler)));
      call_address(f, (uintptr_t)read_texture);
   } else {
      x86_push(f, gpr(reg_AX));
      x86_lea(f, gpr(reg_AX), memory(c->coords));
      x86_push(f, gpr(reg_AX));
      x86_lea(f, gpr(reg_AX), memory(c->result));
      x86_push(f, gpr(reg_AX));
      x86_mov(f, gpr(reg_AX), head(offsetof(struct head, sampler)));
      x86_push(f, gpr(reg_AX));
      call_address(f, (uintptr_t)read_texture);
      x86_add_imm(f, gpr(reg_SP), 16);
      f->stack_offset -= 16;
   }
}

static void
compile_instruction(struct compiler *c, const struct tgsi_full_instruction *inst)
{
   const enum tgsi_opcode op = inst->Instruction.Opcode;
   if (op == TGSI_OPCODE_NOP)
      return;
   for (unsigned i = 0; i < inst->Instruction.NumSrcRegs; i++) {
      bool gather = false;
      for (unsigned chan = 0; chan < 4; chan++)
         gather |= inst->Src[i].Register.Indirect && c->step->value[i][chan] < 0;
      if (gather)
         fetch_indirect(c, &inst->Src[i]);
   }
   if (c->failed || (!inst->Instruction.Texture && compile_control(c, inst)))
      return;
   if (inst->Instruction.NumDstRegs != 1 || inst->Dst[0].Register.Indirect ||
       inst->Dst[0].Register.Dimension || inst->Dst[0].Register.Index < 0) {
      c->failed = true;
      return;
   }
   bool same = false;
   unsigned waiting = 0;
   if (inst->Instruction.Texture) {
      compile_texture(c, inst);
   } else if (!compile_special(c, inst)) {
      int r = compile_scalar(c, inst);
      if (r >= 0) {
         same = true;
         result(c, 0, r);
      } else {
         for (unsigned chan = 0; chan < 4 && !c->failed; chan++) {
            if (!(inst->Dst[0].Register.WriteMask & (1 << chan)))
               continue;
            r = compile_channel(c, inst, chan);
            if (r < 0) {
               c->failed = true;
               return;
            }
            const int slot = destination(c, &inst->Dst[0]) + chan;
            const unsigned later = inst->Dst[0].Register.WriteMask & (0xeu << chan);
            /* A new address changes what the other channels would read with it. */
            if (inst->Dst[0].Register.File == TGSI_FILE_ADDRESS || reads_slot(c, inst, slot, later, -1, 0)) {
               result(c, chan, r);
               waiting |= 1 << chan;
            } else {
               write_channel(c, inst, slot, r);
            }
         }
         for (unsigned chan = 0; chan < 4 && !c->failed; chan++)
            if (waiting & (1 << chan))
               write_channel(c, inst, destination(c, &inst->Dst[0]) + chan, take(c, c->result + chan));
         return;
      }
   }
   if (!c->failed)
      write_results(c, inst, same);
}

/*
 * Around the shader
 */

/* Is this the first half of an output, and the other one zero? */
static bool
zero_behind(const struct compiler *c, unsigned half)
{
   const int *slot = &c->out_slot[half * 2];
   return !(half & 1) && slot[2] == c->zero && slot[3] == c->zero;
}

/* The outputs that are nothing but inputs */
static void
copy_inputs(struct compiler *c)
{
   struct x86_function *f = c->f;
   const unsigned halves = c->info->num_outputs * 2;
   unsigned n = 0;
   for (unsigned i = 0; i < halves; i++)
      n += c->copied[i] != 0;
   if (!n)
      return;
   mov_pointer(f, gpr(reg_AX), head(offsetof(struct head, in)));
   mov_pointer(f, gpr(reg_CX), head(offsetof(struct head, out)));
   mov_pointer(f, gpr(reg_DX), head(offsetof(struct head, in_stride)));
   mov_pointer(f, gpr(reg_BX), head(offsetof(struct head, out_stride)));
   for (unsigned v = 0; v < 4; v++) {
      if (v) {
         add_pointer(f, gpr(reg_AX), gpr(reg_DX));
         add_pointer(f, gpr(reg_CX), gpr(reg_BX));
      }
      /* All loads are before the stores. Input and output often have the same place in a page, and
       * then the processor takes a load for one of what was just stored.
       */
      for (unsigned first = 0, next; first < halves; first = next) {
         unsigned char held[NUM_REGS];
         unsigned regs = 0;
         for (next = first; next < halves; next++) {
            unsigned r = 0;
            while (r < regs && held[r] != c->copied[next])
               r++;
            if (!c->copied[next] || r < regs)
               continue;
            if (regs == NUM_REGS)
               break;
            held[regs++] = c->copied[next];
            c->touched |= 1u << r;
            sse2_movsd(f, xmm(r), x86_make_disp(gpr(reg_AX), (c->copied[next] - 1) * 8));
         }
         for (unsigned i = first; i < next; i++) {
            unsigned r = 0;
            while (r < regs && held[r] != c->copied[i])
               r++;
            if (!c->copied[i])
               continue;
            const struct x86_reg to = x86_make_disp(gpr(reg_CX), i * 8);
            if (zero_behind(c, i))
               sse_movaps(f, to, xmm(r)); /* The load has cleared the other half. */
            else
               sse_movlps(f, to, xmm(r));
         }
      }
   }
}

/* Two channels for four vertices. x is a locked register that is lost. */
static void
store_pair(struct compiler *c, int x, struct x86_reg y, int at)
{
   struct x86_function *f = c->f;
   const int t = grab(c);
   sse_movaps(f, xmm(t), xmm(x));
   sse_unpcklps(f, xmm(x), y); /* x0 y0 x1 y1 */
   sse_unpckhps(f, xmm(t), y); /* x2 y2 x3 y3 */
   sse_movlps(f, x86_make_disp(gpr(reg_AX), at), xmm(x));
   sse_movhps(f, x86_make_disp(gpr(reg_CX), at), xmm(x));
   sse_movlps(f, x86_make_disp(gpr(reg_DX), at), xmm(t));
   sse_movhps(f, x86_make_disp(gpr(reg_BX), at), xmm(t));
   release(c, x);
   release(c, t);
}

/* The same for two slots that are still needed */
static void
store_slots(struct compiler *c, int x, int y, int at)
{
   const int r = copy(c, x);
   const int second = find(c, y);
   const int s = second < 0 ? copy(c, y) : second;
   const bool locked = c->reg[s].locked;
   c->reg[s].locked = true;
   store_pair(c, r, xmm(s), at);
   c->reg[s].locked = locked;
   if (second < 0)
      release(c, s);
}

static void
call_outside(struct head *h)
{
   const unsigned left = (h->end - h->out) / h->out_stride;
   h->clip->outside(h->clip->cookie, h->out, MIN2(left, 4));
}

/* Is |a| < limit? Only vertices exactly on a side are then tested once more outside, and NaN. */
static void
test_sides(struct compiler *c, int *all, int a, struct x86_reg limit)
{
   const int r = copy(c, a);
   with_slot(c, sse_andps, r, c->abs);
   sse_cmpps(c->f, xmm(r), limit, cc_LessThan);
   if (*all < 0) {
      *all = r;
   } else {
      sse_andps(c->f, xmm(*all), xmm(r));
      release(c, r);
   }
}

/* Is a - b, or a + b, not below zero? */
static void
test_inside(struct compiler *c, int *all, sse_op op, int a, int b)
{
   const int t = copy(c, c->zero);
   if (b >= 0) {
      const int r = copy(c, a);
      with_slot(c, op, r, b);
      sse_cmpps(c->f, xmm(t), xmm(r), cc_LessThanEqual);
      release(c, r);
   } else {
      sse_cmpps(c->f, xmm(t), place(c, a), cc_LessThanEqual);
   }
   sse_andps(c->f, xmm(*all), xmm(t));
   release(c, t);
}

/* The position is in its output slots, clipped and transformed as in draw_cliptest_tmp.h. */
static void
write_position(struct compiler *c)
{
   struct x86_function *f = c->f;
   static const enum x86_reg_name v[4] = {reg_AX, reg_CX, reg_DX, reg_BX};
   const int at = c->options->position * 16;
   const int *pos = &c->out_slot[c->options->position * 4];
   const int header = -(int)offsetof(struct vertex_header, data);
   const int clip = header + (int)offsetof(struct vertex_header, clip_pos);
   struct vertex_header h;
   int bits;
   memset(&h, 0, sizeof(h));
   h.edgeflag = 1;
   h.vertex_id = UNDEFINED_VERTEX_ID;
   memcpy(&bits, &h, 4);
   for (unsigned i = 0; i < 4; i++)
      x86_mov_imm(f, x86_make_disp(gpr(v[i]), header), bits);
   for (unsigned i = 0; i < 4; i++)
      c->tracked[pos[i]] = false; /* Needed again */
   for (unsigned i = 0; i < 4; i += 2)
      store_slots(c, pos[i], pos[i + 1], clip + i * 4);

   int all = -1;
   const int z = pos[2], w = pos[3], limit = copy(c, w);
   if (c->options->guard_band) /* Twice as wide */
      sse_addps(f, xmm(limit), xmm(limit));
   test_sides(c, &all, pos[0], xmm(limit));
   test_sides(c, &all, pos[1], xmm(limit));
   release(c, limit);
   test_inside(c, &all, sse_subps, w, z);
   test_inside(c, &all, sse_addps, z, c->options->half_z ? -1 : w);
   sse_movmskps(f, gpr(reg_DI), xmm(all));
   release(c, all);
   x86_cmp_imm(f, gpr(reg_DI), 15);
   const int outside = x86_jcc_forward(f, cc_NE);

   /* Whatever happens to the registers here is forgotten where the ways meet. */
   struct cached before[NUM_REGS];
   memcpy(before, c->reg, sizeof(before));
   const int r = copy(c, c->one);
   with_slot(c, sse_divps, r, w);
   assign(c, c->args, r);
   for (unsigned i = 0; i < 3; i++) {
      const int p = take(c, pos[i]);
      with_slot(c, sse_mulps, p, c->args);
      with_slot(c, sse_mulps, p, c->vs->viewport + i);
      with_slot(c, sse_addps, p, c->vs->viewport + 3 + i);
      assign(c, c->result + i, p);
   }
   for (unsigned i = 0; i < 2; i++) {
      const int x = take(c, c->result + i * 2), y = take(c, i ? c->args : c->result + 1);
      store_pair(c, x, xmm(y), at + i * 8);
      release(c, y);
   }
   const int done = x86_jmp_forward(f);

   x86_fixup_fwd_jump(f, outside);
   memcpy(c->reg, before, sizeof(before));
   for (unsigned i = 0; i < 4; i += 2)
      store_slots(c, pos[i], pos[i + 1], at + i * 4);
   if (X64) {
      x64_mov64(f, x86_fn_arg(f, 1), gpr(reg_SI));
      call_address(f, (uintptr_t)call_outside);
   } else {
      x86_push(f, gpr(reg_SI));
      call_address(f, (uintptr_t)call_outside);
      x86_add_imm(f, gpr(reg_SP), 4);
      f->stack_offset -= 4;
   }
   x86_fixup_fwd_jump(f, done);
   for (int i = 0; i < NUM_REGS; i++)
      release(c, i);
}

static void
write_outputs(struct compiler *c)
{
   struct x86_function *f = c->f;
   static const enum x86_reg_name v[4] = {reg_AX, reg_CX, reg_DX, reg_BX};
   vertex_pointers(c, offsetof(struct head, out), offsetof(struct head, out_stride));
   for (unsigned i = 0; i < c->info->num_outputs; i++) {
      if (c->options->clip && i == c->options->position)
         continue;
      const unsigned name = c->info->output_semantic_name[i];
      const bool clamp = c->options->clamp_color && (name == TGSI_SEMANTIC_COLOR || name == TGSI_SEMANTIC_BCOLOR);
      for (unsigned half = 0; half < 2; half++) {
         const int at = i * 16 + half * 8;
         const int *slot = &c->out_slot[i * 4 + half * 2];
         const short *value = &c->state[c->state_out + i * 4 + half * 2];
         if (c->copied[i * 2 + half] || (half && c->copied[i * 2] && zero_behind(c, i * 2)))
            continue;
         if (!clamp && value[0] >= 0 && value[1] >= 0) { /* The same for all vertices */
            const bool both = slot[0] == slot[1], all = c->options->clip && !half && value[2] >= 0 && value[3] >= 0;
            const int x = copy(c, slot[0]);
            if (!both)
               with_slot(c, sse_unpcklps, x, slot[1]);
            if (all && !(both && slot[2] == slot[0] && slot[3] == slot[0])) {
               const int z = copy(c, slot[2]);
               with_slot(c, sse_unpcklps, z, slot[3]);
               sse_movlhps(f, xmm(x), xmm(z));
               release(c, z);
            }
            for (unsigned j = 0; j < 4; j++) {
               const struct x86_reg to = x86_make_disp(gpr(v[j]), at);
               if (all)
                  sse_movaps(f, to, xmm(x));
               else
                  sse_movlps(f, to, xmm(x));
            }
            release(c, x);
            half += all;
            continue;
         }
         const int x = take(c, slot[0]), y = take(c, slot[1]);
         if (clamp) {
            with_slot(c, sse_maxps, x, c->zero);
            with_slot(c, sse_minps, x, c->one);
            with_slot(c, sse_maxps, y, c->zero);
            with_slot(c, sse_minps, y, c->one);
         }
         store_pair(c, x, xmm(y), at);
         release(c, y);
      }
   }
   if (c->options->clip)
      write_position(c);
   for (int r = 0; r < NUM_REGS; r++)
      release(c, r);
}

/*
 * Calculations with constants. They give the same as the code for four vertices.
 */

static inline float
operand(const struct calculation *k, unsigned i, const uint32_t *values)
{
   uint32_t bits = values[k->src[i]];
   if (k->absolute & (1 << i))
      bits &= 0x7fffffff;
   if (k->negate & (1 << i))
      bits ^= 0x80000000;
   return uif(bits);
}

static inline uint32_t
float_to_index(float x)
{
   return x >= -2147483648.0f && x < 2147483648.0f ? (uint32_t)(int32_t)x : 0x80000000;
}

static float
with_helper(helper h, float a, float b)
{
   alignas(16) float x[4] = {a, a, a, a}, y[4] = {b, b, b, b}, r[4];
   h(r, x, y);
   return r[0];
}

/* Is a condition met? */
static bool
test(const struct calculation *k, const uint32_t *values)
{
   switch (k->op) {
   case OP_IS_TRUE: return operand(k, 0, values) != 0.0f;
   case OP_IS_SET: return values[k->src[0]] != 0;
   case OP_IS_NEGATIVE: return operand(k, 0, values) < 0.0f;
   default: return false;
   }
}

/* False if a condition is not as the code expects it. */
static bool
calculate(const struct calculation *k, unsigned n, uint32_t *values, const struct draw_buffer_info *constants)
{
   for (; n; n--, k++) {
      if (k->op >= OP_CONSTANT) {
         if (k->op == OP_CONSTANT) {
            const struct draw_buffer_info *b = constants ? &constants[k->src[0]] : NULL;
            uint32_t value = 0;
            if (b && b->ptr && k->extra + 4 <= b->size)
               memcpy(&value, (const char *)b->ptr + k->extra, 4);
            values[k->dst] = value;
         } else if (k->op == OP_IS_EQUAL ? values[k->src[0]] != k->extra : test(k, values) != k->extra) {
            return false;
         }
         continue;
      }
      const float a = operand(k, 0, values), b = operand(k, 1, values), d = operand(k, 2, values);
      float r;
      switch (k->op) {
      case TGSI_OPCODE_MOV: {
         uint32_t bits = values[k->src[0]];
         bits = k->absolute & 1 ? bits & 0x7fffffff : bits;
         values[k->dst] = k->negate & 1 ? bits ^ 0x80000000 : bits;
         continue;
      }
      case TGSI_OPCODE_ADD: r = a + b; break;
      case TGSI_OPCODE_MUL: r = a * b; break;
      case TGSI_OPCODE_MAD: r = a * b + d; break;
      case TGSI_OPCODE_DIV: r = a / b; break;
      case TGSI_OPCODE_MIN: r = a < b ? a : b; break;
      case TGSI_OPCODE_MAX: r = a > b ? a : b; break;
      case TGSI_OPCODE_LRP: r = b * a + (1.0f - a) * d; break;
      case TGSI_OPCODE_SLT: r = a < b; break;
      case TGSI_OPCODE_SGT: r = a > b; break;
      case TGSI_OPCODE_SLE: r = a <= b; break;
      case TGSI_OPCODE_SGE: r = a >= b; break;
      case TGSI_OPCODE_SEQ: r = a == b; break;
      case TGSI_OPCODE_SNE: r = a != b; break;
      case TGSI_OPCODE_RCP: r = 1.0f / a; break;
      case TGSI_OPCODE_SQRT: r = sqrtf(a); break;
      case TGSI_OPCODE_RSQ: r = 1.0f / sqrtf(a); break;
      case TGSI_OPCODE_FLR: r = floorf(a); break;
      case TGSI_OPCODE_CEIL: r = ceilf(a); break;
      case TGSI_OPCODE_TRUNC: r = truncf(a); break;
      case TGSI_OPCODE_FRC: r = a - floorf(a); break;
      case TGSI_OPCODE_ROUND: { /* As the processor does it, to even numbers */
         const __m128 x = _mm_set_ss(a);
         r = fabsf(a) < 8388608.0f ? (float)_mm_cvtss_si32(x) : a;
         r = uif((fui(r) & 0x7fffffff) | (fui(a) & 0x80000000));
         break;
      }
      case TGSI_OPCODE_ARL: values[k->dst] = float_to_index(floorf(a)); continue;
      case TGSI_OPCODE_ARR: values[k->dst] = float_to_index(floorf(a + 0.5f)); continue;
      case TGSI_OPCODE_POW: r = with_helper(h_pow, a, b); break;
      case TGSI_OPCODE_EX2: r = with_helper(h_ex2, a, a); break;
      case TGSI_OPCODE_LG2: r = with_helper(h_lg2, a, a); break;
      default: UNREACHABLE("calculation");
      }
      values[k->dst] = fui(r);
   }
   return true;
}

static int
add_value(struct compiler *c, unsigned kind, uint32_t bits)
{
   if (c->num_values == MAX_VALUES) {
      c->failed = true;
      return 0;
   }
   c->values[c->num_values] = (struct value){.kind = kind, .slot = -1};
   c->bits[c->num_values] = bits;
   return c->num_values++;
}

static int
known_value(struct compiler *c, uint32_t bits)
{
   for (unsigned i = 0; i < c->num_values; i++)
      if (c->values[i].kind == VALUE_KNOWN && c->bits[i] == bits)
         return i;
   return add_value(c, VALUE_KNOWN, bits);
}

/* The value that a calculation gives */
static int
add_calculation(struct compiler *c, struct calculation k)
{
   struct variant *vs = c->vs;
   for (unsigned i = 0; i < vs->num_calculations; i++) {
      const struct calculation *o = &vs->calculations[i];
      if (o->op == k.op && o->extra == k.extra && !memcmp(o->src, k.src, sizeof(k.src)) &&
          o->absolute == k.absolute && o->negate == k.negate)
         return o->dst;
   }
   if (vs->num_calculations == c->max_calculations) {
      const unsigned more = MAX2(c->max_calculations * 2, 64);
      struct calculation *n = REALLOC(vs->calculations, c->max_calculations * sizeof(*n), more * sizeof(*n));
      if (!n) {
         c->failed = true;
         return 0;
      }
      vs->calculations = n;
      c->max_calculations = more;
   }
   k.dst = 0;
   if (k.op <= OP_CONSTANT) {
      k.dst = add_value(c, k.op == OP_CONSTANT ? VALUE_CONSTANT : VALUE_CALCULATED, 0);
      c->values[k.dst].buffer = k.src[0];
      c->values[k.dst].offset = k.extra;
   }
   if (!c->failed) {
      vs->calculations[vs->num_calculations++] = k;
      calculate(&k, 1, c->bits, c->constants);
   }
   return k.dst;
}

/* Whether a condition is met. The code is then only for draws with the same result. */
static bool
check(struct compiler *c, unsigned op, int value, const struct tgsi_full_src_register *s)
{
   struct calculation k = {.op = op, .src = {value}, .absolute = s->Register.Absolute, .negate = s->Register.Negate};
   const bool result = test(&k, c->bits);
   k.extra = result;
   if (c->values[value].kind != VALUE_KNOWN) {
      add_calculation(c, k);
      c->checks = true;
   }
   return result;
}

/* A channel of a source if it is the same for all vertices, or -1 */
static int
source_value(struct compiler *c, const struct tgsi_full_src_register *s, unsigned chan)
{
   const unsigned swizzle = tgsi_util_get_full_src_register_swizzle(s, chan);
   int index = s->Register.Index;
   switch (s->Register.File) {
   case TGSI_FILE_CONSTANT: {
      const unsigned buffer = s->Register.Dimension ? s->Dimension.Index : 0;
      if (s->Register.Indirect) {
         const int addr = c->state[c->state_addr + s->Indirect.Index * 4 + s->Indirect.Swizzle];
         if (addr < 0)
            return -1;
         if (c->values[addr].kind != VALUE_KNOWN) {
            add_calculation(c, (struct calculation){.op = OP_IS_EQUAL, .src = {addr}, .extra = c->bits[addr]});
            c->checks = true;
         }
         index = (int)(index + c->bits[addr]);
         if (index < 0 || index > 0xfffff)
            return 0;
      }
      return add_calculation(c, (struct calculation){.op = OP_CONSTANT, .src = {buffer}, .extra = index * 16 + swizzle * 4});
   }
   case TGSI_FILE_IMMEDIATE: return known_value(c, c->shader->immediates[index * 4 + swizzle]);
   case TGSI_FILE_TEMPORARY: return c->state[index * 4 + swizzle];
   case TGSI_FILE_OUTPUT: return c->state[c->state_out + index * 4 + swizzle];
   case TGSI_FILE_ADDRESS: return c->state[c->state_addr + index * 4 + swizzle];
   default: return -1;
   }
}

/* Does calculate know an instruction? With the sources for each channel, or for one result. */
static bool
calculated(enum tgsi_opcode op, unsigned *scalar)
{
   *scalar = 0;
   switch (op) {
   case TGSI_OPCODE_MOV: case TGSI_OPCODE_UARL: case TGSI_OPCODE_ADD: case TGSI_OPCODE_MUL:
   case TGSI_OPCODE_MAD: case TGSI_OPCODE_DIV: case TGSI_OPCODE_MIN: case TGSI_OPCODE_MAX:
   case TGSI_OPCODE_LRP: case TGSI_OPCODE_SLT: case TGSI_OPCODE_SGT: case TGSI_OPCODE_SLE:
   case TGSI_OPCODE_SGE: case TGSI_OPCODE_SEQ: case TGSI_OPCODE_SNE: case TGSI_OPCODE_FLR:
   case TGSI_OPCODE_CEIL: case TGSI_OPCODE_TRUNC: case TGSI_OPCODE_FRC: case TGSI_OPCODE_ROUND:
   case TGSI_OPCODE_ARL: case TGSI_OPCODE_ARR:
      return true;
   case TGSI_OPCODE_RCP: case TGSI_OPCODE_SQRT: case TGSI_OPCODE_RSQ: case TGSI_OPCODE_POW:
   case TGSI_OPCODE_EX2: case TGSI_OPCODE_LG2:
      *scalar = 1;
      return true;
   case TGSI_OPCODE_DP2: *scalar = 2; return true;
   case TGSI_OPCODE_DP3: *scalar = 3; return true;
   case TGSI_OPCODE_DP4: *scalar = 4; return true;
   default:
      return false;
   }
}

/* What an instruction calculates from values */
static int
result_value(struct compiler *c, const struct tgsi_full_instruction *inst, unsigned scalar, const int value[3][4],
             unsigned chan)
{
   const enum tgsi_opcode op = inst->Instruction.Opcode;
   const unsigned n = inst->Instruction.NumSrcRegs;
   struct calculation k = {.op = scalar > 1 ? TGSI_OPCODE_MUL : op};
   if (scalar)
      chan = 0;
   for (unsigned i = 0; i < n; i++) {
      k.src[i] = value[i][chan];
      k.absolute |= inst->Src[i].Register.Absolute << i;
      k.negate |= inst->Src[i].Register.Negate << i;
   }
   int r;
   if ((op == TGSI_OPCODE_MOV && !k.absolute && !k.negate) || op == TGSI_OPCODE_UARL)
      r = value[0][chan];
   else
      r = add_calculation(c, k);
   for (unsigned i = 1; i < scalar; i++) {
      k.src[0] = value[0][i];
      k.src[1] = value[1][i];
      const int t = add_calculation(c, k);
      r = add_calculation(c, (struct calculation){.op = TGSI_OPCODE_ADD, .src = {r, t}});
   }
   if (inst->Instruction.Saturate) {
      r = add_calculation(c, (struct calculation){.op = TGSI_OPCODE_MAX, .src = {r, 0}});
      r = add_calculation(c, (struct calculation){.op = TGSI_OPCODE_MIN, .src = {r, 1}});
   }
   return r;
}

/*
 * The way through the shader
 */

static struct step *
add_step(struct compiler *c, const struct tgsi_full_instruction *inst)
{
   if (c->num_steps == c->max_steps) {
      const unsigned more = MAX2(c->max_steps * 2, 64);
      struct step *n = REALLOC(c->steps, c->max_steps * sizeof(*n), more * sizeof(*n));
      if (!n) {
         c->failed = true;
         return NULL;
      }
      c->steps = n;
      c->max_steps = more;
   }
   struct step *s = &c->steps[c->num_steps++];
   s->inst = *inst;
   s->everyone = false;
   memset(s->value, 0xff, sizeof(s->value));
   return s;
}

static int
destination_state(const struct compiler *c, const struct tgsi_full_dst_register *d)
{
   switch (d->Register.File) {
   case TGSI_FILE_TEMPORARY: return d->Register.Index * 4;
   case TGSI_FILE_OUTPUT: return c->state_out + d->Register.Index * 4;
   case TGSI_FILE_ADDRESS: return c->state_addr + d->Register.Index * 4;
   default: return -1;
   }
}

/* From an IF or ELSE to the ELSE or ENDIF that belongs to it, or from a BGNLOOP to its ENDLOOP */
static unsigned
partner(const struct vs_sse *vs, unsigned at)
{
   unsigned depth = 0;
   for (unsigned i = at + 1; i < vs->num_instructions; i++) {
      switch (vs->instructions[i].Instruction.Opcode) {
      case TGSI_OPCODE_IF: case TGSI_OPCODE_UIF: case TGSI_OPCODE_BGNLOOP:
         depth++;
         break;
      case TGSI_OPCODE_ELSE:
         if (!depth)
            return i;
         break;
      case TGSI_OPCODE_ENDIF: case TGSI_OPCODE_ENDLOOP:
         if (!depth--)
            return i;
         break;
      default:
         break;
      }
   }
   return vs->num_instructions;
}

/* Everything as it stands */
static bool
all_steps(struct compiler *c)
{
   const struct vs_sse *vs = c->shader;
   unsigned nested = 0;
   memset(c->state, 0xff, c->num_state * sizeof(*c->state));
   for (unsigned i = 0; i < vs->num_instructions; i++) {
      switch (vs->instructions[i].Instruction.Opcode) {
      case TGSI_OPCODE_BGNLOOP: c->has_loops = true; FALLTHROUGH;
      case TGSI_OPCODE_IF: case TGSI_OPCODE_UIF: c->has_conditions = true; nested++; break;
      case TGSI_OPCODE_ENDIF: case TGSI_OPCODE_ENDLOOP: nested--; break;
      case TGSI_OPCODE_END: return true;
      case TGSI_OPCODE_RET: return !nested;
      case TGSI_OPCODE_NOP: continue;
      default: break;
      }
      if (!add_step(c, &vs->instructions[i]))
         return false;
   }
   return false;
}

/* Collects the instructions that depend on the vertex. False if this needs a real loop. */
static bool
trace(struct compiler *c)
{
   const struct vs_sse *vs = c->shader;
   struct { unsigned first, end, open; } loop[MAX_NESTING];
   bool masks[MAX_NESTING]; /* Of the open conditions: do they depend on the vertex? */
   unsigned loops = 0, open = 0, masked = 0;
   memset(c->state, 0, c->num_state * sizeof(*c->state)); /* Zero */

   for (unsigned at = 0, walked = 0; at < vs->num_instructions && !c->failed; walked++) {
      if (walked > MAX_STEPS * 4 || c->num_steps > MAX_STEPS)
         return false;
      const struct tgsi_full_instruction *inst = &vs->instructions[at];
      enum tgsi_opcode op = inst->Instruction.Opcode;
      switch (op) {
      case TGSI_OPCODE_END:
         return true;
      case TGSI_OPCODE_RET:
         return !masked;
      case TGSI_OPCODE_NOP:
         at++;
         continue;
      case TGSI_OPCODE_IF:
      case TGSI_OPCODE_UIF: {
         if (open == MAX_NESTING)
            return false;
         const int value = source_value(c, &inst->Src[0], 0);
         masks[open] = value < 0;
         if (value < 0) {
            add_step(c, inst);
            c->has_conditions = true;
            masked++;
            open++;
            at++;
         } else if (check(c, op == TGSI_OPCODE_IF ? OP_IS_TRUE : OP_IS_SET, value, &inst->Src[0])) {
            open++;
            at++;
         } else {
            at = partner(vs, at);
            open += at < vs->num_instructions && vs->instructions[at].Instruction.Opcode == TGSI_OPCODE_ELSE;
            at++;
         }
         continue;
      }
      case TGSI_OPCODE_ELSE:
         if (!open)
            return false;
         if (masks[open - 1]) {
            add_step(c, inst);
            at++;
         } else {
            at = partner(vs, at); /* The ENDIF */
         }
         continue;
      case TGSI_OPCODE_ENDIF:
         if (!open)
            return false;
         if (masks[--open]) {
            add_step(c, inst);
            masked--;
         }
         at++;
         continue;
      case TGSI_OPCODE_BGNLOOP:
         if (masked || loops == MAX_NESTING)
            return false;
         loop[loops].first = at + 1;
         loop[loops].end = partner(vs, at);
         loop[loops++].open = open;
         at++;
         continue;
      case TGSI_OPCODE_BRK:
      case TGSI_OPCODE_CONT:
      case TGSI_OPCODE_ENDLOOP:
         if (masked || !loops)
            return false;
         open = loop[loops - 1].open;
         at = op == TGSI_OPCODE_BRK ? loop[--loops].end + 1 : loop[loops - 1].first;
         continue;
      default:
         break;
      }

      struct tgsi_full_instruction now = *inst;
      const int base = destination_state(c, &inst->Dst[0]);
      const unsigned mask = inst->Dst[0].Register.WriteMask;
      if (inst->Instruction.NumDstRegs != 1 || base < 0 || inst->Dst[0].Register.Indirect ||
          inst->Dst[0].Register.Dimension) {
         c->failed = true;
         return false;
      }
      if (op == TGSI_OPCODE_CMP) { /* Often there is only one possible result. */
         int first = -1;
         bool same = true;
         for (unsigned chan = 0; chan < 4 && same; chan++) {
            if (!(mask & (1 << chan)))
               continue;
            const int value = source_value(c, &inst->Src[0], chan);
            const int which = value < 0 ? -1 : check(c, OP_IS_NEGATIVE, value, &inst->Src[0]) ? 1 : 2;
            same = which >= 0 && (first < 0 || which == first);
            first = which;
         }
         if (same && first > 0) {
            now.Instruction.Opcode = op = TGSI_OPCODE_MOV;
            now.Instruction.NumSrcRegs = 1;
            now.Src[0] = inst->Src[first];
         }
      }

      int value[3][4];
      for (unsigned i = 0; i < now.Instruction.NumSrcRegs; i++) {
         const unsigned used = tgsi_util_get_inst_usage_mask(&now, i);
         for (unsigned chan = 0; chan < 4; chan++)
            value[i][chan] = used & (1 << tgsi_util_get_full_src_register_swizzle(&now.Src[i], chan)) ?
                             source_value(c, &now.Src[i], chan) : 0;
      }
      int results[4] = {-1, -1, -1, -1};
      unsigned rest = mask, scalar;
      if (!masked && calculated(op, &scalar)) {
         for (unsigned chan = 0; chan < 4; chan++) {
            if (!(mask & (1 << chan)))
               continue;
            bool all = true;
            for (unsigned i = 0; i < now.Instruction.NumSrcRegs; i++)
               for (unsigned j = scalar ? 0 : chan; j < (scalar ? scalar : chan + 1); j++)
                  all &= value[i][j] >= 0;
            if (all) {
               results[chan] = result_value(c, &now, scalar, value, chan);
               rest &= ~(1u << chan);
            }
         }
      }
      if (rest) {
         for (unsigned chan = 0; masked && chan < 4; chan++) {
            /* Some vertices keep the value, so it has to be in the register. */
            const int old = c->state[base + chan];
            if (!(rest & (1 << chan)) || old < 0)
               continue;
            struct tgsi_full_instruction move = {.Instruction = {.Opcode = TGSI_OPCODE_MOV, .NumDstRegs = 1, .NumSrcRegs = 1}};
            move.Dst[0] = inst->Dst[0];
            move.Dst[0].Register.WriteMask = 1 << chan;
            move.Src[0].Register.File = TGSI_FILE_TEMPORARY;
            struct step *s = add_step(c, &move);
            if (!s)
               return false;
            s->everyone = true;
            for (unsigned i = 0; i < 4; i++)
               s->value[0][i] = old;
         }
         struct step *s = add_step(c, &now);
         if (!s)
            return false;
         s->inst.Dst[0].Register.WriteMask = rest;
         for (unsigned i = 0; i < now.Instruction.NumSrcRegs; i++)
            for (unsigned chan = 0; chan < 4; chan++)
               s->value[i][chan] = value[i][chan];
      }
      for (unsigned chan = 0; chan < 4; chan++)
         if (mask & (1 << chan))
            c->state[base + chan] = results[chan];
      at++;
   }
   return false;
}

static bool
channel_used(const struct tgsi_full_instruction *inst, unsigned source, unsigned chan)
{
   return tgsi_util_get_inst_usage_mask(inst, source) &
          (1 << tgsi_util_get_full_src_register_swizzle(&inst->Src[source], chan));
}

/* Removes what nobody reads, from the last instruction to the first. */
static void
remove_unused(struct compiler *c)
{
   bool *live = CALLOC(c->num_state, sizeof(*live));
   if (!live) {
      c->failed = true;
      return;
   }
   for (unsigned i = 0; i < c->info->num_outputs * 4; i++)
      live[c->state_out + i] = c->state[c->state_out + i] < 0;
   unsigned depth = 0;
   for (unsigned n = c->num_steps; n-- > 0;) {
      struct step *s = &c->steps[n];
      struct tgsi_full_instruction *inst = &s->inst;
      const enum tgsi_opcode op = inst->Instruction.Opcode;
      if (op == TGSI_OPCODE_ENDIF)
         depth++;
      else if (op == TGSI_OPCODE_IF || op == TGSI_OPCODE_UIF)
         depth--;
      if (inst->Instruction.NumDstRegs) {
         const int base = destination_state(c, &inst->Dst[0]);
         unsigned mask = inst->Dst[0].Register.WriteMask;
         for (unsigned chan = 0; chan < 4; chan++) {
            if (!live[base + chan])
               mask &= ~(1u << chan);
            else if ((mask & (1 << chan)) && (!depth || s->everyone))
               live[base + chan] = false;
         }
         inst->Dst[0].Register.WriteMask = mask;
         if (!mask) {
            inst->Instruction.Opcode = TGSI_OPCODE_NOP;
            inst->Instruction.NumSrcRegs = inst->Instruction.NumDstRegs = 0;
            continue;
         }
      }
      for (unsigned i = 0; i < inst->Instruction.NumSrcRegs; i++) {
         const struct tgsi_full_src_register *r = &inst->Src[i];
         for (unsigned chan = 0; chan < 4; chan++) {
            if (s->value[i][chan] >= 0 || !channel_used(inst, i, chan))
               continue;
            const unsigned swizzle = tgsi_util_get_full_src_register_swizzle(r, chan);
            if (r->Register.Indirect)
               live[c->state_addr + r->Indirect.Index * 4 + r->Indirect.Swizzle] = true;
            else if (r->Register.File == TGSI_FILE_TEMPORARY)
               live[r->Register.Index * 4 + swizzle] = true;
            else if (r->Register.File == TGSI_FILE_OUTPUT)
               live[c->state_out + r->Register.Index * 4 + swizzle] = true;
            else if (r->Register.File == TGSI_FILE_ADDRESS)
               live[c->state_addr + r->Register.Index * 4 + swizzle] = true;
         }
      }
   }
   FREE(live);
}

/* Finds the outputs that are nothing but inputs, like most texture coordinates. */
static void
find_copies(struct compiler *c)
{
   const unsigned halves = c->info->num_outputs * 2;
   unsigned char *writes = CALLOC(halves + 1, 1);
   if (!writes) {
      c->failed = true;
      return;
   }
   for (unsigned pass = 0; pass < 2; pass++) {
      unsigned depth = 0;
      for (unsigned n = 0; n < c->num_steps; n++) {
         struct step *s = &c->steps[n];
         struct tgsi_full_instruction *inst = &s->inst;
         const enum tgsi_opcode op = inst->Instruction.Opcode;
         if (op == TGSI_OPCODE_IF || op == TGSI_OPCODE_UIF)
            depth++;
         else if (op == TGSI_OPCODE_ENDIF)
            depth--;
         for (unsigned i = 0; i < inst->Instruction.NumSrcRegs; i++)
            if (inst->Src[i].Register.File == TGSI_FILE_OUTPUT)
               goto done;
         if (!inst->Instruction.NumDstRegs || inst->Dst[0].Register.File != TGSI_FILE_OUTPUT)
            continue;
         const unsigned out = inst->Dst[0].Register.Index;
         const struct tgsi_full_src_register *r = &inst->Src[0];
         for (unsigned half = 0; half < 2; half++) {
            const unsigned mask = 3u << (half * 2);
            if (!pass) {
               if (inst->Dst[0].Register.WriteMask & mask)
                  writes[out * 2 + half] = MIN2(writes[out * 2 + half] + 1, 2);
               continue;
            }
            const unsigned name = c->info->output_semantic_name[out];
            const unsigned x = tgsi_util_get_full_src_register_swizzle(r, half * 2);
            if (writes[out * 2 + half] != 1 || (inst->Dst[0].Register.WriteMask & mask) != mask || depth ||
                op != TGSI_OPCODE_MOV || inst->Instruction.Saturate || r->Register.File != TGSI_FILE_INPUT ||
                r->Register.Absolute || r->Register.Negate || r->Register.Dimension || r->Register.Index > 100 ||
                (x & 1) || tgsi_util_get_full_src_register_swizzle(r, half * 2 + 1) != x + 1 ||
                c->state[c->state_out + out * 4 + half * 2] >= 0 || c->state[c->state_out + out * 4 + half * 2 + 1] >= 0 ||
                (c->options->clip && out == c->options->position) ||
                (c->options->clamp_color && (name == TGSI_SEMANTIC_COLOR || name == TGSI_SEMANTIC_BCOLOR)))
               continue;
            c->copied[out * 2 + half] = 1 + r->Register.Index * 2 + x / 2;
            inst->Dst[0].Register.WriteMask &= ~mask;
         }
         if (pass && !inst->Dst[0].Register.WriteMask) {
            inst->Instruction.Opcode = TGSI_OPCODE_NOP;
            inst->Instruction.NumSrcRegs = inst->Instruction.NumDstRegs = 0;
         }
      }
   }
done:
   FREE(writes);
}

static int
value_slot(struct compiler *c, int value)
{
   struct value *v = &c->values[value];
   struct variant *vs = c->vs;
   if (v->slot >= 0)
      return v->slot;
   if (v->kind == VALUE_CONSTANT)
      return v->slot = constant_slot(c, v->buffer, v->offset / 16, v->offset / 4 % 4);
   if (v->kind == VALUE_KNOWN)
      return v->slot = c->bits[value] == 0 ? c->zero : c->bits[value] == 0x3f800000 ? c->one : new_value(c, c->bits[value]);
   if (vs->num_filled == c->max_filled) {
      const unsigned more = MAX2(c->max_filled * 2, 32);
      struct filled *n = REALLOC(vs->filled, c->max_filled * sizeof(*n), more * sizeof(*n));
      if (!n) {
         c->failed = true;
         return 0;
      }
      vs->filled = n;
      c->max_filled = more;
   }
   v->slot = new_slots(c, 1);
   vs->filled[vs->num_filled++] = (struct filled){.slot = v->slot, .value = value};
   return v->slot;
}

/* Gives the values their slots, and forgets the calculations that nobody needs. */
static void
place_values(struct compiler *c)
{
   struct variant *vs = c->vs;
   for (unsigned n = 0; n < c->num_steps; n++) {
      struct step *s = &c->steps[n];
      for (unsigned i = 0; i < s->inst.Instruction.NumSrcRegs; i++)
         for (unsigned chan = 0; chan < 4; chan++) {
            const bool used = channel_used(&s->inst, i, chan) || s->everyone;
            const struct tgsi_full_src_register *r = &s->inst.Src[i];
            if (s->value[i][chan] >= 0)
               s->value[i][chan] = used ? value_slot(c, s->value[i][chan]) : c->zero;
            else if (used && r->Register.File == TGSI_FILE_INPUT)
               c->used[r->Register.Index * 4 + tgsi_util_get_full_src_register_swizzle(r, chan)] = true;
         }
   }
   for (unsigned i = 0; i < c->info->num_outputs * 4; i++) {
      const int value = c->state[c->state_out + i];
      c->out_slot[i] = value >= 0 ? value_slot(c, value) : c->out + (int)i;
   }

   bool *needed = CALLOC(c->num_values + 1, sizeof(*needed));
   vs->values = MALLOC((c->num_values + 1) * sizeof(*vs->values));
   if (!needed || !vs->values || c->failed) {
      c->failed = true;
      FREE(needed);
      return;
   }
   memcpy(vs->values, c->bits, c->num_values * sizeof(*vs->values));
   for (unsigned i = 0; i < vs->num_filled; i++)
      needed[vs->filled[i].value] = true;
   unsigned first = vs->num_calculations;
   for (unsigned i = vs->num_calculations; i-- > 0;) {
      const struct calculation k = vs->calculations[i];
      if (k.op <= OP_CONSTANT && !needed[k.dst])
         continue;
      for (unsigned j = 0; j < 3 && k.op != OP_CONSTANT; j++)
         needed[k.src[j]] = true;
      vs->calculations[--first] = k;
   }
   vs->num_calculations -= first;
   memmove(vs->calculations, vs->calculations + first, vs->num_calculations * sizeof(*vs->calculations));
   FREE(needed);
}

/* When is each register read and written? This also gives other constants their slots. */
static bool
scan(struct compiler *c)
{
   unsigned depth = 0;
   const unsigned temps = (c->info->file_max[TGSI_FILE_TEMPORARY] + 1) * 4;
   for (unsigned i = 0; i < temps; i++)
      c->tracked[c->temp + i] = true;
   for (unsigned i = 0; i < c->info->num_inputs * 4; i++)
      c->tracked[c->in + i] = true;
   c->now = 0;
   for (unsigned n = 0; n < c->num_steps && !c->failed; n++) {
      c->step = &c->steps[n];
      const struct tgsi_full_instruction *inst = &c->step->inst;
      const enum tgsi_opcode op = inst->Instruction.Opcode;
      c->now++;
      if (op == TGSI_OPCODE_IF || op == TGSI_OPCODE_UIF)
         depth++;
      else if (op == TGSI_OPCODE_ENDIF)
         depth--;
      for (unsigned i = 0; i < inst->Instruction.NumSrcRegs; i++) {
         const struct tgsi_full_src_register *s = &inst->Src[i];
         for (unsigned chan = 0; chan < 4; chan++)
            if ((c->step->value[i][chan] >= 0 || (!s->Register.Indirect && s->Register.File != TGSI_FILE_ADDRESS &&
                                                  s->Register.File != TGSI_FILE_SYSTEM_VALUE)) &&
                channel_used(inst, i, chan))
               add_event(c, source_slot(c, s, chan), true);
      }
      const struct tgsi_full_dst_register *d = &inst->Dst[0];
      if (inst->Instruction.NumDstRegs == 1 && !d->Register.Indirect && d->Register.Index >= 0 &&
          (d->Register.File == TGSI_FILE_TEMPORARY || d->Register.File == TGSI_FILE_OUTPUT)) {
         const int slot = (d->Register.File == TGSI_FILE_TEMPORARY ? c->temp : c->out) + d->Register.Index * 4;
         for (unsigned chan = 0; chan < 4; chan++)
            if (d->Register.WriteMask & (1 << chan)) {
               if (depth && !c->step->everyone) /* Keeps the value of some vertices */
                  add_event(c, slot + chan, true);
               add_event(c, slot + chan, false);
            }
      }
   }
   c->now++;
   for (unsigned i = 0; i < c->info->num_outputs * 4; i++)
      add_event(c, c->out_slot[i], true);
   if (c->has_loops)
      memset(c->tracked, 0, c->max_slots * sizeof(*c->tracked));
   return !c->failed;
}

/* The frame has room for the first four arguments of a called function, and for the registers that
 * belong to the caller.
 */
static void
save_or_restore(struct compiler *c, bool save)
{
   unsigned offset = 32;
   u_foreach_bit(r, c->touched & ~BITFIELD_MASK(NUM_LOST)) {
      const struct x86_reg at = x86_make_disp(gpr(reg_SP), offset);
      if (save)
         sse_movaps(c->f, at, xmm(r));
      else
         sse_movaps(c->f, xmm(r), at);
      offset += 16;
   }
}

static unsigned
frame_size(const struct compiler *c)
{
   return 32 + 16 * util_bitcount(c->touched & ~BITFIELD_MASK(NUM_LOST));
}

/* Returns where a call has to enter */
static int
enter(struct compiler *c)
{
   struct x86_function *f = c->f;
   const int label = x86_get_label(f);
   x86_push(f, gpr(reg_SI));
   x86_push(f, gpr(reg_DI));
   x86_push(f, gpr(reg_BX));
   mov_pointer(f, gpr(reg_SI), x86_fn_arg(f, 1));
   if (X64) { /* The three registers and the return address leave the stack aligned. */
      x64_rexw(f);
      x86_sub_imm(f, gpr(reg_SP), frame_size(c));
      save_or_restore(c, true);
   }
   return label;
}

static void
leave(struct compiler *c)
{
   struct x86_function *f = c->f;
   if (X64) {
      save_or_restore(c, false);
      x64_rexw(f);
      x86_add_imm(f, gpr(reg_SP), frame_size(c));
      f->stack_offset = 3 * sizeof(void *);
   }
   x86_pop(f, gpr(reg_BX));
   x86_pop(f, gpr(reg_DI));
   x86_pop(f, gpr(reg_SI));
   x86_ret(f);
}

static bool
compile(struct compiler *c)
{
   struct variant *vs = c->vs;
   struct x86_function *f = c->f = &vs->code;
   c->now = c->stamp = c->depth = c->loops = 0;
   c->touched = 0;
   for (int r = 0; r < NUM_REGS; r++)
      c->reg[r] = (struct cached){.slot = -1};
   forget_gathers(c, -1);

   x86_init_func(f);
   int entry = 0;
   if (!X64)
      enter(c);
   const int top = x86_get_label(f);
   copy_inputs(c);
   c->pointers = false;
   if (c->has_conditions)
      set_slot_from(c, c->cond, vs->live);
   if (c->has_loops) {
      for (unsigned i = 0; i < c->info->num_inputs * 4; i++)
         if (c->used[i])
            need(c, c->in + i);
      set_slot_from(c, c->loop, c->ones);
      set_slot_from(c, c->cont, c->ones);
   }

   for (unsigned n = 0; n < c->num_steps && !c->failed; n++) {
      c->step = &c->steps[n];
      c->now++;
      compile_instruction(c, &c->step->inst);
   }
   c->now++;
   if (c->failed || masked(c))
      return false;

   write_outputs(c);
   mov_pointer(f, gpr(reg_AX), head(offsetof(struct head, in)));
   add_pointer(f, gpr(reg_AX), head(offsetof(struct head, in_step)));
   mov_pointer(f, head(offsetof(struct head, in)), gpr(reg_AX));
   mov_pointer(f, gpr(reg_AX), head(offsetof(struct head, out)));
   add_pointer(f, gpr(reg_AX), head(offsetof(struct head, out_step)));
   mov_pointer(f, head(offsetof(struct head, out)), gpr(reg_AX));
   x86_mov(f, gpr(reg_AX), head(offsetof(struct head, groups)));
   x86_dec(f, gpr(reg_AX));
   x86_mov(f, head(offsetof(struct head, groups)), gpr(reg_AX));
   x86_jcc(f, cc_NE, top);
   leave(c);
   if (X64) { /* Only now it is known which registers have to be saved. */
      entry = enter(c);
      x86_jmp(f, top);
   }
   if (!x86_get_func(f) || c->failed)
      return false;
   vs->run = (void (*)(void *))(uintptr_t)(f->store + entry);
   return true;
}

static void
destroy_variant(struct variant *vs)
{
   if (!vs)
      return;
   if (vs->code.store)
      x86_release_func(&vs->code);
   align_free(vs->machine);
   FREE(vs->constants);
   FREE(vs->calculations);
   FREE(vs->filled);
   FREE(vs->values);
   FREE(vs);
}

/* Compiles the way through the shader that belongs to the constants, or without them all of it. */
static struct variant *
create_variant(struct vs_sse *shader, const struct draw_buffer_info *constants, bool any_way, bool *checks)
{
   const struct tgsi_shader_info *info = shader->info;
   struct variant *vs = CALLOC_STRUCT(variant);
   if (!vs)
      return NULL;
   struct compiler c = {.vs = vs, .shader = shader, .info = info, .options = &shader->options, .constants = constants};
   c.sse41 = util_get_cpu_caps()->has_sse4_1;
   vs->instance = vs->vertex = vs->vertex_nobase = vs->base_vertex = -1;

   c.state_out = (info->file_max[TGSI_FILE_TEMPORARY] + 1) * 4;
   c.state_addr = c.state_out + info->num_outputs * 4;
   c.num_state = c.state_addr + (info->file_max[TGSI_FILE_ADDRESS] + 1) * 4;
   c.state = MALLOC((c.num_state + 1) * sizeof(*c.state));
   c.values = MALLOC(MAX_VALUES * sizeof(*c.values));
   c.bits = MALLOC(MAX_VALUES * sizeof(*c.bits));
   c.out_slot = MALLOC((info->num_outputs * 4 + 1) * sizeof(*c.out_slot));
   c.copied = CALLOC(info->num_outputs * 2 + 1, 1);
   c.used = CALLOC(info->num_inputs * 4 + 1, sizeof(*c.used));
   c.loaded = CALLOC(info->num_inputs * 2 + 1, sizeof(*c.loaded));
   if (!c.state || !c.values || !c.bits || !c.out_slot || !c.copied || !c.used || !c.loaded)
      goto fail;
   add_value(&c, VALUE_KNOWN, 0);
   add_value(&c, VALUE_KNOWN, 0x3f800000);
   if (!(any_way ? all_steps(&c) : trace(&c)) || c.failed)
      goto fail;
   if (checks) {
      *checks = c.checks;
      if (c.checks)
         goto fail;
   }
   if (!any_way)
      remove_unused(&c);
   if (!c.has_loops && c.options->clip) /* Otherwise input and output may be the same memory. */
      find_copies(&c);

   c.max_slots = MIN2(MAX_SLOTS, 128 + 4 * MAX_NESTING + 16 * (c.num_steps + info->num_outputs) + 4 * info->num_inputs +
                                 c.num_state + 4 * (info->file_max[TGSI_FILE_IMMEDIATE] + 1));
   c.init = CALLOC(c.max_slots, 16);
   c.first = MALLOC(c.max_slots * sizeof(*c.first));
   c.last = MALLOC(c.max_slots * sizeof(*c.last));
   c.tracked = CALLOC(c.max_slots, sizeof(*c.tracked));
   if (!c.init || !c.first || !c.last || !c.tracked)
      goto fail;
   memset(c.first, 0xff, c.max_slots * sizeof(*c.first));
   memset(c.last, 0xff, c.max_slots * sizeof(*c.last));

   c.zero = new_value(&c, 0);
   c.one = new_value(&c, 0x3f800000);
   c.half = new_value(&c, 0x3f000000);
   c.big = new_value(&c, 0x4b000000);
   c.sign = new_value(&c, 0x80000000);
   c.abs = new_value(&c, 0x7fffffff);
   c.ones = new_value(&c, ~0u);
   vs->live = new_value(&c, ~0u);
   c.cond = new_value(&c, ~0u);
   c.loop = new_value(&c, ~0u);
   c.cont = new_value(&c, ~0u);
   c.exec = new_value(&c, ~0u);
   c.result = new_slots(&c, 4);
   c.args = new_slots(&c, 2);
   c.coords = new_slots(&c, 4);
   vs->viewport = new_slots(&c, 6);
   c.addr = new_slots(&c, (info->file_max[TGSI_FILE_ADDRESS] + 1) * 4);
   c.imm = new_slots(&c, (info->file_max[TGSI_FILE_IMMEDIATE] + 1) * 4);
   c.in = new_slots(&c, info->num_inputs * 4);
   c.out = new_slots(&c, info->num_outputs * 4);
   c.temp = new_slots(&c, (info->file_max[TGSI_FILE_TEMPORARY] + 1) * 4);
   if (c.failed)
      goto fail;
   for (int i = 0; i < (info->file_max[TGSI_FILE_IMMEDIATE] + 1) * 4; i++)
      for (unsigned v = 0; v < 4; v++)
         c.init[(c.imm + i) * 4 + v] = shader->immediates[i];
   place_values(&c);
   if (c.failed || !scan(&c) || !compile(&c))
      goto fail;

   vs->machine = align_calloc(SLOT_OFFSET(c.num_slots), 16);
   if (!vs->machine)
      goto fail;
   memcpy(vs->machine + SLOT_OFFSET(0), c.init, c.num_slots * 16);
   goto done;

fail:
   destroy_variant(vs);
   vs = NULL;
done:
   FREE(c.state);
   FREE(c.values);
   FREE(c.bits);
   FREE(c.out_slot);
   FREE(c.copied);
   FREE(c.used);
   FREE(c.loaded);
   FREE(c.steps);
   FREE(c.init);
   FREE(c.first);
   FREE(c.last);
   FREE(c.tracked);
   FREE(c.events);
   return vs;
}

/* The instructions and immediates. False if there is something that is not supported. */
static bool
parse(struct vs_sse *vs, const struct tgsi_token *tokens)
{
   struct tgsi_parse_context parse;
   const unsigned immediates = vs->info->file_max[TGSI_FILE_IMMEDIATE] + 1;
   unsigned imm = 0, max = 0;
   bool good = true, ended = false;
   vs->immediates = CALLOC(immediates * 4 + 1, sizeof(*vs->immediates));
   if (!vs->immediates || tgsi_parse_init(&parse, tokens) != TGSI_PARSE_OK)
      return false;
   while (!tgsi_parse_end_of_tokens(&parse) && good && !ended) {
      tgsi_parse_token(&parse);
      if (parse.FullToken.Token.Type == TGSI_TOKEN_TYPE_IMMEDIATE && imm < immediates) {
         for (unsigned i = 0; i < 4; i++)
            vs->immediates[imm * 4 + i] = parse.FullToken.FullImmediate.u[i].Uint;
         imm++;
      } else if (parse.FullToken.Token.Type == TGSI_TOKEN_TYPE_INSTRUCTION) {
         const struct tgsi_full_instruction *inst = &parse.FullToken.FullInstruction;
         const enum tgsi_opcode op = inst->Instruction.Opcode;
         if (vs->num_instructions == max) {
            const unsigned more = MAX2(max * 2, 64);
            struct tgsi_full_instruction *n = REALLOC(vs->instructions, max * sizeof(*n), more * sizeof(*n));
            if (!n) {
               good = false;
               break;
            }
            vs->instructions = n;
            max = more;
         }
         good = (!inst->Instruction.Texture || texture_supported(inst)) && !inst->Instruction.Memory && tgsi_get_opcode_info(op)->num_dst <= 1 &&
                inst->Instruction.NumSrcRegs <= 3;
         for (unsigned i = 0; i < inst->Instruction.NumSrcRegs && good && !(i && inst->Instruction.Texture); i++)
            good = supported_source(&inst->Src[i], tgsi_opcode_infer_src_type(op, i));
         vs->instructions[vs->num_instructions] = *inst;
         if (inst->Instruction.Texture)
            vs->instructions[vs->num_instructions].Instruction.NumSrcRegs = 1;
         vs->num_instructions++;
         ended = op == TGSI_OPCODE_END;
      }
   }
   tgsi_parse_free(&parse);
   return good && ended;
}

struct vs_sse *
vs_sse_create(const struct tgsi_token *tokens, const struct tgsi_shader_info *info,
              const struct vs_sse_options *options)
{
   if (!util_get_cpu_caps()->has_sse2)
      return NULL;
   struct vs_sse *vs = CALLOC_STRUCT(vs_sse);
   if (!vs)
      return NULL;
   vs->info = info;
   vs->options = *options;
   if (parse(vs, tokens)) {
      /* If the constants decide on the way, it is known at the first draw. */
      bool checks = false;
      vs->variants = create_variant(vs, NULL, false, &checks);
      vs->num_variants = vs->variants || !checks ? MAX_VARIANTS : 0;
      if (!vs->variants)
         vs->any_way = create_variant(vs, NULL, true, NULL);
   }
   if (!vs->variants && !vs->any_way) {
      vs_sse_destroy(vs);
      return NULL;
   }
   return vs;
}

/* The code for these constants */
static struct variant *
choose(struct vs_sse *vs, const struct draw_buffer_info *constants)
{
   for (struct variant **p = &vs->variants; *p; p = &(*p)->next) {
      struct variant *v = *p;
      if (calculate(v->calculations, v->num_calculations, v->values, constants)) {
         *p = v->next;
         v->next = vs->variants;
         return vs->variants = v;
      }
   }
   if (vs->num_variants < MAX_VARIANTS) {
      struct variant *v = create_variant(vs, constants, false, NULL);
      vs->num_variants = v ? vs->num_variants + 1 : MAX_VARIANTS; /* It would fail again */
      if (v) {
         v->next = vs->variants;
         return vs->variants = v;
      }
   }
   return vs->any_way;
}

static inline void
fill(struct variant *vs, int slot, unsigned value)
{
   if (slot >= 0)
      _mm_store_si128((__m128i *)(vs->machine + SLOT_OFFSET(slot)), _mm_set1_epi32(value));
}

bool
vs_sse_run(struct vs_sse *shader, const void *input, void *output,
           const struct draw_buffer_info *constants, unsigned count,
           unsigned input_stride, unsigned output_stride,
           const struct vs_sse_ids *ids, const struct vs_sse_clip *clip)
{
   /* A program may have changed how numbers are rounded. Tiny ones only cost time. */
   const unsigned csr = _mm_getcsr();
   _mm_setcsr(0x1f80 | _MM_FLUSH_ZERO_ON);
   struct variant *vs = ids->more ? shader->last : choose(shader, constants);
   shader->last = vs;
   if (!vs) {
      _mm_setcsr(csr);
      return false;
   }

   struct head *h = (struct head *)vs->machine;
   for (unsigned i = 0; !ids->more && i < vs->num_filled; i++)
      fill(vs, vs->filled[i].slot, vs->values[vs->filled[i].value]);
   for (unsigned i = 0; !ids->more && i < vs->num_constants; i++) {
      const struct constant *k = &vs->constants[i];
      const struct draw_buffer_info *b = &constants[k->buffer];
      unsigned value = 0;
      if (b->ptr && k->offset + 4 <= b->size)
         memcpy(&value, (const char *)b->ptr + k->offset, 4);
      fill(vs, k->slot, value);
   }
   u_foreach_bit(i, vs->indirect_buffers) {
      h->base[i] = constants[i].ptr;
      h->vectors[i] = constants[i].ptr ? constants[i].size / 16 : 0;
   }
   fill(vs, vs->instance, ids->instance);
   fill(vs, vs->base_vertex, ids->base_vertex);

   h->in = input;
   h->out = output;
   h->in_stride = input_stride;
   h->out_stride = output_stride;
   h->in_step = h->in_stride * 4;
   h->out_step = h->out_stride * 4;
   h->clip = clip;
   h->sampler = ids->sampler;
   h->end = (char *)output + count * h->out_stride;
   for (unsigned i = 0; clip && i < 3; i++) {
      fill(vs, vs->viewport + i, fui(clip->scale[i]));
      fill(vs, vs->viewport + 3 + i, fui(clip->translate[i]));
   }

   int32_t *live = (int32_t *)(vs->machine + SLOT_OFFSET(vs->live));
   const bool by_group = vs->vertex >= 0 || vs->vertex_nobase >= 0;
   for (unsigned done = 0; done < count;) {
      const unsigned left = count - done;
      const unsigned groups = left < 4 || by_group ? 1 : left / 4;
      for (unsigned i = 0; i < 4; i++)
         live[i] = i < left ? -1 : 0;
      if (by_group) {
         int v[4];
         for (unsigned i = 0; i < 4; i++)
            v[i] = ids->elts ? ids->elts[MIN2(done + i, count - 1)] : ids->start + done + i;
         if (vs->vertex >= 0)
            memcpy(vs->machine + SLOT_OFFSET(vs->vertex), v, 16);
         for (unsigned i = 0; i < 4; i++)
            v[i] = ids->elts ? v[i] - ids->base_vertex : (int)(done + i);
         if (vs->vertex_nobase >= 0)
            memcpy(vs->machine + SLOT_OFFSET(vs->vertex_nobase), v, 16);
      }
      h->groups = groups;
      vs->run(vs->machine);
      done += groups * 4;
   }
   _mm_setcsr(csr);
   return true;
}

void
vs_sse_destroy(struct vs_sse *vs)
{
   if (!vs)
      return;
   for (struct variant *v = vs->variants, *next; v; v = next) {
      next = v->next;
      destroy_variant(v);
   }
   destroy_variant(vs->any_way);
   FREE(vs->instructions);
   FREE(vs->immediates);
   FREE(vs);
}

#else

struct vs_sse *
vs_sse_create(const struct tgsi_token *tokens, const struct tgsi_shader_info *info,
              const struct vs_sse_options *options)
{
   return NULL;
}

bool
vs_sse_run(struct vs_sse *vs, const void *input, void *output,
           const struct draw_buffer_info *constants, unsigned count,
           unsigned input_stride, unsigned output_stride,
           const struct vs_sse_ids *ids, const struct vs_sse_clip *clip)
{
   return false;
}

void
vs_sse_destroy(struct vs_sse *vs)
{
}

#endif
