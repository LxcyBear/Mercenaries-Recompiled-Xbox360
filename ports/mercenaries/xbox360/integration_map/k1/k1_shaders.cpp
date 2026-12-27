/* K1-RS19: NV2A vertex programs and register combiners -> Xbox 360 HLSL.
 *
 * The decoders and most emitters are taken from src/d3d/d3d8_vsh.c and
 * src/d3d/d3d8_combiners.c (behaviour follows xemu, LGPL v2+). Only the shader
 * prologue, inputs, texture reads and epilogue are Xbox 360 (shader model 3).
 */
#include "k1_shaders.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#define snprintf _snprintf
#define vsnprintf _vsnprintf
#pragma warning(disable:4996 4244 4018)

static inline uint32_t vsh_extract(const DWORD *insn, int start, int count)
{
    int word_idx = start / 32;
    int bit_ofs  = start % 32;
    uint32_t mask = (count == 32) ? 0xFFFFFFFF : ((1u << count) - 1);

    if (bit_ofs + count <= 32) {
        return (insn[word_idx] >> bit_ofs) & mask;
    }
    /* Field spans two words */
    uint32_t lo = insn[word_idx] >> bit_ofs;
    uint32_t hi = insn[word_idx + 1] << (32 - bit_ofs);
    return (lo | hi) & mask;
}

/*
 * NV2A instruction field positions (bit offsets within 128-bit instruction).
 *
 * These follow the xemu vsh_decode() ordering. The 128-bit instruction
 * is stored as DWORD[0] = bits [31:0], DWORD[1] = bits [63:32], etc.
 *
 * However, NV2A documentation typically describes the instruction in
 * big-endian bit order. We define fields from the xemu-style extraction
 * where the 128-bit word is treated as a single integer with bit 0 at
 * the LSB of word[0].
 */

/* Word 0 fields */
#define VSH_FIELD_ILU_OP_START      57
#define VSH_FIELD_ILU_OP_SIZE       3
#define VSH_FIELD_MAC_OP_START      53
#define VSH_FIELD_MAC_OP_SIZE       4
#define VSH_FIELD_CONST_IDX_START   45
#define VSH_FIELD_CONST_IDX_SIZE    8
#define VSH_FIELD_INPUT_IDX_START   41
#define VSH_FIELD_INPUT_IDX_SIZE    4

/* Source A (spans word 0 and word 1) */
#define VSH_FIELD_SRC_A_NEG_START   40
#define VSH_FIELD_SRC_A_NEG_SIZE    1
#define VSH_FIELD_SRC_A_TYPE_START  90
#define VSH_FIELD_SRC_A_TYPE_SIZE   2
#define VSH_FIELD_SRC_A_IDX_START   92
#define VSH_FIELD_SRC_A_IDX_SIZE    4
#define VSH_FIELD_SRC_A_SWZ_X_START 38  /* word 1 bit 6 = abs bit 38 */
#define VSH_FIELD_SRC_A_SWZ_X_SIZE  2
#define VSH_FIELD_SRC_A_SWZ_Y_START 36
#define VSH_FIELD_SRC_A_SWZ_Y_SIZE  2
#define VSH_FIELD_SRC_A_SWZ_Z_START 34
#define VSH_FIELD_SRC_A_SWZ_Z_SIZE  2
#define VSH_FIELD_SRC_A_SWZ_W_START 32
#define VSH_FIELD_SRC_A_SWZ_W_SIZE  2

/* Source B (word 1) */
#define VSH_FIELD_SRC_B_NEG_START   89
#define VSH_FIELD_SRC_B_NEG_SIZE    1
#define VSH_FIELD_SRC_B_TYPE_START  75
#define VSH_FIELD_SRC_B_TYPE_SIZE   2
#define VSH_FIELD_SRC_B_IDX_START   77
#define VSH_FIELD_SRC_B_IDX_SIZE    4
#define VSH_FIELD_SRC_B_SWZ_X_START 87
#define VSH_FIELD_SRC_B_SWZ_X_SIZE  2
#define VSH_FIELD_SRC_B_SWZ_Y_START 85
#define VSH_FIELD_SRC_B_SWZ_Y_SIZE  2
#define VSH_FIELD_SRC_B_SWZ_Z_START 83
#define VSH_FIELD_SRC_B_SWZ_Z_SIZE  2
#define VSH_FIELD_SRC_B_SWZ_W_START 81
#define VSH_FIELD_SRC_B_SWZ_W_SIZE  2

/* Source C (word 1/2 boundary) */
#define VSH_FIELD_SRC_C_NEG_START   74
#define VSH_FIELD_SRC_C_NEG_SIZE    1
#define VSH_FIELD_SRC_C_TYPE_START  124
#define VSH_FIELD_SRC_C_TYPE_SIZE   2
#define VSH_FIELD_SRC_C_IDX_START   62
#define VSH_FIELD_SRC_C_IDX_SIZE    4
#define VSH_FIELD_SRC_C_SWZ_X_START 72
#define VSH_FIELD_SRC_C_SWZ_X_SIZE  2
#define VSH_FIELD_SRC_C_SWZ_Y_START 70
#define VSH_FIELD_SRC_C_SWZ_Y_SIZE  2
#define VSH_FIELD_SRC_C_SWZ_Z_START 68
#define VSH_FIELD_SRC_C_SWZ_Z_SIZE  2
#define VSH_FIELD_SRC_C_SWZ_W_START 66
#define VSH_FIELD_SRC_C_SWZ_W_SIZE  2

/* MAC destination (word 2) */
#define VSH_FIELD_MAC_DST_TEMP_START   116
#define VSH_FIELD_MAC_DST_TEMP_SIZE    4
#define VSH_FIELD_MAC_DST_MASK_START   120
#define VSH_FIELD_MAC_DST_MASK_SIZE    4
#define VSH_FIELD_MAC_DST_OUT_START    99
#define VSH_FIELD_MAC_DST_OUT_SIZE     8  /* mux field for output reg select */

/* ILU destination (word 3) */
#define VSH_FIELD_ILU_DST_TEMP_START   116
#define VSH_FIELD_ILU_DST_TEMP_SIZE    4
#define VSH_FIELD_ILU_DST_MASK_START   112
#define VSH_FIELD_ILU_DST_MASK_SIZE    4
#define VSH_FIELD_ILU_DST_OUT_START    99
#define VSH_FIELD_ILU_DST_OUT_SIZE     8
#define VSH_FIELD_OUTPUT_MASK_START    108
#define VSH_FIELD_OUTPUT_MASK_SIZE     4
#define VSH_FIELD_OUTPUT_ORB_START     107
#define VSH_FIELD_OUTPUT_MUX_START     98

/* Misc flags */
#define VSH_FIELD_REL_ADDR_START   97
#define VSH_FIELD_REL_ADDR_SIZE    1
#define VSH_FIELD_FINAL_START      0    /* bit 0 of word 3, but stored at bit 96 abs */
#define VSH_FIELD_FINAL_BIT        96   /* Actually stored at a specific position */


static void parse_source(const DWORD *insn,
                          int neg_start, int type_start, uint32_t reg_idx,
                          int swz_x_start, int swz_y_start,
                          int swz_z_start, int swz_w_start,
                          int input_index, int const_index,
                          NV2AVshSrcOperand *src)
{
    uint32_t reg_type = vsh_extract(insn, type_start, 2);

    src->negate   = vsh_extract(insn, neg_start, 1);
    src->swizzle.x = (uint8_t)vsh_extract(insn, swz_x_start, 2);
    src->swizzle.y = (uint8_t)vsh_extract(insn, swz_y_start, 2);
    src->swizzle.z = (uint8_t)vsh_extract(insn, swz_z_start, 2);
    src->swizzle.w = (uint8_t)vsh_extract(insn, swz_w_start, 2);
    src->rel_addr = 0;

    switch (reg_type) {
    case 1: /* Temp register */
        src->reg_type  = NV2A_VSH_REG_TEMP;
        src->reg_index = (int)reg_idx;
        break;
    case 2: /* Input register v# */
        src->reg_type  = NV2A_VSH_REG_INPUT;
        src->reg_index = input_index;
        break;
    case 3: /* Constant register c# */
        src->reg_type  = NV2A_VSH_REG_CONST;
        src->reg_index = const_index;
        break;
    default:
        /* Treat as temp */
        src->reg_type  = NV2A_VSH_REG_TEMP;
        src->reg_index = 0;
        break;
    }
}

static NV2AVshOutputReg decode_output_mux(uint32_t mux_val)
{
    /* The output register mux field encodes which output register.
     * The low nibble gives the output type. */
    uint32_t out_idx = mux_val & 0xF;
    switch (out_idx) {
    case 0:  return NV2A_VSH_OUT_POS;
    case 3:  return NV2A_VSH_OUT_D0;
    case 4:  return NV2A_VSH_OUT_D1;
    case 5:  return NV2A_VSH_OUT_FOG;
    case 6:  return NV2A_VSH_OUT_PTS;
    case 7:  return NV2A_VSH_OUT_B0;
    case 8:  return NV2A_VSH_OUT_B1;
    case 9:  return NV2A_VSH_OUT_T0;
    case 10: return NV2A_VSH_OUT_T1;
    case 11: return NV2A_VSH_OUT_T2;
    case 12: return NV2A_VSH_OUT_T3;
    default: return NV2A_VSH_OUT_NONE;
    }
}

void d3d8_vsh_parse(const DWORD *microcode, int num_insns,
                     NV2AVshProgram *program)
{
    int i;
    memset(program, 0, sizeof(*program));
    program->inputs_read = 0;

    if (num_insns > NV2A_VS_MAX_INSTRUCTIONS)
        num_insns = NV2A_VS_MAX_INSTRUCTIONS;

    for (i = 0; i < num_insns; i++) {
        const DWORD *insn = &microcode[i * 4];
        NV2AVshInstruction *inst = &program->insns[i];

        /* Extract opcodes */
        inst->mac_op = (NV2AVshMacOp)vsh_extract(insn, VSH_FIELD_MAC_OP_START,
                                                   VSH_FIELD_MAC_OP_SIZE);
        inst->ilu_op = (NV2AVshIluOp)vsh_extract(insn, VSH_FIELD_ILU_OP_START,
                                                   VSH_FIELD_ILU_OP_SIZE);

        /* Shared constant and input register indices */
        inst->const_index = (int)vsh_extract(insn, VSH_FIELD_CONST_IDX_START,
                                              VSH_FIELD_CONST_IDX_SIZE);
        inst->input_index = (int)vsh_extract(insn, VSH_FIELD_INPUT_IDX_START,
                                              VSH_FIELD_INPUT_IDX_SIZE);

        /* Clamp indices to valid ranges */
        if (inst->const_index >= NV2A_VS_MAX_CONSTANTS)
            inst->const_index = 0;
        if (inst->input_index >= NV2A_VS_MAX_INPUTS)
            inst->input_index = 0;

        /* Parse source operands A, B, C */
        parse_source(insn,
                     VSH_FIELD_SRC_A_NEG_START, VSH_FIELD_SRC_A_TYPE_START,
                     vsh_extract(insn, VSH_FIELD_SRC_A_IDX_START,
                                 VSH_FIELD_SRC_A_IDX_SIZE),
                     VSH_FIELD_SRC_A_SWZ_X_START, VSH_FIELD_SRC_A_SWZ_Y_START,
                     VSH_FIELD_SRC_A_SWZ_Z_START, VSH_FIELD_SRC_A_SWZ_W_START,
                     inst->input_index, inst->const_index,
                     &inst->mac_src[0]);

        parse_source(insn,
                     VSH_FIELD_SRC_B_NEG_START, VSH_FIELD_SRC_B_TYPE_START,
                     vsh_extract(insn, VSH_FIELD_SRC_B_IDX_START,
                                 VSH_FIELD_SRC_B_IDX_SIZE),
                     VSH_FIELD_SRC_B_SWZ_X_START, VSH_FIELD_SRC_B_SWZ_Y_START,
                     VSH_FIELD_SRC_B_SWZ_Z_START, VSH_FIELD_SRC_B_SWZ_W_START,
                     inst->input_index, inst->const_index,
                     &inst->mac_src[1]);

        parse_source(insn,
                     VSH_FIELD_SRC_C_NEG_START, VSH_FIELD_SRC_C_TYPE_START,
                     (vsh_extract(insn, 64, 2) << 2) |
                         vsh_extract(insn, 126, 2),
                     VSH_FIELD_SRC_C_SWZ_X_START, VSH_FIELD_SRC_C_SWZ_Y_START,
                     VSH_FIELD_SRC_C_SWZ_Z_START, VSH_FIELD_SRC_C_SWZ_W_START,
                     inst->input_index, inst->const_index,
                     &inst->mac_src[2]);

        /* ILU source = source C */
        inst->ilu_src = inst->mac_src[2];

        /* Check for relative addressing */
        {
            uint32_t rel = vsh_extract(insn, VSH_FIELD_REL_ADDR_START,
                                        VSH_FIELD_REL_ADDR_SIZE);
            if (rel) {
                /* Mark const-type sources as relatively addressed */
                int s;
                for (s = 0; s < 3; s++) {
                    if (inst->mac_src[s].reg_type == NV2A_VSH_REG_CONST)
                        inst->mac_src[s].rel_addr = 1;
                }
                if (inst->ilu_src.reg_type == NV2A_VSH_REG_CONST)
                    inst->ilu_src.rel_addr = 1;
            }
        }

        /* Xemu's output fields share one temp register and independently
         * mask MAC, ILU, and output writes. */
        {
            uint32_t temp_idx = vsh_extract(insn, VSH_FIELD_MAC_DST_TEMP_START,
                                             VSH_FIELD_MAC_DST_TEMP_SIZE);
            uint32_t mac_mask = vsh_extract(insn, VSH_FIELD_MAC_DST_MASK_START,
                                             VSH_FIELD_MAC_DST_MASK_SIZE);
            uint32_t ilu_mask = vsh_extract(insn, VSH_FIELD_ILU_DST_MASK_START,
                                             VSH_FIELD_ILU_DST_MASK_SIZE);
            uint32_t out_mask = vsh_extract(insn, VSH_FIELD_OUTPUT_MASK_START,
                                             VSH_FIELD_OUTPUT_MASK_SIZE);
            uint32_t out_addr = vsh_extract(insn, VSH_FIELD_MAC_DST_OUT_START,
                                             VSH_FIELD_MAC_DST_OUT_SIZE);
            uint32_t out_mux = vsh_extract(insn, VSH_FIELD_OUTPUT_MUX_START, 1);
            uint32_t out_orb = vsh_extract(insn, VSH_FIELD_OUTPUT_ORB_START, 1);

            inst->mac_dst.temp_reg = -1;
            inst->mac_dst.write_mask = 0;
            inst->mac_dst.output_reg = NV2A_VSH_OUT_NONE;
            inst->mac_dst.output_write_mask = 0;
            inst->ilu_dst.temp_reg = -1;
            inst->ilu_dst.write_mask = 0;
            inst->ilu_dst.output_reg = NV2A_VSH_OUT_NONE;
            inst->ilu_dst.output_write_mask = 0;

            if (inst->mac_op != NV2A_VSH_MAC_NOP) {
                inst->mac_dst.temp_reg = (int)temp_idx;
                inst->mac_dst.write_mask = (uint8_t)mac_mask;
            }
            if (inst->ilu_op != NV2A_VSH_ILU_NOP) {
                inst->ilu_dst.temp_reg =
                    inst->mac_op != NV2A_VSH_MAC_NOP ? 1 : (int)temp_idx;
                inst->ilu_dst.write_mask = (uint8_t)ilu_mask;
            }
            if (out_mask && out_orb) {
                NV2AVshDstOperand *dst = out_mux ? &inst->ilu_dst :
                                                   &inst->mac_dst;
                dst->output_reg = decode_output_mux(out_addr);
                dst->output_write_mask = (uint8_t)out_mask;
            }
        }
        /* Final instruction flag (bit 0 of word 3) */
        inst->is_final = (insn[3] & 1) ? 1 : 0;

        /* Track input register usage */
        {
            int s;
            for (s = 0; s < 3; s++) {
                if (inst->mac_src[s].reg_type == NV2A_VSH_REG_INPUT)
                    program->inputs_read |= (1u << inst->mac_src[s].reg_index);
            }
            if (inst->ilu_src.reg_type == NV2A_VSH_REG_INPUT)
                program->inputs_read |= (1u << inst->ilu_src.reg_index);
        }

        program->length = i + 1;

        /* Stop at final instruction */
        if (inst->is_final)
            break;
    }
}


/* String buffer helper */
typedef struct {
    char *buf;
    int   pos;
    int   size;
} StrBuf;

static void sb_init(StrBuf *sb, char *buf, int size)
{
    sb->buf  = buf;
    sb->pos  = 0;
    sb->size = size;
    if (size > 0) buf[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *fmt, ...)
{
    va_list ap;
    int remaining;
    if (sb->pos >= sb->size - 1) return;
    remaining = sb->size - sb->pos;
    va_start(ap, fmt);
    int n = vsnprintf(sb->buf + sb->pos, remaining, fmt, ap);
    va_end(ap);
    if (n > 0 && n < remaining)
        sb->pos += n;
    else if (n >= remaining)
        sb->pos = sb->size - 1;
}

/* Component name table */
static const char g_comp_names[] = "xyzw";

/**
 * Emit a swizzle suffix.
 * If the swizzle is identity (.xyzw), emit nothing (saves readability).
 */
static void emit_swizzle(StrBuf *sb, const NV2AVshSwizzle *swz)
{
    /* Check for identity swizzle */
    if (swz->x == 0 && swz->y == 1 && swz->z == 2 && swz->w == 3)
        return;

    sb_append(sb, ".%c%c%c%c",
              g_comp_names[swz->x & 3],
              g_comp_names[swz->y & 3],
              g_comp_names[swz->z & 3],
              g_comp_names[swz->w & 3]);
}

/**
 * Emit a scalar swizzle for ILU ops that replicate a single component.
 * Uses .x/.y/.z/.w for the selected component.
 */
static void emit_scalar_swizzle(StrBuf *sb, const NV2AVshSwizzle *swz)
{
    /* ILU operations use only one component; the swizzle X field selects it */
    sb_append(sb, ".%c", g_comp_names[swz->x & 3]);
}

/**
 * Emit a source operand reference.
 *
 * Handles register bank selection, swizzle, negate, and relative addressing.
 */
static void emit_source(StrBuf *sb, const NV2AVshSrcOperand *src, int scalar)
{
    if (src->negate)
        sb_append(sb, "(-");

    switch (src->reg_type) {
    case NV2A_VSH_REG_TEMP:
        if (src->reg_index == 12)
            sb_append(sb, "R12"); /* oPos alias */
        else
            sb_append(sb, "R%d", src->reg_index);
        break;
    case NV2A_VSH_REG_INPUT:
        sb_append(sb, "v%d", src->reg_index);
        break;
    case NV2A_VSH_REG_CONST:
        if (src->rel_addr)
            sb_append(sb, "c[a0 + %d]", src->reg_index);
        else
            sb_append(sb, "c[%d]", src->reg_index);
        break;
    default:
        sb_append(sb, "float4(0,0,0,0)");
        break;
    }

    if (scalar)
        emit_scalar_swizzle(sb, &src->swizzle);
    else
        emit_swizzle(sb, &src->swizzle);

    if (src->negate)
        sb_append(sb, ")");
}

/**
 * Emit a write mask suffix (.xyzw subset).
 * The mask is encoded as: bit3=x, bit2=y, bit1=z, bit0=w.
 */
static void emit_write_mask(StrBuf *sb, uint8_t mask)
{
    if (mask == 0xF) return; /* Full write, no mask needed */

    sb_append(sb, ".");
    if (mask & 0x8) sb_append(sb, "x");
    if (mask & 0x4) sb_append(sb, "y");
    if (mask & 0x2) sb_append(sb, "z");
    if (mask & 0x1) sb_append(sb, "w");
}

/**
 * Map NV2A output register enum to an HLSL variable name.
 */
static const char *output_reg_name(NV2AVshOutputReg reg)
{
    switch (reg) {
    case NV2A_VSH_OUT_POS:  return "oPos";
    case NV2A_VSH_OUT_D0:   return "oD0";
    case NV2A_VSH_OUT_D1:   return "oD1";
    case NV2A_VSH_OUT_FOG:  return "oFog";
    case NV2A_VSH_OUT_PTS:  return "oPts";
    case NV2A_VSH_OUT_B0:   return "oB0";
    case NV2A_VSH_OUT_B1:   return "oB1";
    case NV2A_VSH_OUT_T0:   return "oT0";
    case NV2A_VSH_OUT_T1:   return "oT1";
    case NV2A_VSH_OUT_T2:   return "oT2";
    case NV2A_VSH_OUT_T3:   return "oT3";
    default:                return NULL;
    }
}

/**
 * Emit a destination assignment (temp and/or output register write).
 *
 * The NV2A can write to both a temp register and an output register
 * simultaneously from the same operation. Evaluate the result once before
 * either write, since the expression can read the temporary destination.
 *
 * @param dst     The destination operand
 * @param rhs     The HLSL expression to assign (right-hand side)
 */
static void emit_dest_assign(StrBuf *sb, const NV2AVshDstOperand *dst,
                              const char *rhs)
{
    const int dual_write = dst->temp_reg >= 0 && dst->write_mask != 0 &&
        dst->output_reg != NV2A_VSH_OUT_NONE && dst->output_write_mask != 0;
    if (dual_write) {
        sb_append(sb, "    { float4 result = (%s);\n", rhs);
        rhs = "result";
    }
    /* Write to temp register if valid */
    if (dst->temp_reg >= 0 && dst->write_mask != 0) {
        if (dst->temp_reg == 12)
            sb_append(sb, "    R12");
        else
            sb_append(sb, "    R%d", dst->temp_reg);
        emit_write_mask(sb, dst->write_mask);
        sb_append(sb, " = (%s)", rhs);
        emit_write_mask(sb, dst->write_mask);
        sb_append(sb, ";\n");
    }

    /* Write to output register if specified */
    if (dst->output_reg != NV2A_VSH_OUT_NONE &&
        dst->output_write_mask != 0) {
        const char *name = output_reg_name(dst->output_reg);
        if (name) {
            sb_append(sb, "    %s", name);
            emit_write_mask(sb, dst->output_write_mask);
            sb_append(sb, " = (%s)", rhs);
            emit_write_mask(sb, dst->output_write_mask);
            sb_append(sb, ";\n");
        }
    }
    if (dual_write) sb_append(sb, "    }\n");
}

/**
 * Emit the HLSL for one MAC operation.
 */
static void emit_mac_op(StrBuf *sb, const NV2AVshInstruction *inst,
                        int paired, int instruction_index)
{
    StrBuf expr;
    char expr_buf[512];
    sb_init(&expr, expr_buf, sizeof(expr_buf));

    switch (inst->mac_op) {
    case NV2A_VSH_MAC_NOP:
        return;

    case NV2A_VSH_MAC_MOV:
        /* dst = A */
        emit_source(&expr, &inst->mac_src[0], 0);
        break;

    case NV2A_VSH_MAC_MUL:
        /* dst = A * B */
        sb_append(&expr, "nv2a_mul(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_MAC_ADD:
        /* dst = A + C */
        sb_append(&expr, "(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, " + ");
        emit_source(&expr, &inst->mac_src[2], 0);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_MAC_MAD:
        /* dst = A * B + C */
        sb_append(&expr, "(nv2a_mul(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ") + ");
        emit_source(&expr, &inst->mac_src[2], 0);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_MAC_DP3:
        /* dst.xyzw = dot(A.xyz, B.xyz) replicated */
        sb_append(&expr, "dot(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ".xyz, ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ".xyz).xxxx");
        break;

    case NV2A_VSH_MAC_DPH:
        /* dst = dot(float4(A.xyz, 1.0), B) */
        sb_append(&expr, "dot(float4(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ".xyz, 1.0), ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ").xxxx");
        break;

    case NV2A_VSH_MAC_DP4:
        /* dst.xyzw = dot(A, B) replicated */
        sb_append(&expr, "dot(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ").xxxx");
        break;

    case NV2A_VSH_MAC_DST:
        /* dst = float4(1.0, A.y * B.y, A.z, B.w) */
        sb_append(&expr, "float4(1.0, ");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ".y * ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ".y, ");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ".z, ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ".w)");
        break;

    case NV2A_VSH_MAC_MIN:
        sb_append(&expr, "min(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_MAC_MAX:
        sb_append(&expr, "max(");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_MAC_SLT:
        /* dst = (A < B) ? 1.0 : 0.0
         * SLT is the complement of SGE: slt(a,b) = 1 - step(b, a)
         * Equivalent to: step(a, b) where a < b yields 1
         * Using explicit form for clarity: */
        sb_append(&expr, "(1.0 - step(");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, "))");
        break;

    case NV2A_VSH_MAC_SGE:
        /* dst = (A >= B) ? 1.0 : 0.0
         * step(edge, x) returns 1 if x >= edge, 0 otherwise */
        sb_append(&expr, "step(");
        emit_source(&expr, &inst->mac_src[1], 0);
        sb_append(&expr, ", ");
        emit_source(&expr, &inst->mac_src[0], 0);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_MAC_ARL:
        /* Match Xemu/NV2A address-register conversion. Bone indices often
         * arrive through normalized vertex attributes; their round trip can
         * produce 16.999... for an intended 17. Add the hardware-compatible
         * bias before floor so skinning selects the correct matrix palette. */
        if (paired)
            sb_append(sb, "    int _pairedAddr%d = (int)floor(",
                      instruction_index);
        else
            sb_append(sb, "    a0 = (int)floor(");
        emit_source(sb, &inst->mac_src[0], 0);
        sb_append(sb, ".x + 0.001);\n");
        return; /* No destination register write */

    default:
        return;
    }

    if (paired) {
        NV2AVshDstOperand output_only = inst->mac_dst;
        char paired_name[32];
        snprintf(paired_name, sizeof(paired_name), "_pairedMac%d",
                 instruction_index);
        sb_append(sb, "    float4 %s = %s;\n", paired_name, expr_buf);
        output_only.temp_reg = -1;
        output_only.write_mask = 0;
        emit_dest_assign(sb, &output_only, paired_name);
    } else {
        emit_dest_assign(sb, &inst->mac_dst, expr_buf);
    }
}

static void emit_paired_mac_commit(StrBuf *sb,
                                   const NV2AVshInstruction *inst,
                                   int instruction_index)
{
    const NV2AVshDstOperand *dst = &inst->mac_dst;

    if (inst->mac_op == NV2A_VSH_MAC_ARL) {
        sb_append(sb, "    a0 = _pairedAddr%d;\n", instruction_index);
        return;
    }
    /* Xemu/NV2A: a paired ILU always owns R1. A simultaneous MAC whose
     * encoded temporary destination is R1 has that temporary write masked. */
    if (dst->temp_reg < 0 || dst->temp_reg == 1 || dst->write_mask == 0)
        return;
    if (dst->temp_reg == 12)
        sb_append(sb, "    R12");
    else
        sb_append(sb, "    R%d", dst->temp_reg);
    emit_write_mask(sb, dst->write_mask);
    sb_append(sb, " = (_pairedMac%d)", instruction_index);
    emit_write_mask(sb, dst->write_mask);
    sb_append(sb, ";\n");
}

/**
 * Emit the HLSL for one ILU operation.
 */
static void emit_ilu_op(StrBuf *sb, const NV2AVshInstruction *inst)
{
    StrBuf expr;
    char expr_buf[512];
    sb_init(&expr, expr_buf, sizeof(expr_buf));

    switch (inst->ilu_op) {
    case NV2A_VSH_ILU_NOP:
        return;

    case NV2A_VSH_ILU_MOV:
        /* dst = C */
        emit_source(&expr, &inst->ilu_src, 0);
        break;

    case NV2A_VSH_ILU_RCP:
        /* dst = (1.0 / C.x).xxxx */
        sb_append(&expr, "(1.0 / ");
        emit_source(&expr, &inst->ilu_src, 1);
        sb_append(&expr, ").xxxx");
        break;

    case NV2A_VSH_ILU_RCC:
        /* Xemu/NV2A RCC preserves the reciprocal's sign while clamping its
         * magnitude to [2^-64, 2^64]. */
        sb_append(&expr, "nv2a_rcc(");
        emit_source(&expr, &inst->ilu_src, 1);
        sb_append(&expr, ").xxxx");
        break;

    case NV2A_VSH_ILU_RSQ:
        /* dst = (1.0 / sqrt(abs(C.x))).xxxx */
        sb_append(&expr, "rsqrt(abs(");
        emit_source(&expr, &inst->ilu_src, 1);
        sb_append(&expr, ")).xxxx");
        break;

    case NV2A_VSH_ILU_EXP:
        /* NV2A EXP is component-specific rather than a scalar splat:
         *   x = 2^floor(C.x), y = frac(C.x), z = 2^C.x, w = 1.
         * Particle shaders commonly write only .y and use it to interpolate
         * adjacent constant-table entries. */
        sb_append(&expr, "nv2a_exp(");
        emit_source(&expr, &inst->ilu_src, 1);
        sb_append(&expr, ")");
        break;

    case NV2A_VSH_ILU_LOG: {
        /* dst = log2(abs(C.x)).xxxx
         * Guard against log2(0) which is -inf on NV2A -> clamp to large negative */
        sb_append(&expr, "log2(max(abs(");
        emit_source(&expr, &inst->ilu_src, 1);
        sb_append(&expr, "), 1.175494e-38)).xxxx");
        break;
    }

    case NV2A_VSH_ILU_LIT: {
        /* NV2A LIT instruction:
         *   dst.x = 1.0
         *   dst.y = max(src.x, 0.0)
         *   dst.z = (src.x > 0) ? pow(max(src.y, 0), clamp(src.w, -128, 128)) : 0
         *   dst.w = 1.0
         *
         * We emit a helper call. The lit() HLSL intrinsic has similar but
         * not identical semantics, so we use an inline expansion. */
        sb_append(&expr, "float4(1.0, max(");
        emit_source(&expr, &inst->ilu_src, 0);
        sb_append(&expr, ".x, 0.0), (");
        emit_source(&expr, &inst->ilu_src, 0);
        sb_append(&expr, ".x > 0.0) ? exp2(clamp(");
        emit_source(&expr, &inst->ilu_src, 0);
        sb_append(&expr, ".w, -128.0, 128.0) * log2(max(");
        emit_source(&expr, &inst->ilu_src, 0);
        sb_append(&expr, ".y, 0.0) + 1e-30)) : 0.0, 1.0)");
        break;
    }

    default:
        return;
    }

    emit_dest_assign(sb, &inst->ilu_dst, expr_buf);
}


static const char VS_COMMON[] =
"float4 c[192] : register(c0);\n"
"float4 host : register(c192);\n"      /* surface w, h, depth max */
"float nv2a_clamp_away_zero_inf(float v) {\n"
"  return v >= 0.0 ? clamp(v, 5.42101086243e-20, 1.84467440737e19) : clamp(v, -1.84467440737e19, -5.42101086243e-20); }\n"
"float nv2a_rcc(float v) { return nv2a_clamp_away_zero_inf(1.0 / v); }\n"
"float4 nv2a_mul(float4 a, float4 b) { return a * b; }\n"   /* Xenos: 0 * anything = 0, like NV2A */
"float4 nv2a_exp(float v) { float w = floor(v); return float4(exp2(w), v - w, exp2(v), 1.0); }\n"
"struct VS_OUT { float4 oPos : POSITION; float4 oD0 : COLOR0; float4 oD1 : COLOR1;\n"
"  float4 oT0 : TEXCOORD0; float4 oT1 : TEXCOORD1; float4 oT2 : TEXCOORD2; float4 oT3 : TEXCOORD3; float4 oFog : TEXCOORD4; };\n";

static const char VS_END[] =
"#undef R12\n"
"  VS_OUT o;\n"
"  oPos.w = nv2a_clamp_away_zero_inf(oPos.w);\n"
"  o.oPos = float4((2.0 * oPos.x / host.x - 1.0) * oPos.w, (1.0 - 2.0 * oPos.y / host.y) * oPos.w, oPos.z / host.z * oPos.w, oPos.w);\n"
"  o.oD0 = saturate(oD0); o.oD1 = saturate(oD1);\n"
"  o.oT0 = oT0; o.oT1 = oT1; o.oT2 = oT2; o.oT3 = oT3; o.oFog = oFog.xxxx;\n"
"  return o;\n}\n";

int k1sh_vertex(const NV2AVshProgram *program, char *buf, int bufsize)
{
    StrBuf sb;
    int i, first = 1;
    sb_init(&sb, buf, bufsize);
    sb_append(&sb, "%s", VS_COMMON);
    sb_append(&sb, "VS_OUT main(");
    for (i = 0; i < 16; ++i)
        if (program->inputs_read & (1u << i)) {
            sb_append(&sb, "%sfloat4 v%d : TEXCOORD%d", first ? "" : ", ", i, i);
            first = 0;
        }
    sb_append(&sb, ") {\n");
    for (i = 0; i <= 11; ++i) sb_append(&sb, "  float4 R%d = 0;\n", i);
    sb_append(&sb, "  int a0 = 0;\n  float4 oPos = float4(0,0,0,1), oD0 = oPos, oD1 = oPos, oFog = oPos, oPts = oPos;\n"
                   "  float4 oB0 = oPos, oB1 = oPos, oT0 = oPos, oT1 = oPos, oT2 = oPos, oT3 = oPos;\n#define R12 oPos\n");
    for (i = 0; i < program->length; ++i) {
        const NV2AVshInstruction *inst = &program->insns[i];
        const int paired = inst->mac_op != NV2A_VSH_MAC_NOP && inst->ilu_op != NV2A_VSH_ILU_NOP;
        if (inst->mac_op != NV2A_VSH_MAC_NOP) emit_mac_op(&sb, inst, paired, i);
        if (inst->ilu_op != NV2A_VSH_ILU_NOP) emit_ilu_op(&sb, inst);
        if (paired) emit_paired_mac_commit(&sb, inst, i);
    }
    sb_append(&sb, "%s", VS_END);
    return sb.pos < bufsize - 1 ? sb.pos : -1;
}

/* Fixed-function transform: composite matrix rows are loaded in c[0..3]. */
int k1sh_vertex_fixed(char *buf, int bufsize)
{
    StrBuf sb;
    sb_init(&sb, buf, bufsize);
    sb_append(&sb, "%s", VS_COMMON);
    sb_append(&sb,
        "VS_OUT main(float4 v0 : TEXCOORD0, float4 v3 : TEXCOORD3, float4 v4 : TEXCOORD4,\n"
        "  float4 v9 : TEXCOORD9, float4 v10 : TEXCOORD10, float4 v11 : TEXCOORD11, float4 v12 : TEXCOORD12) {\n"
        "  float4 oPos = float4(dot(v0, c[0]), dot(v0, c[1]), dot(v0, c[2]), dot(v0, c[3]));\n"
        "  oPos.xyz /= nv2a_clamp_away_zero_inf(oPos.w);\n"
        "  float4 oD0 = v3, oD1 = v4, oFog = 1.0, oT0 = v9, oT1 = v10, oT2 = v11, oT3 = v12;\n%s", VS_END);
    return sb.pos < bufsize - 1 ? sb.pos : -1;
}

static void parse_combiner_input(DWORD packed, NV2ACombinerInput *input)
{
    input->reg       = (NV2ACombinerRegister)(packed & 0xF);
    input->alpha_rep = (packed >> 4) & 1;
    input->mapping   = (NV2AInputMapping)((packed >> 5) & 0x7);
}

/**
 * Parse a 32-bit input register DWORD containing 4 packed inputs.
 * Layout: [31:24]=A [23:16]=B [15:8]=C [7:0]=D
 */
static void parse_four_inputs(DWORD dword, NV2ACombinerInput inputs[4])
{
    parse_combiner_input((dword >> 24) & 0xFF, &inputs[0]); /* A */
    parse_combiner_input((dword >> 16) & 0xFF, &inputs[1]); /* B */
    parse_combiner_input((dword >>  8) & 0xFF, &inputs[2]); /* C */
    parse_combiner_input((dword >>  0) & 0xFF, &inputs[3]); /* D */
}

/**
 * Parse a 32-bit output configuration DWORD for one channel.
 *
 * Output DWORD layout:
 *   [3:0]   AB destination register
 *   [7:4]   CD destination register
 *   [11:8]  SUM destination register
 *   [12]    CD dot product flag
 *   [13]    AB dot product flag
 *   [14]    mux_sum flag (mux instead of sum)
 *   [17:15] output mapping (scale/bias)
 *   Bits 18-31 are reserved/unused.
 */
static void parse_output(DWORD dword, NV2ACombinerOutput *output)
{
    output->cd_dst     = (NV2ACombinerRegister)((dword >>  0) & 0xF);
    output->ab_dst     = (NV2ACombinerRegister)((dword >>  4) & 0xF);
    output->sum_dst    = (NV2ACombinerRegister)((dword >>  8) & 0xF);
    output->cd_dot     = (dword >> 12) & 1;
    output->ab_dot     = (dword >> 13) & 1;
    output->mux_sum    = (dword >> 14) & 1;
    output->output_map = (NV2AOutputMapping)((dword >> 15) & 0x7);
    output->cd_blue_to_alpha = (dword >> 18) & 1;
    output->ab_blue_to_alpha = (dword >> 19) & 1;
}

void d3d8_combiners_from_nv2a_registers(
    DWORD control, const DWORD rgb_inputs[8], const DWORD alpha_inputs[8],
    const DWORD rgb_outputs[8], const DWORD alpha_outputs[8],
    DWORD final_inputs_0, DWORD final_inputs_1,
    const DWORD factor0[8], const DWORD factor1[8],
    DWORD final_factor0, DWORD final_factor1, DWORD shader_stage_program,
    DWORD dot_mapping, DWORD other_stage_input, NV2ACombinerState *state)
{
    NV2ACombinerInput efg[4];
    int i;

    memset(state, 0, sizeof(*state));
    state->num_stages = control & 0xff;
    if (state->num_stages > NV2A_MAX_COMBINER_STAGES)
        state->num_stages = NV2A_MAX_COMBINER_STAGES;
    state->flags = control >> 8;
    for (i = 0; i < NV2A_MAX_COMBINER_STAGES; ++i) {
        parse_four_inputs(rgb_inputs[i], state->stages[i].rgb_input);
        parse_four_inputs(alpha_inputs[i], state->stages[i].alpha_input);
        parse_output(rgb_outputs[i], &state->stages[i].rgb_output);
        parse_output(alpha_outputs[i], &state->stages[i].alpha_output);
        state->c0[i] = factor0[i];
        state->c1[i] = factor1[i];
    }
    parse_four_inputs(final_inputs_0, state->final_input);
    parse_four_inputs(final_inputs_1, efg);
    state->final_input[4] = efg[0];
    state->final_input[5] = efg[1];
    state->final_input[6] = efg[2];
    state->final_clamp_sum = (final_inputs_1 & 0x80u) != 0;
    state->final_inv_v1 = (final_inputs_1 & 0x40u) != 0;
    state->final_inv_r0 = (final_inputs_1 & 0x20u) != 0;
    state->final_c0 = final_factor0;
    state->final_c1 = final_factor1;
    for (i = 0; i < NV2A_MAX_TEXTURES; ++i)
        state->tex_mode[i] = (NV2ATextureMode)
            ((shader_stage_program >> (i * 5)) & 0x1f);
    state->input_tex[0] = -1;
    state->input_tex[1] = 0;
    state->input_tex[2] = (other_stage_input >> 16) & 0xf;
    state->input_tex[3] = (other_stage_input >> 20) & 0xf;
    state->dot_map[0] = 0;
    state->dot_map[1] = (dot_mapping >> 0) & 0xf;
    state->dot_map[2] = (dot_mapping >> 4) & 0xf;
    state->dot_map[3] = (dot_mapping >> 8) & 0xf;
}
#define EMIT(fmt, ...) do { \
    int _n = snprintf(buf + off, bufsize - off, fmt, ##__VA_ARGS__); \
    if (_n < 0 || off + _n >= bufsize) return -1; \
    off += _n; \
} while (0)

/**
 * Get the HLSL variable name for a register in the NV2A register file.
 *
 * The register file is represented as local float4 variables in the
 * generated shader. This returns the name used in the HLSL code.
 */
static const char *reg_name(NV2ACombinerRegister reg)
{
    switch (reg) {
    case NV2A_REG_ZERO:     return "r_zero";
    case NV2A_REG_C0:       return "r_c0";
    case NV2A_REG_C1:       return "r_c1";
    case NV2A_REG_FOG:      return "r_fog";
    case NV2A_REG_V0:       return "r_v0";
    case NV2A_REG_V1:       return "r_v1";
    case NV2A_REG_T0:       return "r_t0";
    case NV2A_REG_T1:       return "r_t1";
    case NV2A_REG_T2:       return "r_t2";
    case NV2A_REG_T3:       return "r_t3";
    case NV2A_REG_R0:       return "r_r0";
    case NV2A_REG_R1:       return "r_r1";
    case NV2A_REG_EF_PROD:  return "r_ef";
    case NV2A_REG_V1R0_SUM: return "r_v1r0sum";
    default:                return "r_zero";
    }
}

/**
 * Emit HLSL expression for reading a combiner input.
 *
 * An input consists of:
 *   1. Register selection (which variable to read)
 *   2. Channel selection (full RGBA or alpha-replicated)
 *   3. Mapping function (how to transform the value)
 *
 * For alpha-replicate: .aaaa swizzle
 * For normal RGB read in RGB path: .rgb (or .rgba for alpha path)
 *
 * The mapping function is applied inline as an arithmetic expression.
 *
 * @param suffix  ".rgb" for RGB path, ".a" for alpha path (determines swizzle)
 */
static const char *stage_input_reg_name(NV2ACombinerRegister reg)
{
    switch (reg) {
    case NV2A_REG_V0: return "stage_v0";
    case NV2A_REG_V1: return "stage_v1";
    case NV2A_REG_T0: return "stage_t0";
    case NV2A_REG_T1: return "stage_t1";
    case NV2A_REG_T2: return "stage_t2";
    case NV2A_REG_T3: return "stage_t3";
    case NV2A_REG_R0: return "stage_r0";
    case NV2A_REG_R1: return "stage_r1";
    default:          return reg_name(reg);
    }
}

static void emit_mapped_input(char *buf, int bufsize, int *off,
                               const NV2ACombinerInput *input,
                               const char *suffix, int stage_idx)
{
    const char *rn;
    char swizzle[8];
    char base_expr[128];
    int n;

    rn = stage_idx >= 0 ? stage_input_reg_name(input->reg) :
                          reg_name(input->reg);

    /* r_c0/r_c1 are rebound at each general stage according to the
     * shared/unique flags. The final combiner always has dedicated C0/C1. */
    if (input->reg == NV2A_REG_C0) {
        snprintf(base_expr, sizeof(base_expr), stage_idx < 0 ? "fc0" : "r_c0");
    } else if (input->reg == NV2A_REG_C1) {
        snprintf(base_expr, sizeof(base_expr), stage_idx < 0 ? "fc1" : "r_c1");
    } else {
        snprintf(base_expr, sizeof(base_expr), "%s", rn);
    }

    /* Determine swizzle based on alpha replicate and target channel */
    if (strcmp(suffix, ".a") == 0) {
        /* The channel bit selects BLUE/ALPHA for the scalar alpha path. */
        snprintf(swizzle, sizeof(swizzle),
                 input->alpha_rep ? ".a" : ".b");
    } else if (input->alpha_rep) {
        /* The same bit selects RGB/replicated-alpha for the RGB path. */
        snprintf(swizzle, sizeof(swizzle), ".aaa");
    } else {
        snprintf(swizzle, sizeof(swizzle), "%s", suffix);
    }

    /* Build the full variable reference */
    char var_ref[160];
    snprintf(var_ref, sizeof(var_ref), "%s%s", base_expr, swizzle);

    /* Apply input mapping */
    switch (input->mapping) {
    case NV2A_MAP_UNSIGNED_IDENTITY:
        /* x - passthrough */
        n = snprintf(buf + *off, bufsize - *off, "max(%s, 0.0)", var_ref);
        break;
    case NV2A_MAP_UNSIGNED_INVERT:
        /* 1 - x, clamped to [0,1] */
        n = snprintf(buf + *off, bufsize - *off,
                     "(1.0 - clamp(%s, 0.0, 1.0))", var_ref);
        break;
    case NV2A_MAP_EXPAND_NORMAL:
        /* 2x - 1 */
        n = snprintf(buf + *off, bufsize - *off,
                     "(2.0 * max(%s, 0.0) - 1.0)", var_ref);
        break;
    case NV2A_MAP_EXPAND_NEGATE:
        /* 1 - 2x */
        n = snprintf(buf + *off, bufsize - *off,
                     "(1.0 - 2.0 * max(%s, 0.0))", var_ref);
        break;
    case NV2A_MAP_HALFBIAS_NORMAL:
        /* x - 0.5 */
        n = snprintf(buf + *off, bufsize - *off,
                     "(max(%s, 0.0) - 0.5)", var_ref);
        break;
    case NV2A_MAP_HALFBIAS_NEGATE:
        /* 0.5 - x */
        n = snprintf(buf + *off, bufsize - *off,
                     "(0.5 - max(%s, 0.0))", var_ref);
        break;
    case NV2A_MAP_SIGNED_IDENTITY:
        /* x (allow negative values) */
        n = snprintf(buf + *off, bufsize - *off, "%s", var_ref);
        break;
    case NV2A_MAP_SIGNED_NEGATE:
        /* -x */
        n = snprintf(buf + *off, bufsize - *off, "(-%s)", var_ref);
        break;
    default:
        n = snprintf(buf + *off, bufsize - *off, "%s", var_ref);
        break;
    }
    if (n > 0) *off += n;
}

/**
 * Emit HLSL expression for the output mapping (scale/bias).
 */
static const char *output_map_prefix(NV2AOutputMapping map)
{
    switch (map) {
    case NV2A_OUT_IDENTITY:         return "";
    case NV2A_OUT_BIAS:             return "(";
    case NV2A_OUT_SHIFTLEFT_1:      return "(";
    case NV2A_OUT_SHIFTLEFT_1_BIAS: return "((";
    case NV2A_OUT_SHIFTLEFT_2:      return "(";
    case NV2A_OUT_SHIFTRIGHT_1:     return "(";
    default:                        return "";
    }
}

static const char *output_map_suffix(NV2AOutputMapping map)
{
    switch (map) {
    case NV2A_OUT_IDENTITY:         return "";
    case NV2A_OUT_BIAS:             return " - 0.5)";
    case NV2A_OUT_SHIFTLEFT_1:      return " * 2.0)";
    case NV2A_OUT_SHIFTLEFT_1_BIAS: return " - 0.5) * 2.0)";
    case NV2A_OUT_SHIFTLEFT_2:      return " * 4.0)";
    case NV2A_OUT_SHIFTRIGHT_1:     return " * 0.5)";
    default:                        return "";
    }
}


int k1sh_pixel(const NV2ACombinerState *state, const K1PixelExtra *x, char *buf, int bufsize)
{
    int off = 0, i;
    for (i = 0; i < 4; ++i)
        if (state->tex_mode[i] != NV2A_TEXMODE_NONE && state->tex_mode[i] != NV2A_TEXMODE_PASSTHRU &&
            state->tex_mode[i] != NV2A_TEXMODE_DOTPRODUCT)
            EMIT("%s tex%d : register(s%d);\n", state->tex_mode[i] == NV2A_TEXMODE_CUBEMAP ? "samplerCUBE" :
                 state->tex_mode[i] == NV2A_TEXMODE_3D ? "sampler3D" : "sampler2D", i, i);
    EMIT("float4 c0[8] : register(c0);\nfloat4 c1[8] : register(c8);\nfloat4 fc0 : register(c16);\n"
         "float4 fc1 : register(c17);\nfloat4 fog_color : register(c18);\nfloat4 tex_scale[4] : register(c19);\n");
    EMIT("float4 main(float4 color0 : COLOR0, float4 color1 : COLOR1, float4 tc0 : TEXCOORD0, float4 tc1 : TEXCOORD1,\n"
         "  float4 tc2 : TEXCOORD2, float4 tc3 : TEXCOORD3, float4 fog : TEXCOORD4%s) : COLOR0 {\n", x->screen ? ", float2 at : VPOS" : "");
    EMIT("  float4 r_zero = 0, r_c0 = c0[0], r_c1 = c1[0];\n");
    EMIT("  float4 r_fog = float4(fog_color.rgb, %s);\n", x->fog ? "saturate(fog.x)" : "1.0");
    EMIT("  float4 r_v0 = color0, r_v1 = color1;\n");
    for (i = 0; i < 4; ++i) {
        const int src = state->input_tex[i] < 0 || state->input_tex[i] > 3 ? 0 : state->input_tex[i];
        int sampled = 1;
        switch (state->tex_mode[i]) {
        case NV2A_TEXMODE_NONE:
            EMIT("  float4 r_t%d = float4(0,0,0,1);\n", i); sampled = 0; break;
        case NV2A_TEXMODE_PASSTHRU:
            EMIT("  float4 r_t%d = tc%d;\n", i, i); sampled = 0; break;
        case NV2A_TEXMODE_DPNDNT_GB:
            EMIT("  float4 r_t%d = tex2D(tex%d, r_t%d.gb);\n", i, i, src); break;
        case NV2A_TEXMODE_DPNDNT_AR:
            EMIT("  float4 r_t%d = tex2D(tex%d, r_t%d.ar);\n", i, i, src); break;
        case NV2A_TEXMODE_DOTPRODUCT:
        case NV2A_TEXMODE_DOT_ST:
            switch (state->dot_map[i]) {
            case 1: EMIT("  float3 dm%d = (r_t%d.rgb * 255.0 - 128.0) / 127.0;\n", i, src); break;
            case 2: EMIT("  float3 dr%d = r_t%d.rgb * 255.0;\n  float3 dm%d = lerp((dr%d + 0.5) / 127.5, (dr%d - 255.5) / 127.5, step(128.0, dr%d));\n", i, src, i, i, i, i); break;
            case 3: EMIT("  float3 dr%d = r_t%d.rgb * 255.0;\n  float3 dm%d = lerp(dr%d / 127.0, (dr%d - 256.0) / 127.0, step(128.0, dr%d));\n", i, src, i, i, i, i); break;
            case 4: EMIT("  float4 dr%d = floor(saturate(r_t%d) * 255.0);\n  float3 dm%d = float3((dr%d.a * 256.0 + dr%d.r) / 65535.0, (dr%d.g * 256.0 + dr%d.b) / 65535.0, 1.0);\n", i, src, i, i, i, i, i); break;
            default: EMIT("  float3 dm%d = r_t%d.rgb;\n", i, src); break;
            }
            EMIT("  float dot%d = dot(tc%d.xyz, dm%d);\n", i, i, i);
            if (state->tex_mode[i] == NV2A_TEXMODE_DOTPRODUCT || i == 0) { EMIT("  float4 r_t%d = 0;\n", i); sampled = 0; }
            else EMIT("  float4 r_t%d = tex2D(tex%d, float2(dot%d, dot%d) * tex_scale[%d].xy);\n", i, i, i - 1, i, i);
            break;
        case NV2A_TEXMODE_CUBEMAP:
            EMIT("  float4 r_t%d = texCUBE(tex%d, tc%d.xyz);\n", i, i, i); break;
        case NV2A_TEXMODE_3D:
            EMIT("  float4 r_t%d = tex3D(tex%d, tc%d.xyz / (abs(tc%d.w) > 1e-20 ? tc%d.w : 1.0));\n", i, i, i, i, i); break;
        default:
            /* The sky reads the depth picture at its own pixel; interpolated
             * coordinates drift where a triangle crosses the camera plane. */
            if (x->screen == (uint32_t)i + 1u) EMIT("  float4 r_t%d = tex2D(tex%d, (at + 0.5) * tex_scale[%d].zw);\n", i, i, i);
            else EMIT("  float4 r_t%d = tex2D(tex%d, (tc%d.xy / (abs(tc%d.w) > 1e-20 ? tc%d.w : 1.0)) * tex_scale[%d].xy);\n", i, i, i, i, i, i);
        }
        /* Bits 0-3: depth buffer read as ARGB8. 4-7: as ABGR8. 8-11: swap red and blue. */
        if (sampled && (x->depth & (0x11u << i)))
            EMIT("  float dz%d = floor(r_t%d.x * 16777215.0 + 0.5), dh%d = floor(dz%d / 65536.0), dl%d = floor((dz%d - dh%d * 65536.0) / 256.0);\n"
                 "  r_t%d = float4(dh%d, dl%d, dz%d - dh%d * 65536.0 - dl%d * 256.0, 0.0).%s / 255.0;\n",
                 i, i, i, i, i, i, i, i, i, i, i, i, i, (x->depth & (1u << i)) ? "yzwx" : "wzyx");
        if (sampled && (x->depth & (0x100u << i))) EMIT("  r_t%d = r_t%d.bgra;\n", i, i);
        if (sampled && (x->opaque & (1u << i))) EMIT("  r_t%d.a = 1.0;\n", i);
        if (sampled && (x->alpha_kill & (1u << i))) EMIT("  clip(r_t%d.a - 0.0001);\n", i);
    }
    EMIT("  float4 r_r0 = float4(0, 0, 0, r_t0.a);\n  float4 r_r1 = 0;\n");
    /* ---- General combiner stages ---- */
    for (i = 0; i < state->num_stages; i++) {
        const NV2ACombinerInput *rgb_in  = state->stages[i].rgb_input;
        const NV2ACombinerInput *alpha_in = state->stages[i].alpha_input;
        const NV2ACombinerOutput *rgb_out = &state->stages[i].rgb_output;
        const NV2ACombinerOutput *alpha_out = &state->stages[i].alpha_output;

        EMIT("    /* ---- Stage %d ---- */\n", i);
        EMIT("    {\n");

        /* Xbox combiners normally share stage-zero constants. They only
         * select the stage-indexed value when the corresponding UNIQUE flag
         * is set (Xemu psh.c get_var()). */
        EMIT("    r_c0 = c0[%d];\n",
             (state->flags & NV2A_COMBINER_FLAG_UNIQUE_C0) ? i : 0);
        EMIT("    r_c1 = c1[%d];\n",
             (state->flags & NV2A_COMBINER_FLAG_UNIQUE_C1) ? i : 0);
        /* General-combiner RGB and alpha halves read the same pre-stage
         * register file. Xemu generates both calculations before committing
         * either set of destinations; snapshot mutable inputs to preserve
         * that NV2A behavior while emitting the paths separately. */
        EMIT("        float4 stage_v0 = r_v0;\n");
        EMIT("        float4 stage_v1 = r_v1;\n");
        EMIT("        float4 stage_t0 = r_t0;\n");
        EMIT("        float4 stage_t1 = r_t1;\n");
        EMIT("        float4 stage_t2 = r_t2;\n");
        EMIT("        float4 stage_t3 = r_t3;\n");
        EMIT("        float4 stage_r0 = r_r0;\n");
        EMIT("        float4 stage_r1 = r_r1;\n");

        /*
         * RGB path: compute AB and CD products
         *
         * AB_rgb = map(A) * map(B)    (component-wise, or dot3 if ab_dot)
         * CD_rgb = map(C) * map(D)    (component-wise, or dot3 if cd_dot)
         */
        EMIT("    {\n");

        /* AB product */
        EMIT("        float3 a_rgb = ");
        emit_mapped_input(buf, bufsize, &off, &rgb_in[0], ".rgb", i);
        EMIT(";\n");
        EMIT("        float3 b_rgb = ");
        emit_mapped_input(buf, bufsize, &off, &rgb_in[1], ".rgb", i);
        EMIT(";\n");

        if (rgb_out->ab_dot) {
            EMIT("        float3 ab_rgb = float3(dot(a_rgb, b_rgb), "
                 "dot(a_rgb, b_rgb), dot(a_rgb, b_rgb));\n");
        } else {
            EMIT("        float3 ab_rgb = a_rgb * b_rgb;\n");
        }

        /* CD product */
        EMIT("        float3 c_rgb = ");
        emit_mapped_input(buf, bufsize, &off, &rgb_in[2], ".rgb", i);
        EMIT(";\n");
        EMIT("        float3 d_rgb = ");
        emit_mapped_input(buf, bufsize, &off, &rgb_in[3], ".rgb", i);
        EMIT(";\n");

        if (rgb_out->cd_dot) {
            EMIT("        float3 cd_rgb = float3(dot(c_rgb, d_rgb), "
                 "dot(c_rgb, d_rgb), dot(c_rgb, d_rgb));\n");
        } else {
            EMIT("        float3 cd_rgb = c_rgb * d_rgb;\n");
        }

        /* Sum or mux */
        if (rgb_out->mux_sum) {
            if (state->flags & 0x1u)
                EMIT("        float3 sum_rgb = (r_r0.a >= 0.5) ? cd_rgb : ab_rgb;\n");
            else
                EMIT("        float3 sum_rgb = (frac(floor(r_r0.a * 255.0) * 0.5) > 0.25) ? cd_rgb : ab_rgb;\n");
        } else {
            EMIT("        float3 sum_rgb = ab_rgb + cd_rgb;\n");
        }

        /* Apply output mapping (scale/bias) */
        const char *omp = output_map_prefix(rgb_out->output_map);
        const char *oms = output_map_suffix(rgb_out->output_map);

        /* Write to destination registers */
        if (rgb_out->ab_dst != NV2A_REG_ZERO) {
            EMIT("        %s.rgb = clamp(%sab_rgb%s, -1.0, 1.0);\n",
                 reg_name(rgb_out->ab_dst), omp, oms);
            if (rgb_out->ab_blue_to_alpha)
                EMIT("        %s.a = clamp(%sab_rgb.b%s, -1.0, 1.0);\n",
                     reg_name(rgb_out->ab_dst), omp, oms);
        }
        if (rgb_out->cd_dst != NV2A_REG_ZERO) {
            EMIT("        %s.rgb = clamp(%scd_rgb%s, -1.0, 1.0);\n",
                 reg_name(rgb_out->cd_dst), omp, oms);
            if (rgb_out->cd_blue_to_alpha)
                EMIT("        %s.a = clamp(%scd_rgb.b%s, -1.0, 1.0);\n",
                     reg_name(rgb_out->cd_dst), omp, oms);
        }
        if (rgb_out->sum_dst != NV2A_REG_ZERO) {
            EMIT("        %s.rgb = clamp(%ssum_rgb%s, -1.0, 1.0);\n",
                 reg_name(rgb_out->sum_dst), omp, oms);
        }

        EMIT("    }\n");

        /*
         * Alpha path: same structure but scalar operations.
         * Uses .a swizzle for all reads/writes.
         */
        EMIT("    {\n");

        EMIT("        float a_a = ");
        emit_mapped_input(buf, bufsize, &off, &alpha_in[0], ".a", i);
        EMIT(";\n");
        EMIT("        float b_a = ");
        emit_mapped_input(buf, bufsize, &off, &alpha_in[1], ".a", i);
        EMIT(";\n");
        EMIT("        float ab_a = a_a * b_a;\n");

        EMIT("        float c_a = ");
        emit_mapped_input(buf, bufsize, &off, &alpha_in[2], ".a", i);
        EMIT(";\n");
        EMIT("        float d_a = ");
        emit_mapped_input(buf, bufsize, &off, &alpha_in[3], ".a", i);
        EMIT(";\n");
        EMIT("        float cd_a = c_a * d_a;\n");

        if (alpha_out->mux_sum) {
            if (state->flags & 0x1u)
                EMIT("        float sum_a = (r_r0.a >= 0.5) ? cd_a : ab_a;\n");
            else
                EMIT("        float sum_a = (frac(floor(r_r0.a * 255.0) * 0.5) > 0.25) ? cd_a : ab_a;\n");
        } else {
            EMIT("        float sum_a = ab_a + cd_a;\n");
        }

        /* Alpha output mapping */
        omp = output_map_prefix(alpha_out->output_map);
        oms = output_map_suffix(alpha_out->output_map);

        if (alpha_out->ab_dst != NV2A_REG_ZERO) {
            EMIT("        %s.a = clamp(%sab_a%s, -1.0, 1.0);\n",
                 reg_name(alpha_out->ab_dst), omp, oms);
        }
        if (alpha_out->cd_dst != NV2A_REG_ZERO) {
            EMIT("        %s.a = clamp(%scd_a%s, -1.0, 1.0);\n",
                 reg_name(alpha_out->cd_dst), omp, oms);
        }
        if (alpha_out->sum_dst != NV2A_REG_ZERO) {
            EMIT("        %s.a = clamp(%ssum_a%s, -1.0, 1.0);\n",
                 reg_name(alpha_out->sum_dst), omp, oms);
        }

        EMIT("    }\n");
        EMIT("    }\n\n");
    }

    /* ---- Final combiner ----
     *
     * The NV2A final combiner computes:
     *   result.rgb = D + lerp(C, B, A)
     *              = D + A*B + (1-A)*C
     *   result.a   = G.a
     *
     * Additionally, E*F is computed and made available as the EF_PROD
     * register, and V1+R0 is available as V1R0_SUM. These are computed
     * BEFORE the final combiner reads its inputs.
     */
    EMIT("    /* ---- Final Combiner ---- */\n");

    /* Compute specials: EF product and V1R0 sum */
    EMIT("    float4 r_ef = float4(0, 0, 0, 0);\n");
    EMIT("    float4 r_v1r0sum = float4(0, 0, 0, 0);\n");

    /* E * F product */
    EMIT("    {\n");
    EMIT("        float4 e_val = float4(");
    emit_mapped_input(buf, bufsize, &off, &state->final_input[4], ".rgb", -1);
    EMIT(", ");
    emit_mapped_input(buf, bufsize, &off, &state->final_input[4], ".a", -1);
    EMIT(");\n");
    EMIT("        float4 f_val = float4(");
    emit_mapped_input(buf, bufsize, &off, &state->final_input[5], ".rgb", -1);
    EMIT(", ");
    emit_mapped_input(buf, bufsize, &off, &state->final_input[5], ".a", -1);
    EMIT(");\n");
    EMIT("        r_ef = e_val * f_val;\n");
    EMIT("    }\n");

    /* V1 + R0 final-combiner special, including complement flags. */
    EMIT("    r_v1r0sum = float4((%s + %s).rgb, 0.0);\n",
         state->final_inv_v1 ? "(1.0 - r_v1)" : "r_v1",
         state->final_inv_r0 ? "(1.0 - r_r0)" : "r_r0");
    if (state->final_clamp_sum)
        EMIT("    r_v1r0sum = saturate(r_v1r0sum);\n");
    EMIT("\n");

    /* Final combiner: result.rgb = D + A*B + (1-A)*C */
    /* Use last stage index for C0/C1 references in final combiner */
    {
        int fc_stage = -1;

        EMIT("    float4 result;\n");
        EMIT("    {\n");

        /* Read final combiner inputs A, B, C, D */
        EMIT("        float3 fc_a = ");
        emit_mapped_input(buf, bufsize, &off, &state->final_input[0], ".rgb", fc_stage);
        EMIT(";\n");
        EMIT("        float3 fc_b = ");
        emit_mapped_input(buf, bufsize, &off, &state->final_input[1], ".rgb", fc_stage);
        EMIT(";\n");
        EMIT("        float3 fc_c = ");
        emit_mapped_input(buf, bufsize, &off, &state->final_input[2], ".rgb", fc_stage);
        EMIT(";\n");
        EMIT("        float3 fc_d = ");
        emit_mapped_input(buf, bufsize, &off, &state->final_input[3], ".rgb", fc_stage);
        EMIT(";\n");

        /* result.rgb = D + lerp(C, B, A) = D + A*B + (1-A)*C */
        EMIT("        result.rgb = saturate(fc_d + fc_a * fc_b + (1.0 - fc_a) * fc_c);\n");

        /* result.a = G.a */
        EMIT("        result.a = ");
        emit_mapped_input(buf, bufsize, &off, &state->final_input[6], ".a", fc_stage);
        EMIT(";\n");

        EMIT("    }\n\n");
    }

    EMIT("  return result;\n}\n");
    return off;
}
