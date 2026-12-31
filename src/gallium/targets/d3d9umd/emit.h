/* SPDX-License-Identifier: MIT */
#pragma once
/* Short names for the instructions of programs that the video decoders of the 4 series write by themselves */
#include "compiler/elk/elk_eu.h"
#include "util/u_math.h"

#define W ELK_REGISTER_TYPE_W
#define UW ELK_REGISTER_TYPE_UW
#define D ELK_REGISTER_TYPE_D
#define UD ELK_REGISTER_TYPE_UD
#define UB ELK_REGISTER_TYPE_UB

/* Values without gaps, from a byte of the register file on */
static inline struct elk_reg at(unsigned nr, unsigned byte, enum elk_reg_type type)
{
   struct elk_reg r = retype(elk_vec8_grf(nr + byte / 32, 0), type);
   r.subnr = byte % 32;
   return r;
}

/* The same value for all channels */
static inline struct elk_reg one(unsigned nr, unsigned byte, enum elk_reg_type type)
{
   return stride(at(nr, byte, type), 0, 1, 0);
}

/* Every other value: the low halves of wider ones, or room for results that must not be packed */
static inline struct elk_reg loose(unsigned nr, unsigned byte, enum elk_reg_type type)
{
   return stride(at(nr, byte, type), 16, 8, 2);
}

/* Relative to one of the address registers */
static inline struct elk_reg indirect(unsigned address, unsigned byte, enum elk_reg_type type)
{
   return stride(retype(elk_vec1_indirect(address, byte), type), 8, 8, 1);
}

/* Two registers need a compressed instruction. */
static inline elk_inst *emit(struct elk_codegen *p, enum elk_opcode opcode, unsigned channels, struct elk_reg to,
                      struct elk_reg a, struct elk_reg b)
{
   const unsigned step = to.hstride ? 1u << (to.hstride - 1) : 1;
   elk_inst *i = elk_next_insn(p, opcode);
   elk_inst_set_exec_size(p->devinfo, i, util_logbase2(channels));
   elk_inst_set_compression(p->devinfo, i, channels * step * type_sz(to.type) > 32);
   elk_set_dest(p, i, to);
   elk_set_src0(p, i, a);
   if (opcode != ELK_OPCODE_MOV) elk_set_src1(p, i, b);
   return i;
}

static inline elk_inst *move(struct elk_codegen *p, unsigned channels, struct elk_reg to, struct elk_reg from)
{
   return emit(p, ELK_OPCODE_MOV, channels, to, from, from);
}

static inline void saturate(struct elk_codegen *p, elk_inst *i) { elk_inst_set_saturate(p->devinfo, i, true); }
static inline void predicate(struct elk_codegen *p, elk_inst *i) { elk_inst_set_pred_control(p->devinfo, i, ELK_PREDICATE_NORMAL); }

static inline void compare(struct elk_codegen *p, unsigned channels, struct elk_reg a, unsigned condition, struct elk_reg b)
{
   elk_inst *i = emit(p, ELK_OPCODE_CMP, channels, retype(elk_null_reg(), a.type), a, b);
   elk_inst_set_cond_modifier(p->devinfo, i, condition);
}

/* The same, but channels for which the last comparison was false stay so. */
static inline void compare_more(struct elk_codegen *p, unsigned channels, struct elk_reg a, unsigned condition, struct elk_reg b)
{
   elk_inst *i = emit(p, ELK_OPCODE_CMP, channels, retype(elk_null_reg(), a.type), a, b);
   elk_inst_set_cond_modifier(p->devinfo, i, condition);
   predicate(p, i);
}

/* The following instructions up to ELSE or ENDIF only run if the word has one of the bits. */
static inline void if_bits(struct elk_codegen *p, struct elk_reg word, unsigned bits)
{
   elk_inst *i = emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UW), word, elk_imm_uw(bits));
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   elk_IF(p, ELK_EXECUTE_1);
}

/* The header is a register that becomes the first one of the message, and the contents are there already. */
static inline void send(struct elk_codegen *p, unsigned unit, struct elk_reg to, unsigned header, unsigned length,
                 unsigned response, unsigned function, bool last)
{
   elk_inst *i = elk_next_insn(p, ELK_OPCODE_SEND);
   elk_inst_set_exec_size(p->devinfo, i, ELK_EXECUTE_16);
   elk_set_dest(p, i, retype(to, UW));
   /* The chip copies as many values as there are channels. With 32 bits, that would be two registers. */
   elk_set_src0(p, i, at(header, 0, UW));
   elk_set_desc(p, i, elk_message_desc(p->devinfo, length, response, true) | function);
   elk_inst_set_sfid(p->devinfo, i, unit);
   elk_inst_set_eot(p->devinfo, i, last);
   elk_inst_set_base_mrf(p->devinfo, i, 0);
}
