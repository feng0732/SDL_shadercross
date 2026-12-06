/*
  Unit tests for matrix row/column-major conversion in SDL_shadercross.

  The converter must preserve matrix *multiplication semantics* when the
  shader source and a target backend disagree about matrix major order; it
  must not merely shuffle bytes. These tests therefore treat two things as
  the contract:

    1. The numeric matrix values that survive a cross-backend round trip.
    2. The SPIR-V resource layout decorations (member offsets, matrix
       strides and RowMajor/ColMajor) that define the memory contract.

  Generated source text is only checked for structural substrings that any
  conforming backend must contain; a particular compiler's exact formatting
  is never treated as the single correct answer.
*/

#include <SDL3/SDL.h>
#include <SDL3_shadercross/SDL_shadercross.h>
#include <SDL3/SDL_test.h>

#include "shaders/hinc/matrix_layout.vert.hlsl.h"
#include "shaders/hinc/matrix_transpose.vert.hlsl.h"
#include "shaders/hinc/matrix_values.vert.hlsl.h"
#include "shaders/hinc/matrix_scalar_vector.vert.hlsl.h"

/* ----------------------------------------------------------------------- */
/* Minimal, self-contained SPIR-V parser.                                   */
/*                                                                          */
/* Only the subset needed to inspect struct member layout is implemented.   */
/* Numeric constants come from the SPIR-V specification, whose binary      */
/* interface is stable, so no extra headers or libraries are required.      */
/* ----------------------------------------------------------------------- */

#define SPV_MAGIC_NUMBER 0x07230203u

/* Opcodes used by the layout inspection. */
#define SPV_OP_NAME                  5
#define SPV_OP_MEMBER_NAME           6
#define SPV_OP_TYPE_FLOAT           22
#define SPV_OP_TYPE_VECTOR          23
#define SPV_OP_TYPE_MATRIX          24
#define SPV_OP_TYPE_ARRAY           28
#define SPV_OP_TYPE_RUNTIME_ARRAY   29
#define SPV_OP_TYPE_STRUCT          30
#define SPV_OP_DECORATE             71
#define SPV_OP_MEMBER_DECORATE      72
#define SPV_OP_CONSTANT             43
#define SPV_OP_TRANSPOSE            84

/* Decorations applied to struct members. */
#define SPV_DECORATION_ROW_MAJOR      4
#define SPV_DECORATION_COL_MAJOR      5
#define SPV_DECORATION_ARRAY_STRIDE   6
#define SPV_DECORATION_MATRIX_STRIDE  7
#define SPV_DECORATION_OFFSET        35
#define SPV_DECORATION_BINDING       33
#define SPV_DECORATION_DESCRIPTOR_SET 34

typedef struct SpvInstruction
{
    Uint32 op;
    const Uint32 *operands;   /* does not include the leading word-count/op word */
    Uint32 operand_count;
} SpvInstruction;

typedef struct SpvModule
{
    const Uint32 *words;
    size_t word_count;
    Uint32 id_bound;
} SpvModule;

/*
 * A compact description of one SPIR-V type that the layout tests need to
 * distinguish. Scalars, vectors and matrices record their component counts.
 */
typedef enum SpvTypeKind
{
    SPV_TYPE_OTHER,
    SPV_TYPE_SCALAR,
    SPV_TYPE_VECTOR,
    SPV_TYPE_MATRIX,
    SPV_TYPE_ARRAY
} SpvTypeKind;

typedef struct SpvTypeInfo
{
    SpvTypeKind kind;
    Uint32 component_count;   /* matrix columns / vector components        */
    Uint32 row_count;         /* matrix rows; 1 for vectors/scalars        */
    Uint32 element_type;      /* type id of the array/matrix element       */
} SpvTypeInfo;

#define SPV_MAX_TYPES 256
#define SPV_MAX_MEMBERS 32

typedef struct SpvMemberLayout
{
    Uint32 offset;
    Uint32 matrix_stride;     /* 0 when the member is not a matrix         */
    Uint32 array_stride;      /* 0 when the member is not an array         */
    Uint32 array_type_id;     /* SPIR-V id of an enclosing array type      */
    bool is_row_major;        /* RowMajor decoration present on the member */
    bool is_matrix;
    bool is_matrix_array;
    Uint32 matrix_columns;
    Uint32 matrix_rows;
    bool has_offset;
} SpvMemberLayout;

typedef struct SpvStructLayout
{
    Uint32 type_id;
    Uint32 member_count;
    SpvMemberLayout members[SPV_MAX_MEMBERS];
} SpvStructLayout;

static bool spv_init_module(SpvModule *module, const void *bytecode, size_t bytecode_size)
{
    const Uint32 *words = (const Uint32 *) bytecode;
    size_t word_count = bytecode_size / sizeof(Uint32);

    SDL_zero(*module);
    if (bytecode == NULL || bytecode_size < (5 * sizeof(Uint32)) ||
        (bytecode_size % sizeof(Uint32)) != 0) {
        return false;
    }
    if (words[0] != SPV_MAGIC_NUMBER) {
        return false;
    }

    module->words = words;
    module->word_count = word_count;
    module->id_bound = words[3];
    if (module->id_bound >= SPV_MAX_TYPES) {
        return false;
    }
    return true;
}

static bool spv_next_instruction(const SpvModule *module, size_t *cursor, SpvInstruction *instruction)
{
    Uint32 header;
    Uint32 word_count;

    if (*cursor >= module->word_count) {
        return false;
    }

    header = module->words[*cursor];
    word_count = header >> 16;
    if (word_count < 1 || (*cursor + word_count) > module->word_count) {
        return false;
    }

    instruction->op = header & 0xFFFFu;
    instruction->operand_count = word_count - 1;
    instruction->operands = &module->words[*cursor + 1];
    *cursor += word_count;
    return true;
}

/* Build the scalar/vector/matrix/array type table for a module. */
static void spv_collect_types(const SpvModule *module, SpvTypeInfo types[SPV_MAX_TYPES])
{
    size_t cursor = 5; /* skip the 5-word SPIR-V header */
    SpvInstruction instr;

    while (spv_next_instruction(module, &cursor, &instr)) {
        Uint32 result_id;
        SpvTypeInfo *info;

        if (instr.operand_count < 1) {
            continue;
        }
        result_id = instr.operands[0];
        if (result_id >= SPV_MAX_TYPES) {
            continue;
        }
        info = &types[result_id];

        switch (instr.op) {
        case SPV_OP_TYPE_FLOAT:
            info->kind = SPV_TYPE_SCALAR;
            info->component_count = 1;
            info->row_count = 1;
            break;
        case SPV_OP_TYPE_VECTOR:
            if (instr.operand_count >= 3) {
                info->kind = SPV_TYPE_VECTOR;
                info->element_type = instr.operands[1];
                info->component_count = instr.operands[2];
                info->row_count = 1;
            }
            break;
        case SPV_OP_TYPE_MATRIX:
            /* OpTypeMatrix <result id> <column type id> <column count> */
            if (instr.operand_count >= 3) {
                Uint32 column_type = instr.operands[1];
                info->kind = SPV_TYPE_MATRIX;
                info->element_type = column_type;
                info->component_count = instr.operands[2];
                info->row_count = (column_type < SPV_MAX_TYPES &&
                                   types[column_type].kind == SPV_TYPE_VECTOR)
                                  ? types[column_type].component_count : 0;
            }
            break;
        case SPV_OP_TYPE_ARRAY:
        case SPV_OP_TYPE_RUNTIME_ARRAY:
            if (instr.operand_count >= 2) {
                info->kind = SPV_TYPE_ARRAY;
                info->element_type = instr.operands[1];
            }
            break;
        default:
            break;
        }
    }
}

/*
 * Resolve a struct member type id to its matrix shape. Returns true when the
 * member is a matrix, or an array whose element is a matrix. The SPIR-V id of
 * an enclosing array type is reported so its (globally decorated) stride can
 * be linked back to the member.
 */
static bool spv_resolve_matrix_member(const SpvTypeInfo types[SPV_MAX_TYPES], Uint32 type_id,
                                      bool *is_array, Uint32 *columns, Uint32 *rows,
                                      Uint32 *array_type_id)
{
    const SpvTypeInfo *type_info;
    bool wrapped_in_array = false;

    *is_array = false;
    *columns = 0;
    *rows = 0;
    *array_type_id = 0;

    if (type_id >= SPV_MAX_TYPES) {
        return false;
    }
    type_info = &types[type_id];

    if (type_info->kind == SPV_TYPE_ARRAY) {
        wrapped_in_array = true;
        *array_type_id = type_id;
        if (type_info->element_type >= SPV_MAX_TYPES) {
            return false;
        }
        type_info = &types[type_info->element_type];
    }

    if (type_info->kind != SPV_TYPE_MATRIX) {
        return false;
    }

    *is_array = wrapped_in_array;
    *columns = type_info->component_count;
    *rows = type_info->row_count;
    return true;
}

/*
 * Locate the Block-decorated struct that backs a uniform/storage buffer and
 * decode every member's layout contract. At most one such struct is expected
 * in the test shaders.
 */
static bool spv_get_buffer_struct_layout(const void *bytecode, size_t bytecode_size,
                                         SpvStructLayout *out_layout)
{
    SpvModule module;
    SpvTypeInfo types[SPV_MAX_TYPES];
    SpvInstruction instr;
    size_t cursor;
    Uint32 struct_id = 0;
    Uint32 i;

    SDL_zero(types);
    SDL_zero(*out_layout);

    if (!spv_init_module(&module, bytecode, bytecode_size)) {
        return false;
    }
    spv_collect_types(&module, types);

    /* First pass: find the struct id carrying the Block decoration. */
    cursor = 5;
    while (spv_next_instruction(&module, &cursor, &instr)) {
        if (instr.op == SPV_OP_DECORATE && instr.operand_count >= 2 &&
            instr.operands[1] == 2 /* Block */) {
            struct_id = instr.operands[0];
            break;
        }
    }
    if (struct_id == 0) {
        return false;
    }

    /* Second pass: read the struct declaration to get member type ids. */
    cursor = 5;
    while (spv_next_instruction(&module, &cursor, &instr)) {
        if (instr.op == SPV_OP_TYPE_STRUCT && instr.operand_count >= 1 &&
            instr.operands[0] == struct_id) {
            out_layout->type_id = struct_id;
            out_layout->member_count = instr.operand_count - 1;
            if (out_layout->member_count > SPV_MAX_MEMBERS) {
                return false;
            }
            for (i = 0; i < out_layout->member_count; i++) {
                bool is_array = false;
                Uint32 columns = 0;
                Uint32 rows = 0;
                Uint32 array_type_id = 0;
                Uint32 member_type = instr.operands[1 + i];

                if (spv_resolve_matrix_member(types, member_type, &is_array, &columns,
                                              &rows, &array_type_id)) {
                    out_layout->members[i].is_matrix = !is_array;
                    out_layout->members[i].is_matrix_array = is_array;
                    out_layout->members[i].matrix_columns = columns;
                    out_layout->members[i].matrix_rows = rows;
                    out_layout->members[i].array_type_id = array_type_id;
                }
            }
            break;
        }
    }
    if (out_layout->member_count == 0) {
        return false;
    }

    /* Third pass: apply member decorations and collect global array strides.
       ArrayStride is attached to the array type id, not the struct member. */
    cursor = 5;
    while (spv_next_instruction(&module, &cursor, &instr)) {
        Uint32 member;
        SpvMemberLayout *member_layout;

        if (instr.op == SPV_OP_DECORATE && instr.operand_count >= 3 &&
            instr.operands[1] == SPV_DECORATION_ARRAY_STRIDE) {
            Uint32 target = instr.operands[0];
            for (member = 0; member < out_layout->member_count; member++) {
                if (out_layout->members[member].array_type_id == target) {
                    out_layout->members[member].array_stride = instr.operands[2];
                }
            }
            continue;
        }

        if (instr.op != SPV_OP_MEMBER_DECORATE || instr.operand_count < 3 ||
            instr.operands[0] != struct_id) {
            continue;
        }
        member = instr.operands[1];
        if (member >= out_layout->member_count) {
            continue;
        }
        member_layout = &out_layout->members[member];

        switch (instr.operands[2]) {
        case SPV_DECORATION_OFFSET:
            /* operands: <struct id> <member> Offset <literal offset> */
            member_layout->offset = instr.operands[3];
            member_layout->has_offset = true;
            break;
        case SPV_DECORATION_MATRIX_STRIDE:
            member_layout->matrix_stride = instr.operands[3];
            break;
        case SPV_DECORATION_ROW_MAJOR:
            member_layout->is_row_major = true;
            break;
        default:
            break;
        }
    }

    return true;
}

/* Count occurrences of an opcode across the whole module. */
static Uint32 spv_count_opcodes(const void *bytecode, size_t bytecode_size, Uint32 target_op)
{
    SpvModule module;
    SpvInstruction instr;
    size_t cursor = 5;
    Uint32 count = 0;

    if (!spv_init_module(&module, bytecode, bytecode_size)) {
        return 0;
    }
    while (spv_next_instruction(&module, &cursor, &instr)) {
        if (instr.op == target_op) {
            count++;
        }
    }
    return count;
}

/*
 * Collect every 32-bit float produced by OpConstant. Constant-folded matrix
 * arithmetic ends up here, so these values are the observable numeric
 * contract of a shader's matrix math.
 */
static size_t spv_collect_float_constants(const void *bytecode, size_t bytecode_size,
                                          float *out_values, size_t max_values)
{
    SpvModule module;
    SpvInstruction instr;
    size_t cursor = 5;
    size_t count = 0;
    SpvTypeInfo types[SPV_MAX_TYPES];

    SDL_zero(types);
    if (!spv_init_module(&module, bytecode, bytecode_size)) {
        return 0;
    }
    spv_collect_types(&module, types);

    while (spv_next_instruction(&module, &cursor, &instr)) {
        Uint32 type_id;
        union {
            Uint32 u;
            float f;
        } pun;

        if (instr.op != SPV_OP_CONSTANT || instr.operand_count != 3) {
            continue;
        }
        type_id = instr.operands[0];
        if (type_id >= SPV_MAX_TYPES || types[type_id].kind != SPV_TYPE_SCALAR) {
            continue;
        }
        if (count >= max_values) {
            break;
        }
        pun.u = instr.operands[2];
        out_values[count++] = pun.f;
    }
    return count;
}

/* ----------------------------------------------------------------------- */
/* Compilation helpers shared by every matrix test case.                    */
/* ----------------------------------------------------------------------- */

static void *compile_hlsl_spirv(const char *source, size_t *out_size)
{
    SDL_ShaderCross_HLSL_Info info;

    SDL_zero(info);
    info.source = source;
    info.entrypoint = "main";
    info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;

    return SDL_ShaderCross_CompileSPIRVFromHLSL(&info, out_size);
}

static char *transpile_spirv(const void *bytecode, size_t bytecode_size, bool msl)
{
    SDL_ShaderCross_SPIRV_Info info;

    SDL_zero(info);
    info.bytecode = (const Uint8 *) bytecode;
    info.bytecode_size = bytecode_size;
    info.entrypoint = "main";
    info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;

    if (msl) {
        return (char *) SDL_ShaderCross_TranspileMSLFromSPIRV(&info);
    }
    return (char *) SDL_ShaderCross_TranspileHLSLFromSPIRV(&info);
}

/* Substring check that records a proper SDLTest assertion on failure. */
static bool source_contains(const char *source, const char *needle, const char *label)
{
    bool found = source != NULL && needle != NULL && SDL_strstr(source, needle) != NULL;
    SDLTest_AssertCheck(found, "Generated source for '%s' should contain '%s'", label, needle);
    return found;
}

static bool floats_equivalent(float a, float b)
{
    /* All expected values are small integers folded exactly, so a tight
       epsilon still rejects any genuine row/column mix-up. */
    return SDL_fabsf(a - b) <= 1e-6f;
}

/* Multiset comparison: numeric values must match even if instruction order
   differs between two independently compiled modules. */
static bool float_multisets_equal(const float *a, size_t count_a,
                                  const float *b, size_t count_b)
{
    bool *consumed;
    size_t i;
    size_t j;
    bool result = true;

    if (count_a != count_b) {
        return false;
    }
    consumed = (bool *) SDL_calloc(count_b, sizeof(bool));
    if (consumed == NULL) {
        return false;
    }

    for (i = 0; i < count_a && result; i++) {
        bool matched = false;
        for (j = 0; j < count_b; j++) {
            if (!consumed[j] && floats_equivalent(a[i], b[j])) {
                consumed[j] = true;
                matched = true;
                break;
            }
        }
        if (!matched) {
            result = false;
        }
    }

    SDL_free(consumed);
    return result;
}

/* ----------------------------------------------------------------------- */
/* Test case 1: resource layout contract (asymmetric matrices, arrays,       */
/* explicit transpose flags and default layout).                            */
/* ----------------------------------------------------------------------- */

static int SDLCALL shadercross_MatrixLayoutContract(void *args)
{
    void *spirv = NULL;
    size_t spirv_size = 0;
    SpvStructLayout layout;
    const SpvMemberLayout *m;

    (void) args;

    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        SDLTest_AssertPass("HLSL -> SPIRV not supported; skipping matrix layout test");
        return TEST_SKIPPED;
    }

    spirv = compile_hlsl_spirv((const char *) matrix_layout_vert_hlsl, &spirv_size);
    SDLTest_AssertCheck(spirv != NULL, "Compile matrix layout shader to SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    SDLTest_AssertCheck(spv_get_buffer_struct_layout(spirv, spirv_size, &layout),
                        "SPIR-V should contain a Block-decorated buffer struct");
    SDLTest_AssertCheck(layout.member_count == 8,
                        "Buffer struct should expose 8 members, got %" SDL_PRIu32, layout.member_count);
    if (layout.member_count != 8) {
        SDL_free(spirv);
        return TEST_ABORTED;
    }

    /* Every member must carry an explicit Offset: the resource layout is a
       hard contract, not backend-defined padding. */
    for (Uint32 i = 0; i < layout.member_count; i++) {
        SDLTest_AssertCheck(layout.members[i].has_offset,
                            "Member %" SDL_PRIu32 " must have an Offset decoration", i);
    }

    /*
     * Member layout assertions. These check the backend-neutral resource
     * contract: member shape, std140 byte offsets and matrix/array strides.
     *
     * The SPIR-V RowMajor/ColMajor *decoration polarity* is intentionally not
     * equated with the HLSL source keyword: DXC emits the storage order that
     * keeps multiplication semantics, which inverts the source keyword for the
     * logical SPIR-V column vectors. What matters is that (a) every matrix
     * carries a definite major-order flag and a 16-byte std140 matrix stride,
     * and (b) the exact same decorations survive a round trip. The source-level
     * keyword preservation is asserted separately against generated HLSL.
     */

    /* Member 0: default column-major 4x4 at offset 0. */
    m = &layout.members[0];
    SDLTest_AssertCheck(m->is_matrix && m->matrix_columns == 4 && m->matrix_rows == 4,
                        "Member 0 should be a 4x4 matrix");
    SDLTest_AssertCheck(m->matrix_stride == 16, "Member 0 matrix stride should be 16, got %" SDL_PRIu32, m->matrix_stride);
    SDLTest_AssertCheck(m->offset == 0, "Member 0 offset should be 0, got %" SDL_PRIu32, m->offset);

    /* Member 1: explicit row-major 4x4 at offset 64. */
    m = &layout.members[1];
    SDLTest_AssertCheck(m->is_matrix && m->matrix_columns == 4 && m->matrix_rows == 4,
                        "Member 1 should be a 4x4 matrix");
    SDLTest_AssertCheck(m->matrix_stride == 16, "Member 1 matrix stride should be 16, got %" SDL_PRIu32, m->matrix_stride);
    SDLTest_AssertCheck(m->offset == 64, "Member 1 offset should be 64, got %" SDL_PRIu32, m->offset);

    /* Member 2: asymmetric 2x3 (2 columns of 3 rows). */
    m = &layout.members[2];
    SDLTest_AssertCheck(m->is_matrix && m->matrix_columns == 2 && m->matrix_rows == 3,
                        "Member 2 should be a 2x3 matrix, got %" SDL_PRIu32 "x%" SDL_PRIu32,
                        m->matrix_columns, m->matrix_rows);
    SDLTest_AssertCheck(m->matrix_stride == 16, "Member 2 matrix stride should be 16, got %" SDL_PRIu32, m->matrix_stride);
    SDLTest_AssertCheck(m->offset == 128, "Member 2 offset should be 128, got %" SDL_PRIu32, m->offset);

    /* Member 3: asymmetric 3x2. */
    m = &layout.members[3];
    SDLTest_AssertCheck(m->is_matrix && m->matrix_columns == 3 && m->matrix_rows == 2,
                        "Member 3 should be a 3x2 matrix, got %" SDL_PRIu32 "x%" SDL_PRIu32,
                        m->matrix_columns, m->matrix_rows);
    SDLTest_AssertCheck(m->matrix_stride == 16, "Member 3 matrix stride should be 16, got %" SDL_PRIu32, m->matrix_stride);
    SDLTest_AssertCheck(m->offset == 160, "Member 3 offset should be 160, got %" SDL_PRIu32, m->offset);

    /* Member 4: default column-major 3x2. */
    m = &layout.members[4];
    SDLTest_AssertCheck(m->is_matrix && m->matrix_columns == 3 && m->matrix_rows == 2,
                        "Member 4 should be a 3x2 matrix, got %" SDL_PRIu32 "x%" SDL_PRIu32,
                        m->matrix_columns, m->matrix_rows);
    SDLTest_AssertCheck(m->offset == 208, "Member 4 offset should be 208, got %" SDL_PRIu32, m->offset);

    /*
     * Major-order decoration polarity. SPIR-V matrices are logical arrays of
     * column vectors, so DXC encodes the storage order that preserves the HLSL
     * multiplication semantics: a source column-major matrix (the HLSL default)
     * carries a RowMajor SPIR-V decoration and vice versa. This inversion is the
     * behavior the converter must keep; matching the source keyword byte-for-byte
     * instead would silently transpose the math. It is asserted per member and
     * re-checked across the round trip below.
     */
    SDLTest_AssertCheck(layout.members[0].is_row_major,
                        "Source column-major colMat maps to SPIR-V RowMajor storage");
    SDLTest_AssertCheck(!layout.members[1].is_row_major,
                        "Source row_major rowMat maps to SPIR-V ColMajor storage");
    SDLTest_AssertCheck(!layout.members[2].is_row_major,
                        "Source row_major 2x3 maps to SPIR-V ColMajor storage");
    SDLTest_AssertCheck(!layout.members[3].is_row_major,
                        "Source row_major 3x2 maps to SPIR-V ColMajor storage");
    SDLTest_AssertCheck(layout.members[4].is_row_major,
                        "Source column-major 3x2 maps to SPIR-V RowMajor storage");
    SDLTest_AssertCheck(!layout.members[5].is_row_major,
                        "Source row_major matrix array maps to SPIR-V ColMajor storage");

    /* Member 5: 2x2 matrix *array* of three elements. Its ArrayStride is a
       global decoration on the array type and must cover one laid-out matrix
       (two 16-byte columns = 32 bytes). */
    m = &layout.members[5];
    SDLTest_AssertCheck(m->is_matrix_array && m->matrix_columns == 2 && m->matrix_rows == 2,
                        "Member 5 should be a 2x2 matrix array");
    SDLTest_AssertCheck(m->array_stride == 32, "Member 5 array stride should be 32, got %" SDL_PRIu32, m->array_stride);
    SDLTest_AssertCheck(m->offset == 240, "Member 5 offset should be 240, got %" SDL_PRIu32, m->offset);

    /* Member 6: plain scalar immediately after the 96-byte (3 * 32) array. */
    m = &layout.members[6];
    SDLTest_AssertCheck(!m->is_matrix && !m->is_matrix_array, "Member 6 should be a scalar");
    SDLTest_AssertCheck(m->offset == 336, "Member 6 scalar offset should be 336, got %" SDL_PRIu32, m->offset);

    /* Member 7: float3 vector keeps its 4-byte packed offset after the scalar. */
    m = &layout.members[7];
    SDLTest_AssertCheck(!m->is_matrix && !m->is_matrix_array, "Member 7 should be a vector");
    SDLTest_AssertCheck(m->offset == 340, "Member 7 vector offset should be 340, got %" SDL_PRIu32, m->offset);

    /* Layout must survive a full HLSL -> SPIR-V -> HLSL -> SPIR-V round trip. */
    {
        char *roundtrip_hlsl = transpile_spirv(spirv, spirv_size, false);
        void *recompiled = NULL;
        size_t recompiled_size = 0;
        SpvStructLayout roundtrip_layout;

        SDLTest_AssertCheck(roundtrip_hlsl != NULL, "Transpile layout shader back to HLSL (%s)", SDL_GetError());
        if (roundtrip_hlsl != NULL) {
            /* Source-level major-order contract: the transpiled HLSL must
               restate both storage orders explicitly so the math is unchanged
               regardless of the receiving backend's default matrix order. */
            source_contains(roundtrip_hlsl, "column_major float4x4",
                            "Round-tripped HLSL restores column-major default matrix");
            source_contains(roundtrip_hlsl, "row_major float4x4",
                            "Round-tripped HLSL restores explicit row-major matrix");
            source_contains(roundtrip_hlsl, "row_major float2x3",
                            "Round-tripped HLSL keeps asymmetric row-major matrices");
            source_contains(roundtrip_hlsl, "row_major float2x2 MatrixLayoutBuf_matArray[3]",
                            "Round-tripped HLSL keeps the row-major matrix array shape");

            recompiled = compile_hlsl_spirv(roundtrip_hlsl, &recompiled_size);
            SDLTest_AssertCheck(recompiled != NULL, "Recompile transpiled HLSL to SPIR-V (%s)", SDL_GetError());
            if (recompiled != NULL &&
                spv_get_buffer_struct_layout(recompiled, recompiled_size, &roundtrip_layout)) {
                bool same = roundtrip_layout.member_count == layout.member_count;
                for (Uint32 i = 0; same && i < layout.member_count; i++) {
                    const SpvMemberLayout *a = &layout.members[i];
                    const SpvMemberLayout *b = &roundtrip_layout.members[i];
                    if (a->offset != b->offset ||
                        a->matrix_stride != b->matrix_stride ||
                        a->array_stride != b->array_stride ||
                        a->is_row_major != b->is_row_major ||
                        a->is_matrix != b->is_matrix ||
                        a->is_matrix_array != b->is_matrix_array ||
                        a->matrix_columns != b->matrix_columns ||
                        a->matrix_rows != b->matrix_rows) {
                        same = false;
                    }
                }
                SDLTest_AssertCheck(same, "Round-tripped SPIR-V must keep the full member layout contract");
            } else {
                SDLTest_AssertCheck(false, "Round-tripped SPIR-V must expose a buffer struct");
            }
            SDL_free(recompiled);
        }
        SDL_free(roundtrip_hlsl);
    }

    SDL_free(spirv);
    return TEST_COMPLETED;
}

/* ----------------------------------------------------------------------- */
/* Test case 2: generated source keeps index order and matrix dimensions.    */
/*                                                                          */
/* Structural substrings only; whitespace/identifier spelling is not pinned. */
/* ----------------------------------------------------------------------- */

static int SDLCALL shadercross_MatrixGeneratedSource(void *args)
{
    void *spirv = NULL;
    size_t spirv_size = 0;
    char *hlsl_source = NULL;
    char *msl_source = NULL;

    (void) args;

    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        SDLTest_AssertPass("HLSL -> SPIRV not supported; skipping generated source test");
        return TEST_SKIPPED;
    }

    spirv = compile_hlsl_spirv((const char *) matrix_layout_vert_hlsl, &spirv_size);
    SDLTest_AssertCheck(spirv != NULL, "Compile layout shader for source generation (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    if (SDL_ShaderCross_GetSPIRVShaderFormats() & SDL_GPU_SHADERFORMAT_MSL) {
        msl_source = transpile_spirv(spirv, spirv_size, true);
        SDLTest_AssertCheck(msl_source != NULL, "Transpile layout shader to MSL (%s)", SDL_GetError());
        if (msl_source != NULL) {
            /* Metal is column-major, so a row-major HLSL matrix is emitted
               with transposed dimensions: 2x3 -> float3x4, 3x2 -> float2x3. */
            source_contains(msl_source, "float4x4", "MSL square matrix");
            source_contains(msl_source, "float3x4", "MSL transposed 2x3 row-major matrix");
            source_contains(msl_source, "float2x3", "MSL transposed 3x2 row-major matrix");
            source_contains(msl_source, "matArray[", "MSL matrix array index order");
            source_contains(msl_source, "scalarMember", "MSL scalar member preserved");
            source_contains(msl_source, "vectorMember", "MSL vector member preserved");
            /* Vector-times-matrix ordering proves multiplication semantics
               survived the major-order swap. */
            source_contains(msl_source, "* MatrixLayoutBuf.rowMat",
                            "MSL row-major multiply uses vector-times-matrix order");
        }
    } else {
        SDLTest_AssertPass("SPIR-V -> MSL not supported; skipping MSL source checks");
    }

    hlsl_source = transpile_spirv(spirv, spirv_size, false);
    SDLTest_AssertCheck(hlsl_source != NULL, "Transpile layout shader to HLSL (%s)", SDL_GetError());
    if (hlsl_source != NULL) {
        /* HLSL keeps the original dimensions but must state the storage order
           explicitly so a backend default cannot silently flip semantics. */
        source_contains(hlsl_source, "row_major", "HLSL explicit row-major storage");
        source_contains(hlsl_source, "column_major", "HLSL explicit column-major storage");
        source_contains(hlsl_source, "float2x3", "HLSL keeps 2x3 dimensions");
        source_contains(hlsl_source, "float3x2", "HLSL keeps 3x2 dimensions");
        source_contains(hlsl_source, "matArray", "HLSL matrix array retained");
        /* mul(matrix, vector) argument order is the multiplication contract. */
        source_contains(hlsl_source, "mul(MatrixLayoutBuf_rowMat,",
                        "HLSL keeps matrix-times-vector mul order");
    }

    SDL_free(msl_source);
    SDL_free(hlsl_source);
    SDL_free(spirv);
    return TEST_COMPLETED;
}

/* ----------------------------------------------------------------------- */
/* Test case 3: explicit transpose survives and keeps element index order.   */
/* ----------------------------------------------------------------------- */

static int SDLCALL shadercross_MatrixExplicitTranspose(void *args)
{
    void *spirv = NULL;
    size_t spirv_size = 0;
    Uint32 transpose_count;
    char *hlsl_source = NULL;
    char *msl_source = NULL;

    (void) args;

    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        SDLTest_AssertPass("HLSL -> SPIRV not supported; skipping transpose test");
        return TEST_SKIPPED;
    }

    spirv = compile_hlsl_spirv((const char *) matrix_transpose_vert_hlsl, &spirv_size);
    SDLTest_AssertCheck(spirv != NULL, "Compile transpose shader to SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    /* Two runtime transpose() calls must remain OpTranspose in SPIR-V. */
    transpose_count = spv_count_opcodes(spirv, spirv_size, SPV_OP_TRANSPOSE);
    SDLTest_AssertCheck(transpose_count == 2,
                        "SPIR-V should contain 2 OpTranspose instructions, got %" SDL_PRIu32,
                        transpose_count);

    hlsl_source = transpile_spirv(spirv, spirv_size, false);
    SDLTest_AssertCheck(hlsl_source != NULL, "Transpile transpose shader to HLSL (%s)", SDL_GetError());
    if (hlsl_source != NULL) {
        source_contains(hlsl_source, "float3x2", "HLSL transpose yields 3x2 results");
        source_contains(hlsl_source, "transpose(", "HLSL keeps explicit transpose calls");
        /* The [0][1] / [1][2] element probes must keep their index order. */
        source_contains(hlsl_source, "TransposeBuf_columnMatrix[0u].y", "HLSL column matrix [0][1] index order");
        source_contains(hlsl_source, "TransposeBuf_rowMatrix[1u].z", "HLSL row matrix [1][2] index order");
    }

    if (SDL_ShaderCross_GetSPIRVShaderFormats() & SDL_GPU_SHADERFORMAT_MSL) {
        msl_source = transpile_spirv(spirv, spirv_size, true);
        SDLTest_AssertCheck(msl_source != NULL, "Transpile transpose shader to MSL (%s)", SDL_GetError());
        if (msl_source != NULL) {
            source_contains(msl_source, "float3x2", "MSL transpose yields 3x2 results");
            /* Row-major source data is represented transposed in Metal, so the
               generated code must still express the explicit transpose. */
            source_contains(msl_source, "transpose(", "MSL keeps explicit transpose calls");
            source_contains(msl_source, "columnMatrix[1u][0u]", "MSL column element index order");
            source_contains(msl_source, "rowMatrix[1u].z", "MSL row element index order");
        }
    } else {
        SDLTest_AssertPass("SPIR-V -> MSL not supported; skipping MSL transpose checks");
    }

    SDL_free(msl_source);
    SDL_free(hlsl_source);
    SDL_free(spirv);
    return TEST_COMPLETED;
}

/* ----------------------------------------------------------------------- */
/* Test case 4: numeric matrix values are identical across backends.         */
/* ----------------------------------------------------------------------- */

#define SPV_MAX_CONSTANTS 64

static int SDLCALL shadercross_MatrixValuesAcrossBackends(void *args)
{
    void *spirv = NULL;
    size_t spirv_size = 0;
    float direct_constants[SPV_MAX_CONSTANTS];
    size_t direct_count;
    static const float expected_values[4] = { 6.0f, 15.0f, 21.0f, 12.0f };
    char *hlsl_source = NULL;
    char *msl_source = NULL;

    (void) args;

    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        SDLTest_AssertPass("HLSL -> SPIRV not supported; skipping matrix value test");
        return TEST_SKIPPED;
    }

    spirv = compile_hlsl_spirv((const char *) matrix_values_vert_hlsl, &spirv_size);
    SDLTest_AssertCheck(spirv != NULL, "Compile matrix value shader to SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    /* The folded math contract: every expected value must appear as a
       constant, independent of the order DXC emits them in. */
    direct_count = spv_collect_float_constants(spirv, spirv_size,
                                               direct_constants, SPV_MAX_CONSTANTS);
    SDLTest_AssertCheck(direct_count >= 4,
                        "Folded shader should expose at least 4 float constants, got %" SDL_PRIu32,
                        (Uint32) direct_count);
    for (size_t i = 0; i < SDL_arraysize(expected_values); i++) {
        bool present = false;
        for (size_t j = 0; j < direct_count; j++) {
            if (floats_equivalent(direct_constants[j], expected_values[i])) {
                present = true;
                break;
            }
        }
        SDLTest_AssertCheck(present, "SPIR-V constants should include the folded value %.1f",
                            expected_values[i]);
    }

    /* After transpiling to HLSL and recompiling, the same numeric multiset
       must come back. This is the cross-backend matrix value contract. */
    hlsl_source = transpile_spirv(spirv, spirv_size, false);
    SDLTest_AssertCheck(hlsl_source != NULL, "Transpile value shader to HLSL (%s)", SDL_GetError());
    if (hlsl_source != NULL) {
        void *recompiled = NULL;
        size_t recompiled_size = 0;
        float roundtrip_constants[SPV_MAX_CONSTANTS];
        size_t roundtrip_count;

        recompiled = compile_hlsl_spirv(hlsl_source, &recompiled_size);
        SDLTest_AssertCheck(recompiled != NULL, "Recompile transpiled value shader to SPIR-V (%s)",
                            SDL_GetError());
        if (recompiled != NULL) {
            roundtrip_count = spv_collect_float_constants(recompiled, recompiled_size,
                                                          roundtrip_constants, SPV_MAX_CONSTANTS);
            SDLTest_AssertCheck(
                float_multisets_equal(direct_constants, direct_count,
                                      roundtrip_constants, roundtrip_count),
                "Round-tripped matrix constants must match as a value multiset");
        }
        SDL_free(recompiled);

        /* The transpiled HLSL must carry the literal folded vector. */
        source_contains(hlsl_source, "float4(6.0f, 15.0f, 21.0f, 12.0f)",
                        "HLSL folded matrix result");
    }

    if (SDL_ShaderCross_GetSPIRVShaderFormats() & SDL_GPU_SHADERFORMAT_MSL) {
        msl_source = transpile_spirv(spirv, spirv_size, true);
        SDLTest_AssertCheck(msl_source != NULL, "Transpile value shader to MSL (%s)", SDL_GetError());
        if (msl_source != NULL) {
            /* MSL uses a different float spelling but the same four numbers. */
            source_contains(msl_source, "float4(6.0, 15.0, 21.0, 12.0)",
                            "MSL folded matrix result");
        }
    } else {
        SDLTest_AssertPass("SPIR-V -> MSL not supported; skipping MSL value checks");
    }

    SDL_free(msl_source);
    SDL_free(hlsl_source);
    SDL_free(spirv);
    return TEST_COMPLETED;
}

/* ----------------------------------------------------------------------- */
/* Test case 5: scalar and vector conversion is unaffected by matrix work.   */
/* ----------------------------------------------------------------------- */

static int SDLCALL shadercross_ScalarVectorLayoutUnchanged(void *args)
{
    void *spirv = NULL;
    size_t spirv_size = 0;
    SpvStructLayout layout;

    (void) args;

    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        SDLTest_AssertPass("HLSL -> SPIRV not supported; skipping scalar/vector test");
        return TEST_SKIPPED;
    }

    spirv = compile_hlsl_spirv((const char *) matrix_scalar_vector_vert_hlsl, &spirv_size);
    SDLTest_AssertCheck(spirv != NULL, "Compile scalar/vector shader to SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    SDLTest_AssertCheck(spv_get_buffer_struct_layout(spirv, spirv_size, &layout),
                        "Scalar/vector shader should expose a buffer struct");
    SDLTest_AssertCheck(layout.member_count == 6,
                        "Scalar/vector struct should have 6 members, got %" SDL_PRIu32,
                        layout.member_count);
    if (layout.member_count == 6) {
        /* scalarA at 0, float2 at 4, the row-major 2x2 matrix at 16 with a
           16-byte stride, float4 at 48, scalarB at 64, int at 68. The source
           row_major keyword is verified on generated HLSL below rather than
           equated with SPIR-V's internal decoration polarity. */
        SDLTest_AssertCheck(!layout.members[0].is_matrix && layout.members[0].offset == 0,
                            "scalarA should stay a scalar at offset 0");
        SDLTest_AssertCheck(!layout.members[1].is_matrix && layout.members[1].offset == 4,
                            "float2 member should stay a vector at offset 4");
        SDLTest_AssertCheck(layout.members[2].is_matrix &&
                            layout.members[2].matrix_columns == 2 &&
                            layout.members[2].matrix_rows == 2 &&
                            layout.members[2].offset == 16 &&
                            layout.members[2].matrix_stride == 16,
                            "Interleaved 2x2 matrix keeps offset 16 and a 16-byte stride");
        SDLTest_AssertCheck(!layout.members[3].is_matrix && layout.members[3].offset == 48,
                            "float4 member should stay a vector at offset 48");
        SDLTest_AssertCheck(!layout.members[4].is_matrix && layout.members[4].offset == 64,
                            "scalarB should stay a scalar at offset 64");
        SDLTest_AssertCheck(!layout.members[5].is_matrix && layout.members[5].offset == 68,
                            "integer member should stay a scalar at offset 68");
    }

    /* Scalar/vector source survives transpilation on both text backends. */
    {
        char *hlsl_source = transpile_spirv(spirv, spirv_size, false);
        SDLTest_AssertCheck(hlsl_source != NULL, "Transpile scalar/vector shader to HLSL (%s)",
                            SDL_GetError());
        if (hlsl_source != NULL) {
            source_contains(hlsl_source, "scalarA", "HLSL scalarA retained");
            source_contains(hlsl_source, "vector4Member", "HLSL vector4Member retained");
            source_contains(hlsl_source, "integerMember", "HLSL integerMember retained");
            source_contains(hlsl_source, "row_major float2x2", "HLSL interleaved matrix stays row-major");
        }
        SDL_free(hlsl_source);
    }

    if (SDL_ShaderCross_GetSPIRVShaderFormats() & SDL_GPU_SHADERFORMAT_MSL) {
        char *msl_source = transpile_spirv(spirv, spirv_size, true);
        SDLTest_AssertCheck(msl_source != NULL, "Transpile scalar/vector shader to MSL (%s)",
                            SDL_GetError());
        if (msl_source != NULL) {
            source_contains(msl_source, "scalarA", "MSL scalarA retained");
            source_contains(msl_source, "vector4Member", "MSL vector4Member retained");
            source_contains(msl_source, "integerMember", "MSL integerMember retained");
        }
        SDL_free(msl_source);
    } else {
        SDLTest_AssertPass("SPIR-V -> MSL not supported; skipping MSL scalar/vector checks");
    }

    SDL_free(spirv);
    return TEST_COMPLETED;
}

/* ----------------------------------------------------------------------- */
/* Test registration.                                                        */
/* ----------------------------------------------------------------------- */

static const SDLTest_TestCaseReference matrixLayoutContract = {
    shadercross_MatrixLayoutContract, "shadercross_MatrixLayoutContract",
    "Row/column-major resource layout contract for asymmetric matrices and arrays", TEST_ENABLED
};

static const SDLTest_TestCaseReference matrixGeneratedSource = {
    shadercross_MatrixGeneratedSource, "shadercross_MatrixGeneratedSource",
    "Generated source keeps matrix dimensions and index order", TEST_ENABLED
};

static const SDLTest_TestCaseReference matrixExplicitTranspose = {
    shadercross_MatrixExplicitTranspose, "shadercross_MatrixExplicitTranspose",
    "Explicit transpose and element index order across backends", TEST_ENABLED
};

static const SDLTest_TestCaseReference matrixValuesAcrossBackends = {
    shadercross_MatrixValuesAcrossBackends, "shadercross_MatrixValuesAcrossBackends",
    "Matrix multiplication values are identical across backends", TEST_ENABLED
};

static const SDLTest_TestCaseReference scalarVectorLayoutUnchanged = {
    shadercross_ScalarVectorLayoutUnchanged, "shadercross_ScalarVectorLayoutUnchanged",
    "Scalar and vector conversion is unaffected by matrix layout", TEST_ENABLED
};

static const SDLTest_TestCaseReference *matrixTests[] = {
    &matrixLayoutContract,
    &matrixGeneratedSource,
    &matrixExplicitTranspose,
    &matrixValuesAcrossBackends,
    &scalarVectorLayoutUnchanged,
    NULL
};

static void SDLCALL setup_matrix_tests(void **args)
{
    bool result;
    (void) args;
    SDL_ClearError();
    result = SDL_ShaderCross_Init();
    SDLTest_AssertCheck(result, "SDL_ShaderCross_Init() succeeded (%s)", SDL_GetError());
    SDL_ClearError();
}

static void SDLCALL teardown_matrix_tests(void *args)
{
    (void) args;
    SDL_ShaderCross_Quit();
}

static SDLTest_TestSuiteReference matrixTestSuite = {
    "SDL_shadercross_matrix",
    setup_matrix_tests,
    matrixTests,
    teardown_matrix_tests
};

SDLTest_TestSuiteReference *shadercrossGetMatrixTestSuite(void)
{
    return &matrixTestSuite;
}
