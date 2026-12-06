/*
  Push constant layout tests for SDL_shadercross.

  These tests pin the per-backend layout rules described in the task:
  boundary members are placed at backend-correct offsets, the reported range
  covers every valid member, ranges never exceed the backend limit, failures
  carry a diagnostic result, small legacy constant blocks keep working, and
  unrelated resource reflection/binding paths are untouched.
*/

#include <SDL3/SDL.h>
#include <SDL3_shadercross/SDL_shadercross.h>

#include <stdio.h>
#include <string.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...) do { \
    g_checks += 1; \
    if (!(cond)) { \
        g_failures += 1; \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "FAIL %s:%d: %s", __FILE__, __LINE__, SDL_GetError()); \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static SDL_ShaderCross_PushConstantMember pc_f32(const char *name)
{
    SDL_ShaderCross_PushConstantMember m;
    SDL_zero(m);
    m.name = name;
    m.element_size = 4;
    m.vector_size = 1;
    m.columns = 1;
    return m;
}

static SDL_ShaderCross_PushConstantMember pc_f32_vec(const char *name, Uint32 vector_size)
{
    SDL_ShaderCross_PushConstantMember m = pc_f32(name);
    m.vector_size = vector_size;
    return m;
}

static const char *status_name(SDL_ShaderCross_PushConstantLayoutStatus status)
{
    switch (status) {
    case SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK: return "OK";
    case SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER: return "INVALID_PARAMETER";
    case SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_UNSUPPORTED_MEMBER: return "UNSUPPORTED_MEMBER";
    case SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_TOO_LARGE: return "TOO_LARGE";
    case SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OVERFLOW: return "OVERFLOW";
    }
    return "UNKNOWN";
}

/* The exact boundary case from the bug report: three scalars then a float4
   that crosses the 16-byte boundary, then a trailing scalar. */
static void test_boundary_member_layout(void)
{
    SDL_ShaderCross_PushConstantMember members[5];
    SDL_ShaderCross_PushConstantLayout *layout;
    const Uint32 expected_offsets[5] = { 0, 4, 8, 16, 32 };
    Uint32 backend;
    size_t i;

    members[0] = pc_f32("a");
    members[1] = pc_f32("b");
    members[2] = pc_f32("c");
    members[3] = pc_f32_vec("v", 4);
    members[4] = pc_f32("d");

    for (backend = 0; backend <= SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL; backend += 1) {
        layout = SDL_ShaderCross_CalculatePushConstantLayout(
            (SDL_ShaderCross_PushConstantBackend)backend, members, SDL_arraysize(members));
        CHECK(layout != NULL, "backend %u: result must be allocated", backend);
        if (layout == NULL) {
            continue;
        }
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "backend %u: expected OK, got %s (%s)", backend, status_name(layout->status), layout->error);
        CHECK(layout->num_members == 5, "backend %u: num_members should be 5", backend);
        CHECK(layout->range_offset == 0, "backend %u: range offset should be 0", backend);
        CHECK(layout->members != NULL, "backend %u: members array should be present", backend);

        for (i = 0; i < SDL_arraysize(expected_offsets); i += 1) {
            CHECK(layout->members[i].offset == expected_offsets[i],
                  "backend %u member %s: offset %u != expected %u",
                  backend, layout->members[i].name, layout->members[i].offset, expected_offsets[i]);
            CHECK(layout->members[i].size != 0,
                  "backend %u member %u: size must be nonzero", backend, (unsigned)i);
        }

        /* The range must cover the last member's end (d at 32 + 4 = 36). */
        CHECK(layout->range_size >= 36,
              "backend %u: range_size %u must cover the full 36-byte span", backend, layout->range_size);
        CHECK(layout->range_size <= layout->max_size,
              "backend %u: range_size %u must not exceed backend limit %u",
              backend, layout->range_size, layout->max_size);

        switch (backend) {
        case SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN:
            CHECK(layout->max_size == SDL_SHADERCROSS_PUSHCONSTANT_VULKAN_MAX_SIZE,
                  "Vulkan max size should be 128, got %u", layout->max_size);
            CHECK(layout->range_alignment == 4, "Vulkan range alignment should be 4");
            CHECK(layout->range_size == 36, "Vulkan range size should be exactly 36, got %u", layout->range_size);
            break;
        case SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL:
            CHECK(layout->max_size == SDL_SHADERCROSS_PUSHCONSTANT_METAL_MAX_SIZE,
                  "Metal max size should be 4096, got %u", layout->max_size);
            CHECK(layout->range_alignment == 16, "Metal struct alignment should be 16");
            CHECK(layout->range_size == 48, "Metal struct size should be rounded to 48, got %u", layout->range_size);
            break;
        case SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL:
            CHECK(layout->max_size == SDL_SHADERCROSS_PUSHCONSTANT_HLSL_MAX_SIZE,
                  "HLSL max size should be 65536, got %u", layout->max_size);
            CHECK(layout->range_alignment == 16, "HLSL row boundary should be 16");
            CHECK(layout->range_size == 48, "HLSL cbuffer size should be 48 (3 rows), got %u", layout->range_size);
            CHECK(SDL_strcmp(layout->members[3].name, "v") == 0, "member name should be borrowed");
            break;
        }

        SDL_ShaderCross_FreePushConstantLayout(layout);
    }
}

static void test_backend_limits_and_failure_result(void)
{
    SDL_ShaderCross_PushConstantMember members[10];
    SDL_ShaderCross_PushConstantLayout *layout;
    Uint32 i;

    for (i = 0; i < 8; i += 1) {
        members[i] = pc_f32_vec("v", 4); /* 16 bytes each, 16-aligned */
    }

    /* Exactly 128 bytes: the Vulkan guaranteed limit is inclusive. */
    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN, members, 8);
    CHECK(layout != NULL, "128-byte block result allocated");
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
          "128-byte Vulkan block should fit: %s", layout != NULL ? layout->error : "no result");
    CHECK(layout->range_size == 128, "128-byte block range should be 128, got %u",
          layout != NULL ? layout->range_size : 0);
    SDL_ShaderCross_FreePushConstantLayout(layout);

    /* 8 float4 + one scalar = 132 bytes -> over the Vulkan 128 limit. */
    members[8] = pc_f32("tail");
    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN, members, 9);
    CHECK(layout != NULL, "oversize result must still be returned");
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_TOO_LARGE,
          "132-byte block should be TOO_LARGE on Vulkan, got %s",
          layout != NULL ? status_name(layout->status) : "NULL");
    CHECK(layout->error[0] != '\0', "failure result must carry a diagnostic message");
    CHECK(SDL_strstr(layout->error, "128") != NULL,
          "diagnostic should mention the 128-byte limit: '%s'", layout->error);
    /* The failure result preserves the computed layout for diagnosis. */
    CHECK(layout->range_size == 132, "failed result should preserve computed range 132, got %u",
          layout->range_size);
    CHECK(layout->num_members == 9, "failed result should preserve all members");
    CHECK(layout->members[8].offset == 128, "failed result should preserve member offsets");
    SDL_ShaderCross_FreePushConstantLayout(layout);

    /* The same block is legal on the other backends because their limits and
       boundaries differ. */
    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL, members, 9);
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
          "132-byte block should fit HLSL: %s", layout->error);
    CHECK(layout->range_size == 144, "HLSL range rounds to 9 rows = 144, got %u", layout->range_size);
    SDL_ShaderCross_FreePushConstantLayout(layout);

    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL, members, 9);
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
          "132-byte block should fit Metal: %s", layout->error);
    CHECK(layout->range_size == 144, "Metal range rounds to 144, got %u", layout->range_size);
    SDL_ShaderCross_FreePushConstantLayout(layout);

    /* Nine float4s = 144 bytes is still within HLSL/Metal but the next
       Vulkan-sized block (ten float4s = 160) also fails there. */
    members[9] = pc_f32_vec("w", 4);
    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN, members, 10);
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_TOO_LARGE,
          "160-byte block should fail Vulkan");
    CHECK(layout->range_size == 160, "range should be 160, got %u", layout->range_size);
    SDL_ShaderCross_FreePushConstantLayout(layout);
}

static void test_invalid_parameters_and_empty(void)
{
    SDL_ShaderCross_PushConstantMember members[1];
    SDL_ShaderCross_PushConstantLayout *layout;

    CHECK(SDL_ShaderCross_GetPushConstantMaxSize(SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN) == 128,
          "Vulkan limit query");
    CHECK(SDL_ShaderCross_GetPushConstantMaxSize(SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL) == 4096,
          "Metal limit query");
    CHECK(SDL_ShaderCross_GetPushConstantMaxSize(SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL) == 65536,
          "HLSL limit query");
    CHECK(SDL_ShaderCross_GetPushConstantMaxSize((SDL_ShaderCross_PushConstantBackend)99) == 0,
          "invalid backend limit query returns 0");

    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        (SDL_ShaderCross_PushConstantBackend)99, members, 1);
    CHECK(layout != NULL, "invalid backend returns a diagnostic result");
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
          "invalid backend status");
    CHECK(layout->error[0] != '\0', "invalid backend has diagnostic");
    SDL_ShaderCross_FreePushConstantLayout(layout);

    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN, NULL, 3);
    CHECK(layout != NULL, "NULL members returns a result");
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_INVALID_PARAMETER,
          "NULL members with count should be INVALID_PARAMETER");
    SDL_ShaderCross_FreePushConstantLayout(layout);

    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN, NULL, 0);
    CHECK(layout != NULL, "empty block returns a result");
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK, "empty block is OK");
    CHECK(layout->num_members == 0 && layout->range_size == 0, "empty block range is zero");
    SDL_ShaderCross_FreePushConstantLayout(layout);

    SDL_ShaderCross_FreePushConstantLayout(NULL); /* must be a no-op */
}

static void test_explicit_alignment_and_hlsl_packing(void)
{
    /* Explicit sizes/alignment override type derivation. The alignment of a
       member governs where THAT member is placed relative to the current
       cursor, so forcing the second scalar to 16-byte alignment inserts a
       boundary before it. */
    SDL_ShaderCross_PushConstantMember members[2];
    SDL_ShaderCross_PushConstantLayout *layout;

    members[0] = pc_f32("a");
    members[1] = pc_f32("b");
    members[1].alignment = 16;

    layout = SDL_ShaderCross_CalculatePushConstantLayout(
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN, members, 2);
    CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK, "explicit alignment layout: %s", layout->error);
    CHECK(layout->members[0].offset == 0, "first member at 0");
    CHECK(layout->members[1].offset == 16, "second member aligned to 16 boundary");
    CHECK(layout->range_size == 20, "range covers 20 bytes (rounded to 4)");
    SDL_ShaderCross_FreePushConstantLayout(layout);

    /* HLSL row packing of a float2 tucked after a scalar, then a float3 that
       cannot fit the remaining slot and moves to the next row. */
    {
        SDL_ShaderCross_PushConstantMember packed[3];
        const Uint32 expected[3] = { 0, 4, 16 };
        Uint32 i;
        packed[0] = pc_f32("f");
        packed[1] = pc_f32_vec("v2", 2);
        packed[2] = pc_f32_vec("v3", 3);
        layout = SDL_ShaderCross_CalculatePushConstantLayout(
            SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL, packed, 3);
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK, "HLSL packing: %s", layout->error);
        for (i = 0; i < 3; i += 1) {
            CHECK(layout->members[i].offset == expected[i],
                  "HLSL packed member %u offset %u != %u", i, layout->members[i].offset, expected[i]);
        }
        CHECK(layout->range_size == 32, "HLSL rows for f+v2+v3 span 2 rows = 32, got %u", layout->range_size);
        SDL_ShaderCross_FreePushConstantLayout(layout);
    }

    /* A float3 after a scalar fits the remaining three slots of the same
       16-byte row (HLSL packoffset semantics) instead of jumping rows. */
    {
        SDL_ShaderCross_PushConstantMember tight[2];
        SDL_ShaderCross_PushConstantLayout *layout;
        tight[0] = pc_f32("a");
        tight[1] = pc_f32_vec("v3", 3);
        layout = SDL_ShaderCross_CalculatePushConstantLayout(
            SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL, tight, 2);
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "tight float3 packing OK: %s", layout->error);
        CHECK(layout->members[0].offset == 0, "tight: scalar at 0");
        CHECK(layout->members[1].offset == 4, "tight: float3 packs at byte 4, got %u",
              layout->members[1].offset);
        CHECK(layout->range_size == 16, "tight: one cbuffer row = 16, got %u", layout->range_size);
        SDL_ShaderCross_FreePushConstantLayout(layout);
    }

    /* 64-bit scalar members occupy two 32-bit slots and are accepted. */
    {
        SDL_ShaderCross_PushConstantMember wide[1];
        SDL_ShaderCross_PushConstantLayout *layout;
        SDL_zero(wide[0]);
        wide[0].name = "d";
        wide[0].element_size = 8;
        wide[0].vector_size = 1;
        wide[0].columns = 1;
        layout = SDL_ShaderCross_CalculatePushConstantLayout(
            SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL, wide, 1);
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "64-bit member on HLSL accepted: %s", layout->error);
        CHECK(layout->members[0].offset == 0 && layout->members[0].size == 8,
              "64-bit member layout");
        CHECK(layout->range_size == 16, "64-bit member rounds to one row = 16, got %u",
              layout->range_size);
        SDL_ShaderCross_FreePushConstantLayout(layout);
    }
}

static void test_spirv_reflection(void)
{
    static const char boundary_hlsl[] =
        "struct PushConsts {\n"
        "    float a;\n"
        "    float b;\n"
        "    float c;\n"
        "    float4 v;\n"
        "    float d;\n"
        "};\n"
        "[[vk::push_constant]] PushConsts pc;\n"
        "struct VSIn { float3 pos : POSITION; };\n"
        "struct VSOut { float4 pos : SV_Position; float4 col : TEXCOORD0; };\n"
        "VSOut main(VSIn i) {\n"
        "    VSOut o;\n"
        "    o.pos = float4(i.pos, 1.0) + float4(pc.a, pc.b, pc.c, pc.d);\n"
        "    o.col = pc.v;\n"
        "    return o;\n"
        "}\n";

    static const char metal_pack_hlsl[] =
        "struct PC {\n"
        "    float f;\n"
        "    float2 v2;\n"
        "    float3 v3;\n"
        "    float4 v4;\n"
        "    int i;\n"
        "    float4x4 m;\n"
        "};\n"
        "[[vk::push_constant]] PC pc;\n"
        "struct VSIn { float3 pos : POSITION; };\n"
        "struct VSOut { float4 pos : SV_Position; float4 col : TEXCOORD0; };\n"
        "VSOut main(VSIn i) {\n"
        "    VSOut o;\n"
        "    o.pos = mul(pc.m, float4(i.pos,1.0)) + float4(pc.f, pc.v2.x, pc.v3.y, (float)pc.i);\n"
        "    o.col = pc.v4 + float4(pc.i, pc.i, pc.i, pc.i);\n"
        "    return o;\n"
        "}\n";

    static const char too_large_hlsl[] =
        "struct BigPC {\n"
        "    float4 v0; float4 v1; float4 v2; float4 v3;\n"
        "    float4 v4; float4 v5; float4 v6; float4 v7;\n"
        "    float4 v8;\n"
        "};\n"
        "[[vk::push_constant]] BigPC pc;\n"
        "struct VSIn { float3 pos : POSITION; };\n"
        "struct VSOut { float4 pos : SV_Position; };\n"
        "VSOut main(VSIn i) {\n"
        "    VSOut o;\n"
        "    o.pos = pc.v0 + pc.v8 + float4(i.pos, 1.0);\n"
        "    return o;\n"
        "}\n";

    SDL_ShaderCross_HLSL_Info hlsl_info;
    void *spirv;
    size_t spirv_size;
    SDL_ShaderCross_PushConstantLayout *layout;
    const Uint32 boundary_offsets[5] = { 0, 4, 8, 16, 32 };
    Uint32 i;

    SDL_zero(hlsl_info);
    hlsl_info.source = boundary_hlsl;
    hlsl_info.entrypoint = "main";
    hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    spirv_size = 0;
    spirv = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, &spirv_size);
    CHECK(spirv != NULL && spirv_size != 0, "boundary HLSL must compile to SPIR-V: %s", SDL_GetError());
    if (spirv == NULL) {
        return;
    }

    layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
        (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
    CHECK(layout != NULL, "SPIR-V Vulkan reflection returned a result");
    if (layout != NULL) {
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "boundary SPIR-V Vulkan layout OK: %s", layout->error);
        CHECK(layout->num_members == 5, "reflected 5 members, got %u", layout->num_members);
        for (i = 0; i < 5 && i < layout->num_members; i += 1) {
            CHECK(layout->members[i].offset == boundary_offsets[i],
                  "reflected Vulkan member %u (%s) offset %u != %u",
                  i, layout->members[i].name ? layout->members[i].name : "?",
                  layout->members[i].offset, boundary_offsets[i]);
        }
        CHECK(layout->range_size == 36, "reflected Vulkan range 36, got %u", layout->range_size);
        CHECK(layout->members[0].name != NULL && SDL_strcmp(layout->members[0].name, "a") == 0,
              "reflected member name copied and stable: %s",
              layout->members[0].name != NULL ? layout->members[0].name : NULL);
        SDL_ShaderCross_FreePushConstantLayout(layout);
    }

    layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
        (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_HLSL);
    CHECK(layout != NULL && layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
          "boundary SPIR-V HLSL layout OK: %s", layout != NULL ? layout->error : "NULL");
    CHECK(layout->range_size == 48, "reflected HLSL range 48, got %u", layout != NULL ? layout->range_size : 0);
    SDL_ShaderCross_FreePushConstantLayout(layout);

    layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
        (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL);
    CHECK(layout != NULL && layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
          "boundary SPIR-V Metal layout OK: %s", layout != NULL ? layout->error : "NULL");
    CHECK(layout->range_size == 48, "reflected Metal range 48, got %u", layout != NULL ? layout->range_size : 0);
    SDL_ShaderCross_FreePushConstantLayout(layout);

    SDL_free(spirv);

    /* Mixed packing shader: Vulkan honors the decorated (HLSL-row) offsets;
       the Metal rule re-aligns the packed float2 to an 8-byte boundary. */
    SDL_zero(hlsl_info);
    hlsl_info.source = metal_pack_hlsl;
    hlsl_info.entrypoint = "main";
    hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    spirv = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, &spirv_size);
    CHECK(spirv != NULL, "mixed-type HLSL compiles: %s", SDL_GetError());
    if (spirv != NULL) {
        static const Uint32 vulkan_offsets[6] = { 0, 4, 16, 32, 48, 64 };
        static const Uint32 metal_offsets[6] = { 0, 8, 16, 32, 48, 64 };

        layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
            (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "mixed Vulkan layout OK: %s", layout->error);
        CHECK(layout->range_size == 128, "mixed Vulkan range exactly 128, got %u", layout->range_size);
        for (i = 0; i < 6; i += 1) {
            CHECK(layout->members[i].offset == vulkan_offsets[i],
                  "mixed Vulkan member %u offset %u != decorated %u",
                  i, layout->members[i].offset, vulkan_offsets[i]);
        }
        SDL_ShaderCross_FreePushConstantLayout(layout);

        layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
            (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_METAL);
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "mixed Metal layout OK: %s", layout->error);
        for (i = 0; i < 6; i += 1) {
            CHECK(layout->members[i].offset == metal_offsets[i],
                  "mixed Metal member %u offset %u != rule %u",
                  i, layout->members[i].offset, metal_offsets[i]);
        }
        CHECK(layout->range_size == 128, "mixed Metal range 128, got %u", layout->range_size);
        SDL_ShaderCross_FreePushConstantLayout(layout);

        SDL_free(spirv);
    }

    /* Oversize real shader: conversion analysis returns a diagnosable failure
       result rather than succeeding with an out-of-range interface. */
    SDL_zero(hlsl_info);
    hlsl_info.source = too_large_hlsl;
    hlsl_info.entrypoint = "main";
    hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    spirv = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, &spirv_size);
    CHECK(spirv != NULL, "oversize HLSL compiles to SPIR-V: %s", SDL_GetError());
    if (spirv != NULL) {
        layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
            (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
        CHECK(layout != NULL, "oversize reflection returns result");
        CHECK(layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_TOO_LARGE,
              "oversize shader should be TOO_LARGE, got %s (%s)",
              layout != NULL ? status_name(layout->status) : "NULL",
              layout != NULL ? layout->error : "");
        CHECK(layout->error[0] != '\0', "oversize failure has diagnostic");
        CHECK(layout->range_size > 128, "oversize range preserved: %u",
              layout != NULL ? layout->range_size : 0);
        SDL_ShaderCross_FreePushConstantLayout(layout);
        SDL_free(spirv);
    }

    /* Invalid SPIR-V inputs. */
    layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(NULL, 0,
        SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
    CHECK(layout == NULL, "NULL bytecode returns NULL and sets SDL error");
    SDL_ClearError();
    {
        Uint8 garbage[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(garbage, sizeof(garbage),
            SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
        CHECK(layout == NULL, "garbage SPIR-V returns NULL with diagnostic SDL error: %s", SDL_GetError());
        SDL_ClearError();
    }
}

/* Existing small constant blocks (ordinary uniform cbuffers) must keep going
   through the original reflection/transpile path, and push-constant layout
   handling must not change other resource counts. */
static void test_legacy_bindings_unaffected(void)
{
    static const char small_cbuffer_hlsl[] =
        "cbuffer UniformBlock : register(b0, space1)\n"
        "{\n"
        "    float4x4 MatrixTransform : packoffset(c0);\n"
        "};\n"
        "struct Input { float3 inTexCoord : TEXCOORD0; };\n"
        "struct Output { float3 TexCoord : TEXCOORD0; float4 Position : SV_Position; };\n"
        "Output main(float3 inTexCoord : TEXCOORD0)\n"
        "{\n"
        "    Output output;\n"
        "    output.TexCoord = inTexCoord;\n"
        "    output.Position = mul(MatrixTransform, float4(inTexCoord, 1.0));\n"
        "    return output;\n"
        "}\n";

    static const char with_resources_hlsl[] =
        "cbuffer UniformBlock : register(b0, space1)\n"
        "{\n"
        "    float4x4 MatrixTransform;\n"
        "    float4 Tint;\n"
        "};\n"
        "Texture2D<float4> Tex : register(t0, space0);\n"
        "SamplerState Samp : register(s0, space0);\n"
        "struct PushConsts { float4 Bias; float Scale; };\n"
        "[[vk::push_constant]] PushConsts pc;\n"
        "struct Input { float2 uv : TEXCOORD0; };\n"
        "float4 main(Input input) : SV_Target\n"
        "{\n"
        "    float4 texel = Tex.Sample(Samp, input.uv);\n"
        "    return texel * Tint * pc.Bias * pc.Scale;\n"
        "}\n";

    static const char without_push_hlsl[] =
        "cbuffer UniformBlock : register(b0, space1)\n"
        "{\n"
        "    float4x4 MatrixTransform;\n"
        "    float4 Tint;\n"
        "};\n"
        "Texture2D<float4> Tex : register(t0, space0);\n"
        "SamplerState Samp : register(s0, space0);\n"
        "struct Input { float2 uv : TEXCOORD0; };\n"
        "float4 main(Input input) : SV_Target\n"
        "{\n"
        "    float4 texel = Tex.Sample(Samp, input.uv);\n"
        "    return texel * Tint;\n"
        "}\n";

    SDL_ShaderCross_HLSL_Info hlsl_info;
    SDL_ShaderCross_SPIRV_Info spirv_info;
    void *spirv;
    size_t spirv_size;
    SDL_ShaderCross_GraphicsShaderMetadata *metadata;
    SDL_ShaderCross_PushConstantLayout *pc_layout;
    void *msl;
    void *hlsl_src;

    SDL_zero(hlsl_info);
    hlsl_info.source = small_cbuffer_hlsl;
    hlsl_info.entrypoint = "main";
    hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    spirv = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, &spirv_size);
    CHECK(spirv != NULL, "legacy small cbuffer compiles: %s", SDL_GetError());
    if (spirv != NULL) {
        metadata = SDL_ShaderCross_ReflectGraphicsSPIRV((const Uint8 *)spirv, spirv_size, 0);
        CHECK(metadata != NULL, "legacy shader reflection succeeds");
        if (metadata != NULL) {
            CHECK(metadata->resource_info.num_uniform_buffers == 1,
                  "legacy cbuffer still counted as 1 uniform buffer (got %u)",
                  metadata->resource_info.num_uniform_buffers);
            SDL_free(metadata);
        }

        pc_layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
            (const Uint8 *)spirv, spirv_size, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
        CHECK(pc_layout != NULL && pc_layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
              "legacy cbuffer SPIR-V has no push constant block: %s",
              pc_layout != NULL ? pc_layout->error : "NULL");
        CHECK(pc_layout->num_members == 0, "legacy cbuffer is not a push constant (members=%u)",
              pc_layout != NULL ? pc_layout->num_members : 999);
        SDL_ShaderCross_FreePushConstantLayout(pc_layout);

        SDL_zero(spirv_info);
        spirv_info.bytecode = (const Uint8 *)spirv;
        spirv_info.bytecode_size = spirv_size;
        spirv_info.entrypoint = "main";
        spirv_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
        msl = SDL_ShaderCross_TranspileMSLFromSPIRV(&spirv_info);
        CHECK(msl != NULL, "legacy small block still transpiles to MSL: %s", SDL_GetError());
        SDL_free(msl);
        hlsl_src = SDL_ShaderCross_TranspileHLSLFromSPIRV(&spirv_info);
        CHECK(hlsl_src != NULL, "legacy small block still transpiles to HLSL: %s", SDL_GetError());
        SDL_free(hlsl_src);

        SDL_free(spirv);
    }

    /* Resource counts must be identical for a shader with and without a push
       constant block: the layout handling must not perturb bindings. */
    {
        SDL_ShaderCross_GraphicsShaderMetadata *with_pc = NULL;
        SDL_ShaderCross_GraphicsShaderMetadata *without_pc = NULL;
        void *spv_with = NULL;
        void *spv_without = NULL;
        size_t size_with = 0, size_without = 0;

        SDL_zero(hlsl_info);
        hlsl_info.source = with_resources_hlsl;
        hlsl_info.entrypoint = "main";
        hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_FRAGMENT;
        spv_with = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, &size_with);
        CHECK(spv_with != NULL, "resource+push shader compiles: %s", SDL_GetError());

        SDL_zero(hlsl_info);
        hlsl_info.source = without_push_hlsl;
        hlsl_info.entrypoint = "main";
        hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_FRAGMENT;
        spv_without = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, &size_without);
        CHECK(spv_without != NULL, "resource-only shader compiles: %s", SDL_GetError());

        if (spv_with != NULL) {
            with_pc = SDL_ShaderCross_ReflectGraphicsSPIRV((const Uint8 *)spv_with, size_with, 0);
            pc_layout = SDL_ShaderCross_ReflectPushConstantLayoutFromSPIRV(
                (const Uint8 *)spv_with, size_with, SDL_SHADERCROSS_PUSHCONSTANT_BACKEND_VULKAN);
            CHECK(pc_layout != NULL && pc_layout->num_members == 2 &&
                  pc_layout->status == SDL_SHADERCROSS_PUSHCONSTANT_LAYOUT_OK,
                  "resource shader push block reflected (2 members): %s",
                  pc_layout != NULL ? pc_layout->error : "NULL");
            CHECK(pc_layout->range_size == 20, "Bias float4 (16) + Scale float (4) -> Vulkan range 20, got %u",
                  pc_layout != NULL ? pc_layout->range_size : 0);
            SDL_ShaderCross_FreePushConstantLayout(pc_layout);
        }
        if (spv_without != NULL) {
            without_pc = SDL_ShaderCross_ReflectGraphicsSPIRV((const Uint8 *)spv_without, size_without, 0);
        }

        if (with_pc != NULL && without_pc != NULL) {
            CHECK(with_pc->resource_info.num_samplers == without_pc->resource_info.num_samplers,
                  "sampler count unaffected by push layout (%u vs %u)",
                  with_pc->resource_info.num_samplers, without_pc->resource_info.num_samplers);
            CHECK(with_pc->resource_info.num_storage_textures == without_pc->resource_info.num_storage_textures,
                  "storage texture count unaffected");
            CHECK(with_pc->resource_info.num_storage_buffers == without_pc->resource_info.num_storage_buffers,
                  "storage buffer count unaffected");
            CHECK(with_pc->resource_info.num_uniform_buffers == without_pc->resource_info.num_uniform_buffers,
                  "uniform buffer count unaffected (%u vs %u)",
                  with_pc->resource_info.num_uniform_buffers, without_pc->resource_info.num_uniform_buffers);
            CHECK(with_pc->resource_info.num_uniform_buffers == 1,
                  "the shared cbuffer is still counted once");
            CHECK(with_pc->resource_info.num_samplers >= 1,
                  "texture/sampler resources are still reflected (samplers=%u)",
                  with_pc->resource_info.num_samplers);
        } else {
            CHECK(false, "both resource shaders must reflect metadata");
        }

        SDL_free(with_pc);
        SDL_free(without_pc);
        SDL_free(spv_with);
        SDL_free(spv_without);
    }
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    if (!SDL_Init(0)) {
        printf("SDL_Init failed: %s\n", SDL_GetError());
        return 2;
    }
    SDL_ShaderCross_Init();

    test_boundary_member_layout();
    test_backend_limits_and_failure_result();
    test_invalid_parameters_and_empty();
    test_explicit_alignment_and_hlsl_packing();
    test_spirv_reflection();
    test_legacy_bindings_unaffected();

    SDL_ShaderCross_Quit();
    SDL_Quit();

    printf("\nPushConstant tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
