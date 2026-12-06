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

/* Black-box tests for the transpilation cache.
 *
 * The cache stores successful transpilations keyed by the SPIR-V input, the
 * requested target, the compilation options and the entry point. These tests
 * drive the public API and verify that:
 *  - repeated requests return byte-identical results (cache hit path);
 *  - different targets/options/inputs never share a cached result;
 *  - a failed transpilation is not cached, so a following valid request
 *    recomputes and succeeds instead of inheriting the failure.
 */

#include <SDL3/SDL.h>
#include <SDL3/SDL_test.h>
#include <SDL3_shadercross/SDL_shadercross.h>

#include "shaders/hinc/simple.vert.hlsl.h"

static void *compile_spirv(const char *source, size_t *size, SDL_PropertiesID props)
{
    SDL_ShaderCross_HLSL_Info hlsl_info;

    SDL_zero(hlsl_info);
    hlsl_info.source = source;
    hlsl_info.entrypoint = "main";
    hlsl_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    hlsl_info.props = props;
    return SDL_ShaderCross_CompileSPIRVFromHLSL(&hlsl_info, size);
}

static void *transpile_msl(const void *bytecode, size_t bytecode_size, SDL_PropertiesID props)
{
    SDL_ShaderCross_SPIRV_Info spirv_info;

    SDL_zero(spirv_info);
    spirv_info.bytecode = (const Uint8 *)bytecode;
    spirv_info.bytecode_size = bytecode_size;
    spirv_info.entrypoint = "main";
    spirv_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    spirv_info.props = props;
    return SDL_ShaderCross_TranspileMSLFromSPIRV(&spirv_info);
}

static void *transpile_hlsl(const void *bytecode, size_t bytecode_size, SDL_PropertiesID props)
{
    SDL_ShaderCross_SPIRV_Info spirv_info;

    SDL_zero(spirv_info);
    spirv_info.bytecode = (const Uint8 *)bytecode;
    spirv_info.bytecode_size = bytecode_size;
    spirv_info.entrypoint = "main";
    spirv_info.shader_stage = SDL_SHADERCROSS_SHADERSTAGE_VERTEX;
    spirv_info.props = props;
    return SDL_ShaderCross_TranspileHLSLFromSPIRV(&spirv_info);
}

static int SDLCALL shadercross_TranspileCacheReuse(void *args)
{
    void *spirv;
    size_t spirv_size;
    void *first;
    void *second;

    (void)args;
    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        return TEST_SKIPPED;
    }

    spirv = compile_spirv((const char *)simple_vert_hlsl, &spirv_size, 0);
    SDLTest_AssertCheck(spirv != NULL, "Compile reference SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    SDLTest_AssertPass("Repeated transpilation of the same input returns the same result");
    first = transpile_msl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(first != NULL, "First MSL transpilation succeeds (%s)", SDL_GetError());
    second = transpile_msl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(second != NULL, "Second MSL transpilation succeeds (%s)", SDL_GetError());
    if (first != NULL && second != NULL) {
        SDLTest_AssertCheck(SDL_strcmp((const char *)first, (const char *)second) == 0,
            "Cached MSL output is identical to the first transpilation");
    }
    SDL_free(first);
    SDL_free(second);

    first = transpile_hlsl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(first != NULL, "First HLSL transpilation succeeds (%s)", SDL_GetError());
    second = transpile_hlsl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(second != NULL, "Second HLSL transpilation succeeds (%s)", SDL_GetError());
    if (first != NULL && second != NULL) {
        SDLTest_AssertCheck(SDL_strcmp((const char *)first, (const char *)second) == 0,
            "Cached HLSL output is identical to the first transpilation");
    }
    SDL_free(first);
    SDL_free(second);

    SDL_free(spirv);
    return TEST_COMPLETED;
}

static int SDLCALL shadercross_TranspileCacheTargetIsolation(void *args)
{
    void *spirv;
    size_t spirv_size;
    void *msl;
    void *hlsl;

    (void)args;
    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        return TEST_SKIPPED;
    }

    spirv = compile_spirv((const char *)simple_vert_hlsl, &spirv_size, 0);
    SDLTest_AssertCheck(spirv != NULL, "Compile reference SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    SDLTest_AssertPass("Different targets keep separate cache entries");
    msl = transpile_msl(spirv, spirv_size, 0);
    hlsl = transpile_hlsl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(msl != NULL, "MSL transpilation succeeds (%s)", SDL_GetError());
    SDLTest_AssertCheck(hlsl != NULL, "HLSL transpilation succeeds (%s)", SDL_GetError());
    if (msl != NULL && hlsl != NULL) {
        SDLTest_AssertCheck(SDL_strcmp((const char *)msl, (const char *)hlsl) != 0,
            "MSL and HLSL outputs are not interchangeable");
    }

    /* A second round must still return target-specific results. */
    if (msl != NULL) {
        void *msl_again = transpile_msl(spirv, spirv_size, 0);
        SDLTest_AssertCheck(msl_again != NULL && SDL_strcmp((const char *)msl, (const char *)msl_again) == 0,
            "MSL cache hit preserves the MSL result instead of returning the HLSL result");
        SDL_free(msl_again);
    }
    if (hlsl != NULL) {
        void *hlsl_again = transpile_hlsl(spirv, spirv_size, 0);
        SDLTest_AssertCheck(hlsl_again != NULL && SDL_strcmp((const char *)hlsl, (const char *)hlsl_again) == 0,
            "HLSL cache hit preserves the HLSL result instead of returning the MSL result");
        SDL_free(hlsl_again);
    }

    SDL_free(msl);
    SDL_free(hlsl);
    SDL_free(spirv);
    return TEST_COMPLETED;
}

static int SDLCALL shadercross_TranspileCacheOptionsIsolation(void *args)
{
    void *spirv;
    size_t spirv_size;
    void *default_hlsl;
    void *pssl_hlsl;
    void *again;
    SDL_PropertiesID props;

    (void)args;
    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        return TEST_SKIPPED;
    }

    spirv = compile_spirv((const char *)simple_vert_hlsl, &spirv_size, 0);
    SDLTest_AssertCheck(spirv != NULL, "Compile reference SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    SDLTest_AssertPass("Different compile options keep separate cache entries");
    default_hlsl = transpile_hlsl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(default_hlsl != NULL, "Default HLSL transpilation succeeds (%s)", SDL_GetError());

    props = SDL_CreateProperties();
    SDL_SetBooleanProperty(props, SDL_SHADERCROSS_PROP_SPIRV_PSSL_COMPATIBILITY_BOOLEAN, true);
    pssl_hlsl = transpile_hlsl(spirv, spirv_size, props);
    SDLTest_AssertCheck(pssl_hlsl != NULL, "PSSL-compatible HLSL transpilation succeeds (%s)", SDL_GetError());
    SDL_DestroyProperties(props);

    if (default_hlsl != NULL && pssl_hlsl != NULL) {
        SDLTest_AssertCheck(SDL_strcmp((const char *)default_hlsl, (const char *)pssl_hlsl) != 0,
            "Enabling PSSL compatibility produces a different output");
    }

    /* Re-requesting each option set must return its own first result. */
    again = transpile_hlsl(spirv, spirv_size, 0);
    SDLTest_AssertCheck(again != NULL && default_hlsl != NULL
            && SDL_strcmp((const char *)default_hlsl, (const char *)again) == 0,
        "Default-option cache hit keeps the default-option result");
    SDL_free(again);

    props = SDL_CreateProperties();
    SDL_SetBooleanProperty(props, SDL_SHADERCROSS_PROP_SPIRV_PSSL_COMPATIBILITY_BOOLEAN, true);
    again = transpile_hlsl(spirv, spirv_size, props);
    SDLTest_AssertCheck(again != NULL && pssl_hlsl != NULL
            && SDL_strcmp((const char *)pssl_hlsl, (const char *)again) == 0,
        "PSSL option cache hit keeps the PSSL result instead of the default result");
    SDL_DestroyProperties(props);
    SDL_free(again);

    SDL_free(default_hlsl);
    SDL_free(pssl_hlsl);
    SDL_free(spirv);
    return TEST_COMPLETED;
}

static int SDLCALL shadercross_TranspileCacheInputIsolation(void *args)
{
    void *spirv_a;
    size_t spirv_a_size;
    void *spirv_b;
    size_t spirv_b_size;
    void *msl_a;
    void *msl_b;
    SDL_PropertiesID debug_props;

    (void)args;
    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        return TEST_SKIPPED;
    }

    spirv_a = compile_spirv((const char *)simple_vert_hlsl, &spirv_a_size, 0);
    SDLTest_AssertCheck(spirv_a != NULL, "Compile first SPIR-V input (%s)", SDL_GetError());
    if (spirv_a == NULL) {
        return TEST_ABORTED;
    }

    /* Debug info changes the emitted SPIR-V, giving a second distinct input. */
    debug_props = SDL_CreateProperties();
    SDL_SetBooleanProperty(debug_props, SDL_SHADERCROSS_PROP_SHADER_DEBUG_ENABLE_BOOLEAN, true);
    spirv_b = compile_spirv((const char *)simple_vert_hlsl, &spirv_b_size, debug_props);
    SDL_DestroyProperties(debug_props);
    SDLTest_AssertCheck(spirv_b != NULL, "Compile second SPIR-V input (%s)", SDL_GetError());
    if (spirv_b == NULL) {
        SDL_free(spirv_a);
        return TEST_ABORTED;
    }
    SDLTest_AssertCheck(spirv_a_size != spirv_b_size
            || SDL_memcmp(spirv_a, spirv_b, spirv_a_size) != 0,
        "The two SPIR-V inputs are genuinely different");

    SDLTest_AssertPass("Different SPIR-V inputs keep separate cache entries");
    msl_a = transpile_msl(spirv_a, spirv_a_size, 0);
    msl_b = transpile_msl(spirv_b, spirv_b_size, 0);
    SDLTest_AssertCheck(msl_a != NULL, "First input transpiles successfully (%s)", SDL_GetError());
    SDLTest_AssertCheck(msl_b != NULL, "Second input transpiles successfully (%s)", SDL_GetError());

    /* Each input must keep getting its own result through the cache. */
    if (msl_a != NULL) {
        void *again = transpile_msl(spirv_a, spirv_a_size, 0);
        SDLTest_AssertCheck(again != NULL && SDL_strcmp((const char *)msl_a, (const char *)again) == 0,
            "Cache hit for the first input returns the first input's result");
        SDL_free(again);
    }
    if (msl_b != NULL) {
        void *again = transpile_msl(spirv_b, spirv_b_size, 0);
        SDLTest_AssertCheck(again != NULL && SDL_strcmp((const char *)msl_b, (const char *)again) == 0,
            "Cache hit for the second input returns the second input's result");
        SDL_free(again);
    }

    SDL_free(msl_a);
    SDL_free(msl_b);
    SDL_free(spirv_a);
    SDL_free(spirv_b);
    return TEST_COMPLETED;
}

static int SDLCALL shadercross_TranspileCacheFailureNotCached(void *args)
{
    void *spirv;
    size_t spirv_size;
    void *garbage;
    size_t garbage_size;
    void *result;
    void *valid_result;

    (void)args;
    if (!(SDL_ShaderCross_GetHLSLShaderFormats() & SDL_GPU_SHADERFORMAT_SPIRV)) {
        return TEST_SKIPPED;
    }

    spirv = compile_spirv((const char *)simple_vert_hlsl, &spirv_size, 0);
    SDLTest_AssertCheck(spirv != NULL, "Compile reference SPIR-V (%s)", SDL_GetError());
    if (spirv == NULL) {
        return TEST_ABORTED;
    }

    /* SPIR-V is a stream of 32-bit words; a truncated blob fails to parse. */
    garbage_size = spirv_size > 8 ? spirv_size - 8 : 1;
    garbage = SDL_malloc(garbage_size);
    SDLTest_AssertCheck(garbage != NULL, "Allocate malformed SPIR-V input");
    if (garbage != NULL) {
        SDL_memcpy(garbage, spirv, garbage_size);

        SDLTest_AssertPass("A failed transpilation does not poison later requests");
        result = transpile_msl(garbage, garbage_size, 0);
        SDLTest_AssertCheck(result == NULL, "Malformed SPIR-V fails to transpile as expected");
        SDL_free(result);
        SDL_ClearError();

        result = transpile_msl(garbage, garbage_size, 0);
        SDLTest_AssertCheck(result == NULL, "The malformed input still fails when requested again");
        SDL_free(result);
        SDL_ClearError();

        valid_result = transpile_msl(spirv, spirv_size, 0);
        SDLTest_AssertCheck(valid_result != NULL,
            "A valid request after failures is recomputed and succeeds (%s)", SDL_GetError());
        SDL_free(valid_result);
    }

    SDL_free(garbage);
    SDL_free(spirv);
    return TEST_COMPLETED;
}

static const SDLTest_TestCaseReference shadercrossCacheReuse = {
    shadercross_TranspileCacheReuse, "shadercross_TranspileCacheReuse", "Cached transpilation returns identical results", TEST_ENABLED
};
static const SDLTest_TestCaseReference shadercrossCacheTargetIsolation = {
    shadercross_TranspileCacheTargetIsolation, "shadercross_TranspileCacheTargetIsolation", "Cache entries are isolated by target backend", TEST_ENABLED
};
static const SDLTest_TestCaseReference shadercrossCacheOptionsIsolation = {
    shadercross_TranspileCacheOptionsIsolation, "shadercross_TranspileCacheOptionsIsolation", "Cache entries are isolated by compile options", TEST_ENABLED
};
static const SDLTest_TestCaseReference shadercrossCacheInputIsolation = {
    shadercross_TranspileCacheInputIsolation, "shadercross_TranspileCacheInputIsolation", "Cache entries are isolated by SPIR-V input", TEST_ENABLED
};
static const SDLTest_TestCaseReference shadercrossCacheFailureNotCached = {
    shadercross_TranspileCacheFailureNotCached, "shadercross_TranspileCacheFailureNotCached", "Failed transpilations do not poison later requests", TEST_ENABLED
};

static const SDLTest_TestCaseReference *shadercrossCacheTests[] = {
    &shadercrossCacheReuse,
    &shadercrossCacheTargetIsolation,
    &shadercrossCacheOptionsIsolation,
    &shadercrossCacheInputIsolation,
    &shadercrossCacheFailureNotCached,
    NULL
};

static void SDLCALL setup_shadercross(void **args)
{
    bool result;
    (void) args;
    SDL_ClearError();
    result = SDL_ShaderCross_Init();
    SDLTest_AssertCheck(result, "SDL_ShaderCross_Init() succeeded (%s)", SDL_GetError());
    SDL_ClearError();
}

static void SDLCALL teardown_shadercross(void *args)
{
    (void) args;
    SDL_ShaderCross_Quit();
}

static SDLTest_TestSuiteReference shadercrossCacheTestSuite = {
    "SDL_shadercross_cache",
    setup_shadercross,
    shadercrossCacheTests,
    teardown_shadercross
};

static SDLTest_TestSuiteReference *testSuites[] = {
    &shadercrossCacheTestSuite,
    NULL
};

int main(int argc, char *argv[])
{
    int i;
    int result;
    SDLTest_CommonState *state;
    SDLTest_TestSuiteRunner *runner;

    state = SDLTest_CommonCreateState(argv, 0);
    if (!state) {
        return 1;
    }

    runner = SDLTest_CreateTestSuiteRunner(state, testSuites);

    for (i = 1; i < argc;) {
        int consumed;

        consumed = SDLTest_CommonArg(state, i);
        if (consumed <= 0) {
            const char *options[] = {
                NULL
            };
            SDLTest_CommonLogUsage(state, argv[0], options);
            return 1;
        }
        i += consumed;
    }

    result = SDLTest_ExecuteTestSuiteRunner(runner);

    SDL_Quit();
    SDLTest_DestroyTestSuiteRunner(runner);
    SDLTest_CommonDestroyState(state);
    return result;
}
