/*
  Simple DirectMedia Layer Shader Cross Compiler
  Copyright (C) 2024 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/

#include <SDL3_shadercross/SDL_shadercross.h>
#include <SDL3/SDL_log.h>

#include <stdarg.h>

#include <spirv_cross_c.h>

/* Backend layout rules for push constant interface ranges. */
typedef struct PushConstantRules
{
    Uint32 range_alignment;  /* Fixed range size boundary for linear layouts (Vulkan = 4). */
    Uint32 max_size;         /* Maximum allowed range size in bytes. */
    bool row_packing;        /* True for HLSL cbuffer 16-byte register rows. */
    Uint32 row_bytes;        /* Cbuffer row size in bytes (HLSL = 16). */
    Uint32 slot_bytes;       /* Component slot size in bytes (HLSL = 4). */
} PushConstantRules;

static const PushConstantRules push_constant_rules[SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL + 1] = {
    /* Vulkan: VkPushConstantRange offset/size must be multiples of 4 and the
       Vulkan 1.0 specification guarantees maxPushConstantsSize >= 128. */
    [SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN] = { 4, SDL_SHADERCROSS_PUSHCONSTANT_VULKAN_MAX_SIZE, false, 0, 0 },
    /* Metal: the block is lowered to a constant buffer struct. Metal/SIMD
       alignment uses 16-byte boundaries for float4 and matrices; the
       calculator enforces a conservative small-constant bound. */
    [SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL]  = { 16, SDL_SHADERCROSS_PUSHCONSTANT_METAL_MAX_SIZE, false, 0, 0 },
    /* HLSL: cbuffer members are packed into 16-byte rows of four 32-bit
       registers; a constant buffer holds at most 4096 registers. */
    [SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL]   = { 16, SDL_SHADERCROSS_PUSHCONSTANT_HLSL_MAX_SIZE, true, 16, 4 }
};

static const char *PushConstant_BackendName(SDL_ShaderCross_PushConstantBackend backend)
{
    switch (backend) {
    case SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN:
        return "Vulkan";
    case SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL:
        return "Metal";
    case SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL:
        return "HLSL";
    default:
        return "unknown";
    }
}

static const PushConstantRules *PushConstant_GetRules(SDL_ShaderCross_PushConstantBackend backend)
{
    if ((int)backend < 0 || backend > SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL) {
        return NULL;
    }
    return &push_constant_rules[backend];
}

static bool PushConstant_IsPowerOfTwo(Uint32 value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

/* Round value up to a multiple of alignment, which must be a power of two.
   Returns false on overflow. */
static bool PushConstant_AlignUp(Uint32 value, Uint32 alignment, Uint32 *result)
{
    Uint64 rounded;
    if (!PushConstant_IsPowerOfTwo(alignment)) {
        return false;
    }
    rounded = ((Uint64)value + alignment - 1) & ~(Uint64)(alignment - 1);
    if (rounded > 0xFFFFFFFFu) {
        return false;
    }
    *result = (Uint32)rounded;
    return true;
}

static void PushConstant_SetError(SDL_ShaderCross_PushConstantLayout *layout,
                                  SDL_ShaderCross_PushConstantLayoutStatus status,
                                  const char *fmt, ...)
{
    va_list args;
    layout->status = status;
    va_start(args, fmt);
    SDL_vsnprintf(layout->error, sizeof(layout->error), fmt, args);
    va_end(args);
    layout->error[sizeof(layout->error) - 1] = '\0';
    SDL_SetError("%s", layout->error);
}

/* Derive the concrete size and alignment of one member from its type
   description when the caller did not provide explicit values. */
static SDL_ShaderCross_PushConstantLayoutStatus
PushConstant_ResolveMember(const SDL_ShaderCross_PushConstantMember *member,
                           Uint32 *out_size,
                           Uint32 *out_alignment,
                           SDL_ShaderCross_PushConstantLayout *layout)
{
    Uint32 size = member->size;
    Uint32 alignment = member->alignment;
    Uint32 vector_count;
    Uint32 column_count;
    Uint64 derived_size;
    Uint64 natural_alignment;

    if (member->element_size > 8 || member->element_size == 0) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
            "Push constant member '%s' has an invalid component size %u",
            member->name != NULL ? member->name : "<unnamed>", member->element_size);
        return layout->status;
    }

    vector_count = member->vector_size != 0 ? member->vector_size : 1;
    column_count = member->columns != 0 ? member->columns : 1;
    if (vector_count > 4 || column_count > 4) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
            "Push constant member '%s' has an unsupported vector/matrix shape (%ux%u)",
            member->name != NULL ? member->name : "<unnamed>", vector_count, column_count);
        return layout->status;
    }

    if (size == 0) {
        derived_size = (Uint64)member->element_size * vector_count * column_count;
        if (derived_size == 0 || derived_size > 0xFFFFFFFFu) {
            PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
                "Push constant member '%s' size overflows 32-bit range",
                member->name != NULL ? member->name : "<unnamed>");
            return layout->status;
        }
        size = (Uint32)derived_size;
    } else if (size > 0xFFFFFu) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
            "Push constant member '%s' size %u is implausibly large",
            member->name != NULL ? member->name : "<unnamed>", size);
        return layout->status;
    }

    if (alignment == 0) {
        /* The alignment of a vector is its component size times its component
           count, rounded up to a power of two (float3 aligns to 16). Matrices
           share the alignment of their column vector. */
        natural_alignment = (Uint64)member->element_size * vector_count;
        alignment = 1;
        while ((Uint64)alignment < natural_alignment && alignment < 256) {
            alignment <<= 1;
        }
        if ((Uint64)alignment < natural_alignment) {
            alignment = 256;
        }
    } else if (!PushConstant_IsPowerOfTwo(alignment) || alignment > 256) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
            "Push constant member '%s' has an invalid alignment %u (must be a power of two <= 256)",
            member->name != NULL ? member->name : "<unnamed>", alignment);
        return layout->status;
    }

    *out_size = size;
    *out_alignment = alignment;
    return SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
}

/* Linear alignment-aware placement used by the Vulkan and Metal rules. */
static SDL_ShaderCross_PushConstantLayoutStatus
PushConstant_ComputeLinear(SDL_ShaderCross_PushConstantBackend backend,
                           const SDL_ShaderCross_PushConstantMember *members,
                           Uint32 num_members,
                           SDL_ShaderCross_PushConstantMemberLayout *out_members,
                           SDL_ShaderCross_PushConstantLayout *layout)
{
    const PushConstantRules *rules = PushConstant_GetRules(backend);
    Uint32 cursor = 0;
    Uint32 max_alignment = 1;
    Uint32 i;

    for (i = 0; i < num_members; i += 1) {
        Uint32 size, alignment, offset;
        SDL_ShaderCross_PushConstantLayoutStatus status;

        status = PushConstant_ResolveMember(&members[i], &size, &alignment, layout);
        if (status != SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK) {
            return status;
        }

        if (!PushConstant_AlignUp(cursor, alignment, &offset)) {
            PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
                "Push constant layout offset overflow at member '%s'",
                members[i].name != NULL ? members[i].name : "<unnamed>");
            return layout->status;
        }
        if ((Uint64)offset + size > 0xFFFFFFFFu) {
            PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
                "Push constant layout size overflow at member '%s'",
                members[i].name != NULL ? members[i].name : "<unnamed>");
            return layout->status;
        }

        out_members[i].name = members[i].name;
        out_members[i].offset = offset;
        out_members[i].size = size;
        out_members[i].alignment = alignment;

        cursor = offset + size;
        if (alignment > max_alignment) {
            max_alignment = alignment;
        }
    }

    /* Vulkan ranges are rounded to the fixed 4-byte range boundary. Metal
       struct sizes are rounded to the struct's own alignment (the largest
       member alignment). */
    if (backend == SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN) {
        layout->range_alignment = rules->range_alignment;
    } else {
        layout->range_alignment = max_alignment;
    }

    if (num_members == 0) {
        layout->range_offset = 0;
        layout->range_size = 0;
        layout->range_alignment = rules->range_alignment;
        return SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
    }

    if (!PushConstant_AlignUp(cursor, layout->range_alignment, &layout->range_size)) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
            "Push constant range size overflow");
        return layout->status;
    }
    return SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
}

/* HLSL cbuffer packing into 16-byte rows of four 32-bit slots. */
static SDL_ShaderCross_PushConstantLayoutStatus
PushConstant_ComputeHLSL(const SDL_ShaderCross_PushConstantMember *members,
                          Uint32 num_members,
                          SDL_ShaderCross_PushConstantMemberLayout *out_members,
                          SDL_ShaderCross_PushConstantLayout *layout)
{
    const PushConstantRules *rules = &push_constant_rules[SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL];
    Uint32 row = 0;
    Uint32 column = 0; /* consumed 4-byte slots in the current row, 0..4 */
    Uint32 max_end = 0;
    Uint32 i;

    for (i = 0; i < num_members; i += 1) {
        Uint32 size, alignment, offset;
        Uint32 slot_count;
        SDL_ShaderCross_PushConstantLayoutStatus status;
        bool row_aligned_member;

        status = PushConstant_ResolveMember(&members[i], &size, &alignment, layout);
        if (status != SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK) {
            return status;
        }

        slot_count = (size + rules->slot_bytes - 1) / rules->slot_bytes;
        if (slot_count == 0) {
            slot_count = 1;
        }
        if (slot_count > 4 && (slot_count % 4) != 0) {
            /* A matrix or wide member spans whole rows; round its slot count
               up to a multiple of four. */
            slot_count = (slot_count + 3) & ~3u;
        }

        /* Matrices and explicitly 16-byte-aligned members start on a row
           boundary. Ordinary vectors (including a derived float3 alignment)
           pack component-wise into the remaining slots. */
        row_aligned_member = (members[i].columns > 1) ||
            (members[i].alignment != 0 && alignment >= rules->row_bytes);
        if (row_aligned_member && column != 0) {
            row += 1;
            column = 0;
        } else if (!row_aligned_member && column + slot_count > 4) {
            row += 1;
            column = 0;
        }

        offset = row * rules->row_bytes + column * rules->slot_bytes;
        if ((Uint64)offset + size > 0xFFFFFFFFu) {
            PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
                "Push constant layout size overflow at member '%s'",
                members[i].name != NULL ? members[i].name : "<unnamed>");
            return layout->status;
        }

        out_members[i].name = members[i].name;
        out_members[i].offset = offset;
        out_members[i].size = size;
        out_members[i].alignment = alignment;

        if (offset + size > max_end) {
            max_end = offset + size;
        }

        column += slot_count;
        while (column >= 4) {
            column -= 4;
            row += 1;
        }
    }

    layout->range_offset = 0;
    layout->range_alignment = rules->row_bytes;
    if (num_members == 0 || max_end == 0) {
        layout->range_size = 0;
        return SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
    }

    /* A cbuffer occupies whole 16-byte register rows. */
    if (!PushConstant_AlignUp(max_end, rules->row_bytes, &layout->range_size)) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
            "Push constant range size overflow");
        return layout->status;
    }
    return SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
}

static SDL_ShaderCross_PushConstantLayoutStatus
PushConstant_Compute(SDL_ShaderCross_PushConstantBackend backend,
                     const SDL_ShaderCross_PushConstantMember *members,
                     Uint32 num_members,
                     SDL_ShaderCross_PushConstantMemberLayout *out_members,
                     SDL_ShaderCross_PushConstantLayout *layout)
{
    const PushConstantRules *rules = PushConstant_GetRules(backend);
    SDL_ShaderCross_PushConstantLayoutStatus status;

    SDL_zero(*layout);
    layout->backend = backend;
    layout->members = out_members;
    layout->num_members = num_members;

    if (rules == NULL) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
            "Unknown push constant backend %d", (int)backend);
        return layout->status;
    }
    layout->max_size = rules->max_size;

    if (num_members > 0 && members == NULL) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
            "Push constant member array is NULL but num_members is %u", num_members);
        return layout->status;
    }

    if (num_members > 4096) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
            "Too many push constant members (%u); maximum is 4096", num_members);
        return layout->status;
    }

    if (rules->row_packing) {
        status = PushConstant_ComputeHLSL(members, num_members, out_members, layout);
    } else {
        status = PushConstant_ComputeLinear(backend, members, num_members, out_members, layout);
    }
    if (status != SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK) {
        return status;
    }

    /* The generated interface range must not cross the backend limit. We keep
       the computed layout and return a diagnosable failure result instead of
       truncating the range (which would leave boundary members uncovered). */
    if (layout->range_size > rules->max_size) {
        PushConstant_SetError(layout, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_TOO_LARGE,
            "Push constant block is %u bytes but the %s backend limit is %u bytes; "
            "the range would not fit and boundary members would read out of bounds",
            layout->range_size, PushConstant_BackendName(backend), rules->max_size);
        return layout->status;
    }

    layout->status = SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
    layout->error[0] = '\0';
    SDL_ClearError();
    return SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
}

Uint32 SDL_ShaderCross_GetPushConstantMaxSize(SDL_ShaderCross_PushConstantBackend backend)
{
    const PushConstantRules *rules = PushConstant_GetRules(backend);
    return rules != NULL ? rules->max_size : 0;
}

SDL_ShaderCross_PushConstantLayout *
SDL_ShaderCross_CalculatePushConstantLayout(
    SDL_ShaderCross_PushConstantBackend backend,
    const SDL_ShaderCross_PushConstantMember *members,
    Uint32 num_members)
{
    SDL_ShaderCross_PushConstantLayout *result;
    SDL_ShaderCross_PushConstantMemberLayout *member_layouts;
    size_t allocation_size;

    allocation_size = sizeof(*result) + (size_t)num_members * sizeof(*member_layouts);
    result = (SDL_ShaderCross_PushConstantLayout *)SDL_calloc(1, allocation_size);
    if (result == NULL) {
        SDL_OutOfMemory();
        return NULL;
    }
    member_layouts = (SDL_ShaderCross_PushConstantMemberLayout *)(result + 1);

    PushConstant_Compute(backend, members, num_members, member_layouts, result);

    /* On failure the result still carries the diagnostic and partial layout;
       SDL_Error has already been set by PushConstant_SetError. */
    return result;
}

void SDL_ShaderCross_FreePushConstantLayout(SDL_ShaderCross_PushConstantLayout *layout)
{
    SDL_free(layout);
}

/* ---- SPIR-V reflection ------------------------------------------------- */

SDL_ShaderCross_PushConstantLayout *
SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
    const Uint8 *bytecode,
    size_t bytecode_size,
    SDL_ShaderCross_PushConstantBackend backend)
{
    spvc_context context = NULL;
    spvc_parsed_ir ir = NULL;
    spvc_compiler compiler = NULL;
    spvc_resources resources;
    const spvc_reflected_resource *push_constants = NULL;
    size_t num_push_constants = 0;
    spvc_result result;
    SDL_ShaderCross_PushConstantLayout *layout_result = NULL;
    SDL_ShaderCross_PushConstantMember *members = NULL;
    const char **member_names = NULL;
    Uint32 *decorated_offsets = NULL;
    Uint32 num_members = 0;
    size_t name_pool_size = 0;
    size_t allocation_size;
    char *name_pool;
    SDL_ShaderCross_PushConstantMemberLayout *member_layouts;
    Uint32 i;

    if (bytecode == NULL || bytecode_size == 0) {
        SDL_InvalidParamError("bytecode");
        return NULL;
    }
    if (PushConstant_GetRules(backend) == NULL) {
        SDL_SetError("Unknown push constant backend %d", (int)backend);
        return NULL;
    }
    if ((bytecode_size % sizeof(SpvId)) != 0) {
        SDL_SetError("SPIR-V bytecode size %u is not a multiple of %u",
            (unsigned)bytecode_size, (unsigned)sizeof(SpvId));
        return NULL;
    }

    result = spvc_context_create(&context);
    if (result < 0) {
        SDL_SetError("spvc_context_create failed: %X", result);
        return NULL;
    }

    result = spvc_context_parse_spirv(context, (const SpvId *)bytecode,
                                      bytecode_size / sizeof(SpvId), &ir);
    if (result < 0) {
        SDL_SetError("spvc_context_parse_spirv failed: %s",
            spvc_context_get_last_error_string(context));
        spvc_context_destroy(context);
        return NULL;
    }

    result = spvc_context_create_compiler(context, SPVC_BACKEND_NONE, ir,
                                          SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &compiler);
    if (result < 0) {
        SDL_SetError("spvc_context_create_compiler failed: %s",
            spvc_context_get_last_error_string(context));
        spvc_context_destroy(context);
        return NULL;
    }

    result = spvc_compiler_create_shader_resources(compiler, &resources);
    if (result < 0) {
        SDL_SetError("spvc_compiler_create_shader_resources failed: %s",
            spvc_context_get_last_error_string(context));
        spvc_context_destroy(context);
        return NULL;
    }

    result = spvc_resources_get_resource_list_for_type(
        resources, SPVC_RESOURCE_TYPE_PUSH_CONSTANT,
        &push_constants, &num_push_constants);
    if (result < 0) {
        SDL_SetError("spvc_resources_get_resource_list_for_type failed: %s",
            spvc_context_get_last_error_string(context));
        spvc_context_destroy(context);
        return NULL;
    }

    if (num_push_constants == 0) {
        /* No push constant block: return a valid empty layout result so the
           caller can distinguish "no push constants" from a failure. */
        allocation_size = sizeof(*layout_result);
        layout_result = (SDL_ShaderCross_PushConstantLayout *)SDL_malloc(allocation_size);
        if (layout_result == NULL) {
            SDL_OutOfMemory();
            spvc_context_destroy(context);
            return NULL;
        }
        SDL_zero(*layout_result);
        layout_result->backend = backend;
        layout_result->status = SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
        layout_result->max_size = PushConstant_GetRules(backend)->max_size;
        layout_result->range_alignment = PushConstant_GetRules(backend)->range_alignment;
        layout_result->members = (SDL_ShaderCross_PushConstantMemberLayout *)(layout_result + 1);
        spvc_context_destroy(context);
        return layout_result;
    }

    /* This toolchain produces at most one push constant block per shader. */
    {
        const spvc_reflected_resource *block = &push_constants[0];
        spvc_type struct_type = spvc_compiler_get_type_handle(compiler, block->base_type_id);
        num_members = spvc_type_get_num_member_types(struct_type);

        members = (SDL_ShaderCross_PushConstantMember *)SDL_calloc(
            num_members != 0 ? num_members : 1, sizeof(*members));
        member_names = (const char **)SDL_calloc(
            num_members != 0 ? num_members : 1, sizeof(*member_names));
        decorated_offsets = (Uint32 *)SDL_calloc(
            num_members != 0 ? num_members : 1, sizeof(*decorated_offsets));
        if (members == NULL || member_names == NULL || decorated_offsets == NULL) {
            SDL_OutOfMemory();
            SDL_free(members);
            SDL_free(member_names);
            SDL_free(decorated_offsets);
            spvc_context_destroy(context);
            return NULL;
        }

        for (i = 0; i < num_members; i += 1) {
            spvc_type_id member_type_id = spvc_type_get_member_type(struct_type, i);
            spvc_type member_type = spvc_compiler_get_type_handle(compiler, member_type_id);
            const char *name = spvc_compiler_get_member_name(compiler, block->base_type_id, i);
            size_t declared_size = 0;
            unsigned member_offset = 0;
            Uint32 element_size = 4;
            spvc_basetype basetype = spvc_type_get_basetype(member_type);
            unsigned bit_width = spvc_type_get_bit_width(member_type);

            member_names[i] = name;
            if (name != NULL) {
                name_pool_size += SDL_strlen(name) + 1;
            }

            if (bit_width != 0) {
                element_size = bit_width / 8;
            }
            switch (basetype) {
            case SPVC_BASETYPE_INT8:
            case SPVC_BASETYPE_UINT8:
                element_size = 1;
                break;
            case SPVC_BASETYPE_INT16:
            case SPVC_BASETYPE_UINT16:
            case SPVC_BASETYPE_FP16:
                element_size = 2;
                break;
            case SPVC_BASETYPE_INT32:
            case SPVC_BASETYPE_UINT32:
            case SPVC_BASETYPE_FP32:
                element_size = 4;
                break;
            case SPVC_BASETYPE_INT64:
            case SPVC_BASETYPE_UINT64:
            case SPVC_BASETYPE_FP64:
                element_size = 8;
                break;
            default:
                /* Struct/array members inside a push constant block are not
                   expected from the HLSL frontends this project targets; let
                   the resolver report the unsupported shape. */
                element_size = bit_width != 0 ? bit_width / 8 : 4;
                break;
            }

            (void)spvc_compiler_get_declared_struct_member_size(compiler, struct_type, i, &declared_size);
            (void)spvc_compiler_type_struct_member_offset(compiler, struct_type, i, &member_offset);
            decorated_offsets[i] = member_offset;

            members[i].name = name;
            members[i].element_size = element_size;
            members[i].vector_size = spvc_type_get_vector_size(member_type);
            members[i].columns = spvc_type_get_columns(member_type);
            members[i].size = (Uint32)declared_size;
            members[i].alignment = 0;
        }
    }

    allocation_size = sizeof(*layout_result)
                    + (size_t)num_members * sizeof(*member_layouts)
                    + name_pool_size;
    layout_result = (SDL_ShaderCross_PushConstantLayout *)SDL_calloc(1, allocation_size);
    if (layout_result == NULL) {
        SDL_OutOfMemory();
        SDL_free(members);
        SDL_free(member_names);
        SDL_free(decorated_offsets);
        spvc_context_destroy(context);
        return NULL;
    }
    member_layouts = (SDL_ShaderCross_PushConstantMemberLayout *)(layout_result + 1);
    name_pool = (char *)(member_layouts + num_members);
    {
        size_t pool_offset = 0;
        for (i = 0; i < num_members; i += 1) {
            if (member_names[i] != NULL) {
                size_t length = SDL_strlen(member_names[i]) + 1;
                SDL_memcpy(name_pool + pool_offset, member_names[i], length);
                member_layouts[i].name = name_pool + pool_offset;
                pool_offset += length;
            } else {
                member_layouts[i].name = NULL;
            }
        }
    }

    /* Point the descriptor names at the copied pool before computing so the
       diagnostic messages and output names are stable. */
    for (i = 0; i < num_members; i += 1) {
        members[i].name = member_layouts[i].name;
    }

    {
        SDL_ShaderCross_PushConstantLayoutStatus compute_status =
            PushConstant_Compute(backend, members, num_members, member_layouts, layout_result);

        /* For Vulkan the SPIR-V Offset decorations ARE the interface layout
           that the driver consumes, so report the shader's own member offsets
           and derive the 4-byte-rounded range from the real member span. This
           keeps the generated range exactly covering the active members even
           when the source front-end used row packing that a generic alignment
           placer would re-space differently. */
        if (backend == SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN && num_members > 0 &&
            compute_status != SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER &&
            compute_status != SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_UNSUPPORTED_MEMBER) {
            Uint32 max_end = 0;
            for (i = 0; i < num_members; i += 1) {
                Uint64 end = (Uint64)decorated_offsets[i] + member_layouts[i].size;
                member_layouts[i].offset = decorated_offsets[i];
                if (end > max_end) {
                    max_end = (Uint32)end;
                }
            }
            layout_result->range_offset = 0;
            layout_result->range_alignment = push_constant_rules[backend].range_alignment;
            if (!PushConstant_AlignUp(max_end, layout_result->range_alignment, &layout_result->range_size)) {
                PushConstant_SetError(layout_result, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW,
                    "Push constant range size overflow");
            } else if (layout_result->range_size > layout_result->max_size) {
                PushConstant_SetError(layout_result, SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_TOO_LARGE,
                    "Push constant block is %u bytes but the Vulkan backend limit is %u bytes; "
                    "the range would not fit and boundary members would read out of bounds",
                    layout_result->range_size, layout_result->max_size);
            } else {
                layout_result->status = SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK;
                layout_result->error[0] = '\0';
                SDL_ClearError();
            }
        }
    }

    SDL_free(decorated_offsets);
    SDL_free(members);
    SDL_free(member_names);
    spvc_context_destroy(context);

    return layout_result;
}
