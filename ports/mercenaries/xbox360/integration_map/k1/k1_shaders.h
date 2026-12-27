/* K1-RS19: decoded NV2A shader state, shared by k1_shaders.cpp and k1_draw.cpp.
 * Types come from src/d3d/d3d8_vsh.h and src/d3d/d3d8_combiners.h. */
#ifndef K1_SHADERS_H
#define K1_SHADERS_H
#ifdef K1_HOST_TEST
#include <windows.h>
#else
#include <xtl.h>
#endif
typedef unsigned __int8 uint8_t; typedef unsigned __int16 uint16_t; typedef unsigned __int32 uint32_t;

#define NV2A_VS_MAX_INSTRUCTIONS    136

/** Number of constant registers (c0 - c191). */
#define NV2A_VS_MAX_CONSTANTS       192

/** Number of input attribute registers (v0 - v15). */
#define NV2A_VS_MAX_INPUTS          16

/** Number of temporary registers (R0 - R11, plus R12 = oPos). */
#define NV2A_VS_MAX_TEMPS           13

/** Maximum number of shader programs that can be stored. */
#define NV2A_VS_MAX_SLOTS           128

/** Shader cache size (hashed microcode -> compiled shader). */
#define NV2A_VS_CACHE_SIZE          64

/* ================================================================
 * NV2A VS Instruction Encoding (128 bits = 4 DWORDs)
 *
 * Each instruction is composed of 4 x 32-bit words:
 *
 * Word 0 (ILU/misc):
 *   [31:29] - Reserved / type
 *   [28:25] - ILU opcode (4 bits)
 *   [24:21] - MAC opcode (4 bits)
 *   [20:13] - Const index (8 bits) - constant register selector
 *   [12:9]  - Input reg (v#) (4 bits) - which v0-v15 register
 *   [8]     - Source A negate
 *   [7:4]   - Source A register type + index (mux field A)
 *   [3:0]   - Source A swizzle X component (2 bits in combined field)
 *
 * Word 1 (Source A/B):
 *   [31:24] - Source A swizzle (Y, Z, W components) + remaining bits
 *   [23:16] - Source B register select + negate + type
 *   [15:0]  - Source B swizzle + remaining fields
 *
 * Word 2 (Source C / MAC dest):
 *   [31:16] - Source C register select + negate + swizzle
 *   [15:12] - MAC dest temp register index
 *   [11:8]  - MAC dest write mask (xyzw)
 *   [7:3]   - MAC dest output register mux
 *   [2:0]   - Remaining source C bits
 *
 * Word 3 (ILU dest / final):
 *   [31:28] - ILU dest temp register index
 *   [27:24] - ILU dest write mask (xyzw)
 *   [23:19] - ILU dest output register mux
 *   [18:1]  - Reserved / other fields
 *   [0]     - Final instruction flag (1 = last instruction in program)
 *
 * NOTE: The exact bit layout follows the xemu/envytools conventions.
 * The fields below are extracted using shift-and-mask operations
 * matching the NV2A hardware encoding.
 * ================================================================ */

/* ================================================================
 * Opcode Enumerations
 * ================================================================ */

/**
 * MAC unit opcodes.
 *
 * The MAC unit handles multiply-accumulate class operations.
 * It reads up to 3 source operands (A, B, C) and writes one destination.
 */
typedef enum NV2AVshMacOp {
    NV2A_VSH_MAC_NOP = 0,   /* No operation */
    NV2A_VSH_MAC_MOV = 1,   /* dst = A */
    NV2A_VSH_MAC_MUL = 2,   /* dst = A * B */
    NV2A_VSH_MAC_ADD = 3,   /* dst = A + C */
    NV2A_VSH_MAC_MAD = 4,   /* dst = A * B + C */
    NV2A_VSH_MAC_DP3 = 5,   /* dst = dot3(A.xyz, B.xyz) */
    NV2A_VSH_MAC_DPH = 6,   /* dst = dot3(A.xyz, B.xyz) + B.w */
    NV2A_VSH_MAC_DP4 = 7,   /* dst = dot4(A, B) */
    NV2A_VSH_MAC_DST = 8,   /* dst = distance vector */
    NV2A_VSH_MAC_MIN = 9,   /* dst = min(A, B) */
    NV2A_VSH_MAC_MAX = 10,  /* dst = max(A, B) */
    NV2A_VSH_MAC_SLT = 11,  /* dst = (A < B) ? 1.0 : 0.0 */
    NV2A_VSH_MAC_SGE = 12,  /* dst = (A >= B) ? 1.0 : 0.0 */
    NV2A_VSH_MAC_ARL = 13,  /* a0.x = floor(A.x) */
    NV2A_VSH_MAC_COUNT = 14,
} NV2AVshMacOp;

/**
 * ILU unit opcodes.
 *
 * The ILU unit handles transcendental/reciprocal operations.
 * It reads source operand C and writes one destination.
 * The ILU operates in parallel with the MAC unit.
 */
typedef enum NV2AVshIluOp {
    NV2A_VSH_ILU_NOP = 0,   /* No operation */
    NV2A_VSH_ILU_MOV = 1,   /* dst = C */
    NV2A_VSH_ILU_RCP = 2,   /* dst = 1.0 / C.x (scalar, replicated) */
    NV2A_VSH_ILU_RCC = 3,   /* dst = clamp(1.0/C.x, 5.42e-36, 1.884e+19) */
    NV2A_VSH_ILU_RSQ = 4,   /* dst = 1.0 / sqrt(abs(C.x)) */
    NV2A_VSH_ILU_EXP = 5,   /* dst = exp2(C.x) */
    NV2A_VSH_ILU_LOG = 6,   /* dst = log2(abs(C.x)) */
    NV2A_VSH_ILU_LIT = 7,   /* dst = lighting helper */
    NV2A_VSH_ILU_COUNT = 8,
} NV2AVshIluOp;

/**
 * Source operand register types.
 *
 * Each source operand selects from one of three register banks.
 */
typedef enum NV2AVshRegType {
    NV2A_VSH_REG_TEMP   = 0,  /* R0-R11 (R12 = oPos alias) */
    NV2A_VSH_REG_INPUT  = 1,  /* v0-v15 */
    NV2A_VSH_REG_CONST  = 2,  /* c0-c191 (may be indexed via a0) */
    NV2A_VSH_REG_COUNT  = 3,
} NV2AVshRegType;

/**
 * Output register selectors.
 *
 * When a MAC/ILU destination targets an output register, these
 * identify which output. If the mux value is 0xFF, the write
 * goes only to a temp register.
 */
typedef enum NV2AVshOutputReg {
    NV2A_VSH_OUT_POS  = 0,   /* oPos (clip-space position) */
    NV2A_VSH_OUT_D0   = 3,   /* oD0 (diffuse color) */
    NV2A_VSH_OUT_D1   = 4,   /* oD1 (specular color) */
    NV2A_VSH_OUT_FOG  = 5,   /* oFog (fog factor) */
    NV2A_VSH_OUT_PTS  = 6,   /* oPts (point size) */
    NV2A_VSH_OUT_B0   = 7,   /* oB0 (back diffuse) */
    NV2A_VSH_OUT_B1   = 8,   /* oB1 (back specular) */
    NV2A_VSH_OUT_T0   = 9,   /* oT0 (texcoord 0) */
    NV2A_VSH_OUT_T1   = 10,  /* oT1 (texcoord 1) */
    NV2A_VSH_OUT_T2   = 11,  /* oT2 (texcoord 2) */
    NV2A_VSH_OUT_T3   = 12,  /* oT3 (texcoord 3) */
    NV2A_VSH_OUT_NONE = 0xFF, /* No output register write */
} NV2AVshOutputReg;

/* ================================================================
 * Parsed Instruction Representation
 * ================================================================ */

/**
 * Swizzle encoding for one component.
 * Each component selector picks from {x=0, y=1, z=2, w=3}.
 */
typedef struct NV2AVshSwizzle {
    uint8_t x;  /* 0=x, 1=y, 2=z, 3=w */
    uint8_t y;
    uint8_t z;
    uint8_t w;
} NV2AVshSwizzle;

/**
 * A fully decoded source operand.
 */
typedef struct NV2AVshSrcOperand {
    NV2AVshRegType  reg_type;    /* TEMP, INPUT, or CONST */
    int             reg_index;   /* Register number within the bank */
    int             negate;      /* 1 = negate the value */
    NV2AVshSwizzle  swizzle;     /* Per-component swizzle */
    int             rel_addr;    /* 1 = use a0.x relative addressing (CONST only) */
} NV2AVshSrcOperand;

/**
 * A fully decoded destination operand.
 */
typedef struct NV2AVshDstOperand {
    int               temp_reg;    /* Temp register index (0-12), or -1 if none */
    NV2AVshOutputReg  output_reg;  /* Output register, or NV2A_VSH_OUT_NONE */
    uint8_t           write_mask;  /* Bitmask: bit3=x, bit2=y, bit1=z, bit0=w */
    uint8_t           output_write_mask;
} NV2AVshDstOperand;

/**
 * A fully decoded NV2A vertex shader instruction.
 *
 * Each 128-bit instruction slot can encode both a MAC operation
 * and an ILU operation that execute in parallel. Either (or both)
 * may be NOP.
 */
typedef struct NV2AVshInstruction {
    /* MAC unit */
    NV2AVshMacOp    mac_op;
    NV2AVshSrcOperand mac_src[3];  /* A, B, C */
    NV2AVshDstOperand mac_dst;

    /* ILU unit */
    NV2AVshIluOp    ilu_op;
    NV2AVshSrcOperand ilu_src;     /* C (ILU only reads source C) */
    NV2AVshDstOperand ilu_dst;

    /* Constant register index (shared) */
    int             const_index;

    /* Input register index v# (shared) */
    int             input_index;

    /* Final instruction flag */
    int             is_final;
} NV2AVshInstruction;

/**
 * A complete parsed vertex shader program.
 */
typedef struct NV2AVshProgram {
    NV2AVshInstruction  insns[NV2A_VS_MAX_INSTRUCTIONS];
    int                 length;     /* Number of instructions */

    /* Bitmask of input registers read (v0-v15). Bit N = vN is used.
     * Used to determine the required input layout. */
    uint16_t            inputs_read;
} NV2AVshProgram;

typedef enum NV2ACombinerRegister {
    NV2A_REG_ZERO       = 0,   /* Constant zero (reads 0.0) */
    NV2A_REG_C0         = 1,   /* Per-stage constant color 0 */
    NV2A_REG_C1         = 2,   /* Per-stage constant color 1 */
    NV2A_REG_FOG        = 3,   /* Fog factor (interpolated) */
    NV2A_REG_V0         = 4,   /* Primary color (diffuse) */
    NV2A_REG_V1         = 5,   /* Secondary color (specular) */
    /* 6, 7 reserved */
    NV2A_REG_T0         = 8,   /* Texture 0 sample result */
    NV2A_REG_T1         = 9,   /* Texture 1 sample result */
    NV2A_REG_T2         = 10,  /* Texture 2 sample result */
    NV2A_REG_T3         = 11,  /* Texture 3 sample result */
    NV2A_REG_R0         = 12,  /* Temporary register 0 (also SPARE0) */
    NV2A_REG_R1         = 13,  /* Temporary register 1 (also SPARE1) */
    /* Final combiner only: */
    NV2A_REG_V1R0_SUM   = 14,  /* V1+R0 sum (final combiner) */
    NV2A_REG_EF_PROD    = 15,  /* E*F product (final combiner) */
    NV2A_REG_COUNT       = 16,
} NV2ACombinerRegister;

/* Aliases used in documentation and comments */
#define NV2A_REG_SPARE0  NV2A_REG_R0
#define NV2A_REG_SPARE1  NV2A_REG_R1

/**
 * Input mapping modes.
 *
 * Applied to the selected register value before it enters the
 * multiply. These implement common math operations as a pre-step.
 *
 * All inputs are clamped to [0,1] after texture sampling / interpolation,
 * then these mappings produce the final value fed to the multiplier:
 *
 *   UNSIGNED_IDENTITY : x        (passthrough, range [0,1])
 *   UNSIGNED_INVERT   : 1 - x    (complement, range [0,1])
 *   EXPAND_NORMAL     : 2x - 1   (expand to [-1,1])
 *   EXPAND_NEGATE     : 1 - 2x   (expand + negate)
 *   HALFBIAS_NORMAL   : x - 0.5  (shift to [-0.5,0.5])
 *   HALFBIAS_NEGATE   : 0.5 - x  (shift + negate)
 *   SIGNED_IDENTITY   : x        (signed passthrough, allows negative)
 *   SIGNED_NEGATE     : -x       (negate)
 */
typedef enum NV2AInputMapping {
    NV2A_MAP_UNSIGNED_IDENTITY = 0,
    NV2A_MAP_UNSIGNED_INVERT   = 1,
    NV2A_MAP_EXPAND_NORMAL     = 2,
    NV2A_MAP_EXPAND_NEGATE     = 3,
    NV2A_MAP_HALFBIAS_NORMAL   = 4,
    NV2A_MAP_HALFBIAS_NEGATE   = 5,
    NV2A_MAP_SIGNED_IDENTITY   = 6,
    NV2A_MAP_SIGNED_NEGATE     = 7,
    NV2A_MAP_COUNT             = 8,
} NV2AInputMapping;

/**
 * Output scale/bias modes.
 *
 * Applied to the stage output (AB+CD or AB.CD) before writing
 * to the destination register.
 */
typedef enum NV2AOutputMapping {
    NV2A_OUT_IDENTITY           = 0,  /* x */
    NV2A_OUT_BIAS               = 1,  /* x - 0.5 */
    NV2A_OUT_SHIFTLEFT_1        = 2,  /* x * 2 */
    NV2A_OUT_SHIFTLEFT_1_BIAS   = 3,  /* (x - 0.5) * 2 */
    NV2A_OUT_SHIFTLEFT_2        = 4,  /* x * 4 */
    NV2A_OUT_SHIFTRIGHT_1       = 5,  /* x / 2 */
    NV2A_OUT_COUNT              = 6,
} NV2AOutputMapping;

/**
 * Texture addressing modes per stage.
 * Encoded in the pixel shader DWORD token.
 */
typedef enum NV2ATextureMode {
    NV2A_TEXMODE_NONE       = 0x00,
    NV2A_TEXMODE_2D         = 0x01,
    NV2A_TEXMODE_3D         = 0x02,
    NV2A_TEXMODE_CUBEMAP    = 0x03,
    NV2A_TEXMODE_PASSTHRU   = 0x04,
    NV2A_TEXMODE_DOT_ST     = 0x09,
    NV2A_TEXMODE_DPNDNT_AR  = 0x0F,
    NV2A_TEXMODE_DPNDNT_GB  = 0x10,
    NV2A_TEXMODE_DOTPRODUCT = 0x11,
} NV2ATextureMode;

/* ================================================================
 * Combiner Stage Input / Output Descriptors
 * ================================================================ */

/**
 * A single combiner input selection.
 *
 * Packed in hardware as 8 bits:
 *   [3:0] register   - which register to read (NV2ACombinerRegister)
 *   [4]   alpha_rep   - 0: use full RGBA, 1: replicate alpha to all channels
 *   [7:5] mapping    - input mapping mode (NV2AInputMapping)
 */
typedef struct NV2ACombinerInput {
    NV2ACombinerRegister reg;       /* Source register */
    int                  alpha_rep; /* 1 = replicate alpha to RGB */
    NV2AInputMapping     mapping;   /* Input mapping function */
} NV2ACombinerInput;

/**
 * Output configuration for one channel (RGB or alpha) of a stage.
 *
 * Packed in hardware output word:
 *   [3:0]  ab_dst       - destination register for AB product
 *   [7:4]  cd_dst       - destination register for CD product
 *   [11:8] sum_dst      - destination register for AB+CD sum
 *   [12]   cd_dot       - 1: CD uses dot product instead of multiply
 *   [13]   ab_dot       - 1: AB uses dot product instead of multiply
 *   [14]   mux_sum      - 1: mux instead of sum (R0.a selects AB or CD)
 *   [17:15] output_map  - output scale/bias (NV2AOutputMapping)
 *   [18]   ab_cd_mux    - unused alias, same as mux_sum
 *
 * The "dot product" flag means AB = dot3(A, B) instead of A * B
 * component-wise. This is the key to bump mapping on NV2A.
 */
typedef struct NV2ACombinerOutput {
    NV2ACombinerRegister ab_dst;     /* Where to write A*B (or 0=discard) */
    NV2ACombinerRegister cd_dst;     /* Where to write C*D (or 0=discard) */
    NV2ACombinerRegister sum_dst;    /* Where to write AB+CD (or 0=discard) */
    int                  ab_dot;     /* 1 = dot product for AB */
    int                  cd_dot;     /* 1 = dot product for CD */
    int                  mux_sum;    /* 1 = mux(R0.a, AB, CD) instead of AB+CD */
    int                  ab_blue_to_alpha;
    int                  cd_blue_to_alpha;
    NV2AOutputMapping    output_map; /* Scale/bias applied to results */
} NV2ACombinerOutput;

/* ================================================================
 * Full Combiner State
 * ================================================================ */

/** Maximum number of general combiner stages (NV2A hardware limit). */
#define NV2A_MAX_COMBINER_STAGES 8

/** Maximum texture stages. */
#define NV2A_MAX_TEXTURES 4

/* D3DPS_COMBINERCOUNT flag values after the hardware control word is
 * shifted right by eight bits. These match Xemu's
 * PS_COMBINERCOUNTFLAGS definitions. */
#define NV2A_COMBINER_FLAG_MUX_MSB   0x0001u
#define NV2A_COMBINER_FLAG_UNIQUE_C0 0x0010u
#define NV2A_COMBINER_FLAG_UNIQUE_C1 0x0100u

/**
 * Complete NV2A register combiner configuration.
 *
 * This holds everything needed to generate an equivalent HLSL pixel
 * shader. Games set this up via SetPixelShader (DWORD token) or by
 * individually setting the D3DRS_PS* render states.
 */
typedef struct NV2ACombinerState {
    /* --- General combiner stages --- */
    int num_stages;  /* Active stage count (1-8) */

    struct {
        /* Four inputs per channel: A, B, C, D */
        NV2ACombinerInput  rgb_input[4];
        NV2ACombinerInput  alpha_input[4];
        NV2ACombinerOutput rgb_output;
        NV2ACombinerOutput alpha_output;
    } stages[NV2A_MAX_COMBINER_STAGES];

    /* --- Final combiner --- */
    NV2ACombinerInput final_input[7]; /* A, B, C, D, E, F, G */

    /* --- Per-stage constant colors --- */
    DWORD c0[NV2A_MAX_COMBINER_STAGES]; /* D3DCOLOR (ARGB) per stage */
    DWORD c1[NV2A_MAX_COMBINER_STAGES]; /* D3DCOLOR (ARGB) per stage */

    /* --- Final combiner constants --- */
    DWORD final_c0; /* Final combiner C0 (same as stage[final].c0) */
    DWORD final_c1; /* Final combiner C1 (same as stage[final].c1) */

    /* --- Texture modes --- */
    NV2ATextureMode tex_mode[NV2A_MAX_TEXTURES];
    int input_tex[NV2A_MAX_TEXTURES];
    int dot_map[NV2A_MAX_TEXTURES];

    /* --- Flags --- */
    DWORD flags;     /* Combiner count flags (MUX/unique constants). */
    int final_clamp_sum;
    int final_inv_v1;
    int final_inv_r0;
    int polygon_offset;
    int flare_grid; /* bit 0: guest-texel filter; bit 1: guest-pixel reduction */
    int screen_depth_stage; /* stage + 1: sample matching screen depth */
    int guest_depth; /* interpolate guest window Z before normalization */ /* Shader writes guest polygon-biased depth. */
} NV2ACombinerState;

typedef struct K1PixelExtra { uint32_t fog, opaque, alpha_kill, depth, screen; } K1PixelExtra;
void d3d8_vsh_parse(const DWORD *microcode, int num_insns, NV2AVshProgram *program);
void d3d8_combiners_from_nv2a_registers(
    DWORD control, const DWORD rgb_inputs[8], const DWORD alpha_inputs[8],
    const DWORD rgb_outputs[8], const DWORD alpha_outputs[8],
    DWORD final_inputs_0, DWORD final_inputs_1, const DWORD factor0[8], const DWORD factor1[8],
    DWORD final_factor0, DWORD final_factor1, DWORD shader_stage_program,
    DWORD dot_mapping, DWORD other_stage_input, NV2ACombinerState *state);
int k1sh_vertex(const NV2AVshProgram *program, char *buf, int bufsize);
int k1sh_vertex_fixed(char *buf, int bufsize);
int k1sh_pixel(const NV2ACombinerState *state, const K1PixelExtra *x, char *buf, int bufsize);
#endif
