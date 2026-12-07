#ifdef __vita__

#include "render/gl_shader.h"
#include "render/vita_shaders_gxp.h"

#include <glad/gl.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <string>

namespace dx {
    namespace {
        constexpr size_t MaxVitaDynamicLights = 3;
        uint32_t vitaBoundVao = 0;
        uint32_t vitaBoundProgram = 0;
        uint32_t vitaBoundTex0 = ~0u;
        uint32_t vitaBoundTex1 = ~0u;
        int vitaBlendMode = -1;
        inline void bindVaoCached(uint32_t vao)
        {
            if (vitaBoundVao != vao) {
                glBindVertexArray(vao);
                vitaBoundVao = vao;
            }
        }
        inline void useProgramCached(uint32_t prog)
        {
            if (vitaBoundProgram != prog) {
                glUseProgram(prog);
                vitaBoundProgram = prog;
            }
        }

        const char* vitaCommonVert = R"(
void main(
    float3 aPosition,
    float2 aUV,
    float2 aLightUV,
    float4 aColor,
    float3 aNormal,
    float3 aFog,
    uniform float4x4 uViewProj,
    uniform float2 uPan,
    uniform float2 uScale,
    uniform float uFullbright,
    uniform float4 uTint,
    out float4 oPosition : POSITION,
    out float2 vUV : TEXCOORD0,
    out float2 vLightUV : TEXCOORD1,
    out float4 vColor : COLOR0,
    out float3 vWorld : TEXCOORD2,
    out float3 vNormal : TEXCOORD3,
    out float3 vFog : TEXCOORD4
) {
    vUV = aUV * uScale + uPan;
    vLightUV = aLightUV;
    vColor = uFullbright > 0.5 ? float4(uTint.rgb, aColor.a * uTint.a) : (aColor * uTint);
    vWorld = aPosition;
    vNormal = aNormal;
    vFog = aFog;
    oPosition = mul(float4(aPosition, 1.0), uViewProj);
}
)";

        const char* vitaDetailVert = R"(
void main(
    float3 aPosition,
    float2 aUV,
    float2 aLightUV,
    float4 aColor,
    float3 aNormal,
    float3 aFog,
    uniform float4x4 uViewProj,
    uniform float2 uPan,
    uniform float2 uScale,
    uniform float3 uEye,
    uniform float3 uForward,
    uniform float uDetailDistance,
    out float4 oPosition : POSITION,
    out float2 vUV : TEXCOORD0,
    out float2 vLightUV : TEXCOORD1,
    out float4 vColor : COLOR0
) {
    vUV = aUV * uScale + uPan;
    vLightUV = aLightUV;
    float depth = dot(aPosition - uEye, uForward);
    float fade = floor((1.0 - clamp(depth, 0.0, uDetailDistance) / uDetailDistance) * 128.0 + 0.5) / 255.0;
    vColor = float4(128.0 / 255.0, 128.0 / 255.0, 128.0 / 255.0, fade);
    oPosition = mul(float4(aPosition, 1.0), uViewProj);
}
)";

        // Variant 0: Opaque Lightmapped (hot path, branch-free, no discard, half precision for SGX543)
        const char* vitaLightmapFrag = R"(
half4 main(
    float2 vUV : TEXCOORD0,
    float2 vLightUV : TEXCOORD1,
    half4 vColor : COLOR0,
    half3 vFog : TEXCOORD4,
    uniform sampler2D uTexture : TEXUNIT0,
    uniform sampler2D uLightmap : TEXUNIT1
) : COLOR {
    half4 col = vColor * half4(tex2D(uTexture, vUV));
    half3 lm = half3(tex2D(uLightmap, vLightUV).rgb);
    col.rgb *= min(lm, half3(0.99607843h, 0.99607843h, 0.99607843h)) * 2.0h;
    return half4(saturate(col.rgb + vFog), col.a);
}
)";

        // Variant 1: AlphaTest Lightmapped
        const char* vitaLightmapAlphaFrag = R"(
half4 main(
    float2 vUV : TEXCOORD0,
    float2 vLightUV : TEXCOORD1,
    half4 vColor : COLOR0,
    half3 vFog : TEXCOORD4,
    uniform sampler2D uTexture : TEXUNIT0,
    uniform sampler2D uLightmap : TEXUNIT1
) : COLOR {
    half4 col = vColor * half4(tex2D(uTexture, vUV));
    if (col.a < 0.5h) {
        discard;
    }
    half3 lm = half3(tex2D(uLightmap, vLightUV).rgb);
    col.rgb *= min(lm, half3(0.99607843h, 0.99607843h, 0.99607843h)) * 2.0h;
    return half4(saturate(col.rgb + vFog), col.a);
}
)";

        // Variant 2: Opaque Textured / Unlit / 2D UI (no discard, no lightmap)
        const char* vitaBasicFrag = R"(
half4 main(
    float2 vUV : TEXCOORD0,
    half4 vColor : COLOR0,
    half3 vFog : TEXCOORD4,
    uniform float uTextured,
    uniform sampler2D uTexture : TEXUNIT0
) : COLOR {
    half4 tex = uTextured > 0.5 ? half4(tex2D(uTexture, vUV)) : half4(1.0h, 1.0h, 1.0h, 1.0h);
    half4 col = vColor * tex;
    return half4(saturate(col.rgb + vFog), col.a);
}
)";

        // Variant 3: AlphaTest Textured / 2D Masked UI
        const char* vitaBasicAlphaFrag = R"(
half4 main(
    float2 vUV : TEXCOORD0,
    half4 vColor : COLOR0,
    half3 vFog : TEXCOORD4,
    uniform float uTextured,
    uniform sampler2D uTexture : TEXUNIT0
) : COLOR {
    half4 tex = uTextured > 0.5 ? half4(tex2D(uTexture, vUV)) : half4(1.0h, 1.0h, 1.0h, 1.0h);
    half4 col = vColor * tex;
    if (col.a < 0.5h) {
        discard;
    }
    return half4(saturate(col.rgb + vFog), col.a);
}
)";

        // Variant 4: Opaque Dynamic Lit (capped at 3 dynamic lights, NO discard so PowerVR HSR stays active!)
        const char* vitaDynamicOpaqueFrag = R"(
float4 main(
    float2 vUV : TEXCOORD0,
    float2 vLightUV : TEXCOORD1,
    float4 vColor : COLOR0,
    float3 vWorld : TEXCOORD2,
    float3 vNormal : TEXCOORD3,
    float3 vFog : TEXCOORD4,
    uniform float uTextured,
    uniform float uHasLightmap,
    uniform float4 uTint,
    uniform int uLightCount,
    uniform float4 uLightPosition[3],
    uniform float4 uLightColor[3],
    uniform float4 uLightDirection[3],
    uniform sampler2D uTexture : TEXUNIT0,
    uniform sampler2D uLightmap : TEXUNIT1
) : COLOR {
    float4 tex = uTextured > 0.5 ? tex2D(uTexture, vUV) : float4(1.0, 1.0, 1.0, 1.0);
    float4 col = vColor * tex;
    float3 normal = normalize(vNormal);
    float3 dyn = float3(0.0, 0.0, 0.0);
    for (int i = 0; i < 3; i++) {
        if (i >= uLightCount) {
            break;
        }
        float3 delta = uLightPosition[i].xyz - vWorld;
        float radius = uLightPosition[i].w;
        float d2 = dot(delta, delta);
        float r2 = radius * radius;
        if (d2 >= r2) {
            continue;
        }
        float v = sqrt(d2 / r2);
        float falloff = 1.0 + 2.0 * v * v * v - 3.0 * v * v;
        float3 dir = delta * rsqrt(d2 + 0.0001);
        float atten = falloff * abs(dot(dir, normal));
        if (uLightDirection[i].w < 1.0) {
            float cosine = dot(dir, uLightDirection[i].xyz);
            if (cosine <= uLightDirection[i].w) {
                continue;
            }
            float spot = (cosine - uLightDirection[i].w) / (1.0 - uLightDirection[i].w);
            atten *= spot * spot;
        }
        dyn += uLightColor[i].rgb * atten;
    }
    if (uHasLightmap > 0.5) {
        float3 lm = tex2D(uLightmap, vLightUV).rgb;
        col.rgb *= min(lm + dyn, float3(0.99607843, 0.99607843, 0.99607843)) * 2.0;
    } else {
        col.rgb += tex.rgb * uTint.rgb * dyn * 2.0;
    }
    return float4(saturate(col.rgb + vFog), col.a);
}
)";

        // Variant 6: AlphaTest Dynamic Lit (capped at 3 dynamic lights)
        const char* vitaDynamicAlphaFrag = R"(
float4 main(
    float2 vUV : TEXCOORD0,
    float2 vLightUV : TEXCOORD1,
    float4 vColor : COLOR0,
    float3 vWorld : TEXCOORD2,
    float3 vNormal : TEXCOORD3,
    float3 vFog : TEXCOORD4,
    uniform float uTextured,
    uniform float uHasLightmap,
    uniform float4 uTint,
    uniform int uLightCount,
    uniform float4 uLightPosition[3],
    uniform float4 uLightColor[3],
    uniform float4 uLightDirection[3],
    uniform sampler2D uTexture : TEXUNIT0,
    uniform sampler2D uLightmap : TEXUNIT1
) : COLOR {
    float4 tex = uTextured > 0.5 ? tex2D(uTexture, vUV) : float4(1.0, 1.0, 1.0, 1.0);
    float4 col = vColor * tex;
    if (col.a < 0.5) {
        discard;
    }
    float3 normal = normalize(vNormal);
    float3 dyn = float3(0.0, 0.0, 0.0);
    for (int i = 0; i < 3; i++) {
        if (i >= uLightCount) {
            break;
        }
        float3 delta = uLightPosition[i].xyz - vWorld;
        float radius = uLightPosition[i].w;
        float d2 = dot(delta, delta);
        float r2 = radius * radius;
        if (d2 >= r2) {
            continue;
        }
        float v = sqrt(d2 / r2);
        float falloff = 1.0 + 2.0 * v * v * v - 3.0 * v * v;
        float3 dir = delta * rsqrt(d2 + 0.0001);
        float atten = falloff * abs(dot(dir, normal));
        if (uLightDirection[i].w < 1.0) {
            float cosine = dot(dir, uLightDirection[i].xyz);
            if (cosine <= uLightDirection[i].w) {
                continue;
            }
            float spot = (cosine - uLightDirection[i].w) / (1.0 - uLightDirection[i].w);
            atten *= spot * spot;
        }
        dyn += uLightColor[i].rgb * atten;
    }
    if (uHasLightmap > 0.5) {
        float3 lm = tex2D(uLightmap, vLightUV).rgb;
        col.rgb *= min(lm + dyn, float3(0.99607843, 0.99607843, 0.99607843)) * 2.0;
    } else {
        col.rgb += tex.rgb * uTint.rgb * dyn * 2.0;
    }
    return float4(saturate(col.rgb + vFog), col.a);
}
)";

        // Variant 5: Detail Texture or Volumetric Fog pass
        const char* vitaDetailFogFrag = R"(
float4 main(
    float2 vUV : TEXCOORD0,
    float2 vLightUV : TEXCOORD1,
    float4 vColor : COLOR0,
    uniform float uIsFog,
    uniform sampler2D uTexture : TEXUNIT0,
    uniform sampler2D uLightmap : TEXUNIT1
) : COLOR {
    if (uIsFog > 0.5) {
        return tex2D(uLightmap, vLightUV);
    }
    return float4(lerp(vColor.rgb, tex2D(uTexture, vUV).rgb, vColor.a), 1.0);
}
)";

        extern "C" void vglShaderGxpBinary(GLsizei count, const GLuint* handles, const void* binary, GLsizei length);

        GLuint loadGxp(GLenum type, const uint8_t* data, size_t size)
        {
            GLuint shader = glCreateShader(type);
            vglShaderGxpBinary(1, &shader, data, static_cast<GLsizei>(size));
            return shader;
        }

        GLuint linkGxp(const uint8_t* vertData, size_t vertSize, const uint8_t* fragData, size_t fragSize)
        {
            GLuint vert = loadGxp(GL_VERTEX_SHADER, vertData, vertSize);
            GLuint frag = loadGxp(GL_FRAGMENT_SHADER, fragData, fragSize);
            GLuint prog = glCreateProgram();
            glAttachShader(prog, vert);
            glAttachShader(prog, frag);
            glBindAttribLocation(prog, 0, "aPosition");
            glBindAttribLocation(prog, 1, "aUV");
            glBindAttribLocation(prog, 2, "aLightUV");
            glBindAttribLocation(prog, 3, "aColor");
            glBindAttribLocation(prog, 4, "aNormal");
            glBindAttribLocation(prog, 5, "aFog");
            glLinkProgram(prog);
            glDeleteShader(vert);
            glDeleteShader(frag);
            GLint ok = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[2048] = {};
                glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
                throw std::runtime_error(std::string("vitaGL GXP program link failed: ") + log);
            }
            return prog;
        }

        struct GxpBlob {
            const uint8_t* data;
            size_t size;
        };

        GxpBlob vitaVertGxp(int32_t variant)
        {
            if (variant == 5) {
                return { vita_gxp::vitaDetailVert_gxp, vita_gxp::vitaDetailVert_gxp_size };
            }
            if (variant == 7 || variant == 8) {
                return { vita_gxp::vitaMeshVert_gxp, vita_gxp::vitaMeshVert_gxp_size };
            }
            return { vita_gxp::vitaCommonVert_gxp, vita_gxp::vitaCommonVert_gxp_size };
        }

        GxpBlob vitaFragGxp(int32_t variant)
        {
            switch (variant) {
            case 0: return { vita_gxp::vitaLightmapFrag_gxp, vita_gxp::vitaLightmapFrag_gxp_size };
            case 1: return { vita_gxp::vitaLightmapAlphaFrag_gxp, vita_gxp::vitaLightmapAlphaFrag_gxp_size };
            case 2: return { vita_gxp::vitaBasicFrag_gxp, vita_gxp::vitaBasicFrag_gxp_size };
            case 3: return { vita_gxp::vitaBasicAlphaFrag_gxp, vita_gxp::vitaBasicAlphaFrag_gxp_size };
            case 4: return { vita_gxp::vitaDynamicOpaqueFrag_gxp, vita_gxp::vitaDynamicOpaqueFrag_gxp_size };
            case 5: return { vita_gxp::vitaDetailFogFrag_gxp, vita_gxp::vitaDetailFogFrag_gxp_size };
            case 6: return { vita_gxp::vitaDynamicAlphaFrag_gxp, vita_gxp::vitaDynamicAlphaFrag_gxp_size };
            case 7: return { vita_gxp::vitaBasicFrag_gxp, vita_gxp::vitaBasicFrag_gxp_size };
            case 8: return { vita_gxp::vitaBasicAlphaFrag_gxp, vita_gxp::vitaBasicAlphaFrag_gxp_size };
            default: return { vita_gxp::vitaBasicFrag_gxp, vita_gxp::vitaBasicFrag_gxp_size };
            }
        }

        int32_t chooseVariant(int32_t flags)
        {
            if ((flags & SHADER_GpuMesh) != 0) {
                return (flags & SHADER_AlphaTest) != 0 ? 8 : 7;
            }
            if ((flags & (SHADER_Detail | SHADER_Fog)) != 0) {
                return 5;
            }
            bool alpha = (flags & SHADER_AlphaTest) != 0;
            if ((flags & SHADER_Dynamic) != 0) {
                return alpha ? 6 : 4;
            }
            bool hasLm = (flags & SHADER_Lightmap) != 0;
            if (hasLm) {
                return alpha ? 1 : 0;
            }
            return alpha ? 3 : 2;
        }
    }

    namespace {
        const char* vitaVertSource(int32_t variant)
        {
            return variant == 5 ? vitaDetailVert : vitaCommonVert;
        }

        const char* vitaFragSource(int32_t variant)
        {
            switch (variant) {
            case 0: return vitaLightmapFrag;
            case 1: return vitaLightmapAlphaFrag;
            case 2: return vitaBasicFrag;
            case 3: return vitaBasicAlphaFrag;
            case 4: return vitaDynamicOpaqueFrag;
            case 5: return vitaDetailFogFrag;
            case 6: return vitaDynamicAlphaFrag;
            default: return vitaBasicFrag;
            }
        }
    }

    UberShader::UberShader()
    {
        // All 7 shader variants are precompiled offline to .gxp via psp2cgc (-O4 -fastmath -fastprecision).
        // Load all of them at boot (< 5ms total, zero runtime SceShaccCg stalls in gameplay).
        for (int32_t i = 0; i < ProgramCount; i++) {
            GxpBlob vb = vitaVertGxp(i);
            GxpBlob fb = vitaFragGxp(i);
            GLuint prog = linkGxp(vb.data, vb.size, fb.data, fb.size);
            programs[i] = prog;
            Locations& loc = locations[i];
            loc.viewProj = glGetUniformLocation(prog, "uViewProj");
            loc.pan = glGetUniformLocation(prog, "uPan");
            loc.scale = glGetUniformLocation(prog, "uScale");
            loc.tint = glGetUniformLocation(prog, "uTint");
            loc.lightCount = glGetUniformLocation(prog, "uLightCount");
            loc.lightPosition = glGetUniformLocation(prog, "uLightPosition");
            loc.lightColor = glGetUniformLocation(prog, "uLightColor");
            loc.lightDirection = glGetUniformLocation(prog, "uLightDirection");
            loc.eye = glGetUniformLocation(prog, "uEye");
            loc.forward = glGetUniformLocation(prog, "uForward");
            loc.textured = glGetUniformLocation(prog, "uTextured");
            loc.fullbright = glGetUniformLocation(prog, "uFullbright");
            loc.hasLightmap = glGetUniformLocation(prog, "uHasLightmap");
            loc.alphaTest = glGetUniformLocation(prog, "uAlphaTest");
            loc.detailDistance = glGetUniformLocation(prog, "uDetailDistance");
            loc.isFog = glGetUniformLocation(prog, "uIsFog");
            loc.modelOrigin = glGetUniformLocation(prog, "uModelOrigin");
            loc.modelX = glGetUniformLocation(prog, "uModelX");
            loc.modelY = glGetUniformLocation(prog, "uModelY");
            loc.modelZ = glGetUniformLocation(prog, "uModelZ");
            loc.ambient = glGetUniformLocation(prog, "uAmbient");
            loc.meshParams = glGetUniformLocation(prog, "uMeshParams");
            loc.meshLightCount = glGetUniformLocation(prog, "uMeshLightCount");
            loc.meshLightPos = glGetUniformLocation(prog, "uMeshLightPos");
            loc.meshLightColor = glGetUniformLocation(prog, "uMeshLightColor");

            glUseProgram(prog);
            vitaBoundProgram = prog;
            GLint texLoc = glGetUniformLocation(prog, "uTexture");
            if (texLoc >= 0) {
                glUniform1i(texLoc, 0);
            }
            GLint lmLoc = glGetUniformLocation(prog, "uLightmap");
            if (lmLoc >= 0) {
                glUniform1i(lmLoc, 1);
            }
            current = i;
            sendState();
            stale[i] = false;
        }
        current = 2;
        useProgramCached(programs[current]);

        glGenVertexArrays(StreamRingCount, streamVaos);
        glGenBuffers(StreamRingCount, streamVbos);
        for (int32_t i = 0; i < StreamRingCount; i++) {
            streamCapacities[i] = size_t { 2 } << 20;
            glBindVertexArray(streamVaos[i]);
            glBindBuffer(GL_ARRAY_BUFFER, streamVbos[i]);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(streamCapacities[i]), nullptr, GL_STREAM_DRAW);
            setupAttributes();
        }
        streamSlot = 0;
        streamVao = streamVaos[0];
        streamVbo = streamVbos[0];
        streamCapacity = streamCapacities[0];
        streamOffset = 0;
    }

    UberShader::~UberShader()
    {
        glDeleteBuffers(StreamRingCount, streamVbos);
        glDeleteVertexArrays(StreamRingCount, streamVaos);
        for (uint32_t prog : programs) {
            if (prog) {
                glDeleteProgram(prog);
            }
        }
    }

    void UberShader::beginFrame()
    {
        streamSlot = (streamSlot + 1) % StreamRingCount;
        streamVao = streamVaos[streamSlot];
        streamVbo = streamVbos[streamSlot];
        streamCapacity = streamCapacities[streamSlot];
        streamOffset = 0;
        vitaBoundTex1 = ~0u;
        vitaBlendMode = -1;
    }

    void UberShader::setupAttributes()
    {
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GLVertex), reinterpret_cast<const void*>(offsetof(GLVertex, x)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GLVertex), reinterpret_cast<const void*>(offsetof(GLVertex, u)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GLVertex), reinterpret_cast<const void*>(offsetof(GLVertex, lu)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(GLVertex), reinterpret_cast<const void*>(offsetof(GLVertex, r)));
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, sizeof(GLVertex), reinterpret_cast<const void*>(offsetof(GLVertex, nx)));
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 3, GL_FLOAT, GL_FALSE, sizeof(GLVertex), reinterpret_cast<const void*>(offsetof(GLVertex, fogR)));
    }

    void UberShader::use()
    {
        useProgramCached(programs[current]);
    }

    void UberShader::select(int32_t index)
    {
        if (programs[index] == 0) {
            GxpBlob vb = vitaVertGxp(index);
            GxpBlob fb = vitaFragGxp(index);
            GLuint prog = linkGxp(vb.data, vb.size, fb.data, fb.size);
            programs[index] = prog;
            Locations& loc = locations[index];
            loc.viewProj = glGetUniformLocation(prog, "uViewProj");
            loc.pan = glGetUniformLocation(prog, "uPan");
            loc.scale = glGetUniformLocation(prog, "uScale");
            loc.tint = glGetUniformLocation(prog, "uTint");
            loc.lightCount = glGetUniformLocation(prog, "uLightCount");
            loc.lightPosition = glGetUniformLocation(prog, "uLightPosition");
            loc.lightColor = glGetUniformLocation(prog, "uLightColor");
            loc.lightDirection = glGetUniformLocation(prog, "uLightDirection");
            loc.eye = glGetUniformLocation(prog, "uEye");
            loc.forward = glGetUniformLocation(prog, "uForward");
            loc.textured = glGetUniformLocation(prog, "uTextured");
            loc.fullbright = glGetUniformLocation(prog, "uFullbright");
            loc.hasLightmap = glGetUniformLocation(prog, "uHasLightmap");
            loc.alphaTest = glGetUniformLocation(prog, "uAlphaTest");
            loc.detailDistance = glGetUniformLocation(prog, "uDetailDistance");
            loc.isFog = glGetUniformLocation(prog, "uIsFog");
            loc.modelOrigin = glGetUniformLocation(prog, "uModelOrigin");
            loc.modelX = glGetUniformLocation(prog, "uModelX");
            loc.modelY = glGetUniformLocation(prog, "uModelY");
            loc.modelZ = glGetUniformLocation(prog, "uModelZ");
            loc.ambient = glGetUniformLocation(prog, "uAmbient");
            loc.meshParams = glGetUniformLocation(prog, "uMeshParams");
            loc.meshLightCount = glGetUniformLocation(prog, "uMeshLightCount");
            loc.meshLightPos = glGetUniformLocation(prog, "uMeshLightPos");
            loc.meshLightColor = glGetUniformLocation(prog, "uMeshLightColor");
            glUseProgram(prog);
            vitaBoundProgram = prog;
            GLint texLoc = glGetUniformLocation(prog, "uTexture");
            if (texLoc >= 0) {
                glUniform1i(texLoc, 0);
            }
            GLint lmLoc = glGetUniformLocation(prog, "uLightmap");
            if (lmLoc >= 0) {
                glUniform1i(lmLoc, 1);
            }
            stale[index] = true;
        }
        if (index == current) {
            useProgramCached(programs[current]);
            return;
        }
        current = index;
        useProgramCached(programs[current]);
        if (stale[current]) {
            sendState();
            stale[current] = false;
        }
    }

    void UberShader::sendState()
    {
        const Locations& loc = locations[current];
        if (loc.viewProj >= 0) {
            glUniformMatrix4fv(loc.viewProj, 1, GL_FALSE, state.viewProj.data());
        }
        if (loc.pan >= 0) {
            glUniform2fv(loc.pan, 1, state.pan);
        }
        if (loc.scale >= 0) {
            glUniform2fv(loc.scale, 1, state.scale);
        }
        if (loc.tint >= 0) {
            glUniform4fv(loc.tint, 1, state.tint);
        }
        if (loc.textured >= 0) {
            glUniform1f(loc.textured, (state.flags & SHADER_Textured) ? 1.0f : 0.0f);
        }
        if (loc.fullbright >= 0) {
            glUniform1f(loc.fullbright, (state.flags & SHADER_Fullbright) ? 1.0f : 0.0f);
        }
        if (loc.hasLightmap >= 0) {
            glUniform1f(loc.hasLightmap, (state.flags & SHADER_Lightmap) ? 1.0f : 0.0f);
        }
        if (loc.alphaTest >= 0) {
            glUniform1f(loc.alphaTest, (state.flags & SHADER_AlphaTest) ? 1.0f : 0.0f);
        }
        if (loc.isFog >= 0) {
            glUniform1f(loc.isFog, (state.flags & SHADER_Fog) ? 1.0f : 0.0f);
        }
        if (loc.detailDistance >= 0) {
            glUniform1f(loc.detailDistance, state.detailDistance);
        }
        if (loc.eye >= 0) {
            glUniform3fv(loc.eye, 1, state.eye);
        }
        if (loc.forward >= 0) {
            glUniform3fv(loc.forward, 1, state.forward);
        }
        if (loc.lightCount >= 0) {
            int32_t clamped = std::min(state.lightCount, static_cast<int32_t>(MaxVitaDynamicLights));
            glUniform1i(loc.lightCount, clamped);
            if (loc.lightPosition >= 0) {
                glUniform4fv(loc.lightPosition, static_cast<GLsizei>(MaxVitaDynamicLights), state.lightPositions);
            }
            if (loc.lightColor >= 0) {
                glUniform4fv(loc.lightColor, static_cast<GLsizei>(MaxVitaDynamicLights), state.lightColors);
            }
            if (loc.lightDirection >= 0) {
                glUniform4fv(loc.lightDirection, static_cast<GLsizei>(MaxVitaDynamicLights), state.lightDirections);
            }
        }
        if (loc.modelOrigin >= 0) {
            glUniform3fv(loc.modelOrigin, 1, state.mesh.origin);
            glUniform3fv(loc.modelX, 1, state.mesh.xAxis);
            glUniform3fv(loc.modelY, 1, state.mesh.yAxis);
            glUniform3fv(loc.modelZ, 1, state.mesh.zAxis);
            if (loc.eye >= 0) {
                glUniform3fv(loc.eye, 1, state.mesh.eye);
            }
            glUniform3fv(loc.ambient, 1, state.mesh.ambient);
            glUniform4fv(loc.meshParams, 1, state.mesh.params);
            glUniform1i(loc.meshLightCount, state.mesh.lightCount);
            if (state.mesh.lightCount > 0) {
                glUniform4fv(loc.meshLightPos, 4, state.mesh.lightPos);
                glUniform4fv(loc.meshLightColor, 4, state.mesh.lightColor);
            }
        }
    }

    void UberShader::setMeshUniforms(const GpuMeshUniforms& uniforms)
    {
        state.mesh = uniforms;
        if (current != 7) {
            stale[7] = true;
        }
        if (current != 8) {
            stale[8] = true;
        }
        const Locations& loc = locations[current];
        if (loc.modelOrigin >= 0) {
            glUniform3fv(loc.modelOrigin, 1, uniforms.origin);
            glUniform3fv(loc.modelX, 1, uniforms.xAxis);
            glUniform3fv(loc.modelY, 1, uniforms.yAxis);
            glUniform3fv(loc.modelZ, 1, uniforms.zAxis);
            if (loc.eye >= 0) {
                glUniform3fv(loc.eye, 1, uniforms.eye);
            }
            glUniform3fv(loc.ambient, 1, uniforms.ambient);
            glUniform4fv(loc.meshParams, 1, uniforms.params);
            glUniform1i(loc.meshLightCount, uniforms.lightCount);
            if (uniforms.lightCount > 0) {
                glUniform4fv(loc.meshLightPos, 4, uniforms.lightPos);
                glUniform4fv(loc.meshLightColor, 4, uniforms.lightColor);
            }
        }
    }

    void UberShader::setViewProj(const Mat4& matrix)
    {
        if (std::memcmp(state.viewProj.data(), matrix.data(), sizeof(float) * 16) == 0) {
            return;
        }
        state.viewProj = matrix;
        for (int32_t i = 0; i < ProgramCount; i++) {
            if (i != current) {
                stale[i] = true;
            }
        }
        if (locations[current].viewProj >= 0) {
            glUniformMatrix4fv(locations[current].viewProj, 1, GL_FALSE, matrix.data());
        }
    }

    void UberShader::setQuality(bool, float detailDistance)
    {
        state.detailDistance = detailDistance;
        stale[5] = true;
        if (current == 5 && locations[5].detailDistance >= 0) {
            glUniform1f(locations[5].detailDistance, detailDistance);
        }
    }

    void UberShader::setFlags(int32_t flags)
    {
        if (flags == state.flags && programs[current] != 0) {
            int32_t target = chooseVariant(flags);
            if (target == current) {
                useProgramCached(programs[current]);
                return;
            }
        }
        state.flags = flags;
        int32_t target = chooseVariant(flags);
        select(target);
        for (int32_t i = 0; i < ProgramCount; i++) {
            if (i != current) {
                stale[i] = true;
            }
        }
        const Locations& loc = locations[current];
        if (loc.textured >= 0) {
            glUniform1f(loc.textured, (flags & SHADER_Textured) ? 1.0f : 0.0f);
        }
        if (loc.fullbright >= 0) {
            glUniform1f(loc.fullbright, (flags & SHADER_Fullbright) ? 1.0f : 0.0f);
        }
        if (loc.hasLightmap >= 0) {
            glUniform1f(loc.hasLightmap, (flags & SHADER_Lightmap) ? 1.0f : 0.0f);
        }
        if (loc.alphaTest >= 0) {
            glUniform1f(loc.alphaTest, (flags & SHADER_AlphaTest) ? 1.0f : 0.0f);
        }
        if (loc.isFog >= 0) {
            glUniform1f(loc.isFog, (flags & SHADER_Fog) ? 1.0f : 0.0f);
        }
    }

    void UberShader::setPan(float u, float v)
    {
        if (u == state.pan[0] && v == state.pan[1]) {
            return;
        }
        state.pan[0] = u;
        state.pan[1] = v;
        for (int32_t i = 0; i < ProgramCount; i++) {
            if (i != current) {
                stale[i] = true;
            }
        }
        if (locations[current].pan >= 0) {
            glUniform2f(locations[current].pan, u, v);
        }
    }

    void UberShader::setScale(float u, float v)
    {
        if (u == state.scale[0] && v == state.scale[1]) {
            return;
        }
        state.scale[0] = u;
        state.scale[1] = v;
        for (int32_t i = 0; i < ProgramCount; i++) {
            if (i != current) {
                stale[i] = true;
            }
        }
        if (locations[current].scale >= 0) {
            glUniform2f(locations[current].scale, u, v);
        }
    }

    void UberShader::setEye(const Vector& eye, const Vector& forward)
    {
        state.eye[0] = eye.x;
        state.eye[1] = eye.y;
        state.eye[2] = eye.z;
        state.forward[0] = forward.x;
        state.forward[1] = forward.y;
        state.forward[2] = forward.z;
        stale[5] = true;
        if (current == 5) {
            if (locations[5].eye >= 0) {
                glUniform3f(locations[5].eye, eye.x, eye.y, eye.z);
            }
            if (locations[5].forward >= 0) {
                glUniform3f(locations[5].forward, forward.x, forward.y, forward.z);
            }
        }
    }

    void UberShader::setClipPlanes(const float*, int32_t)
    {
        // Omitted on Vita prototype to preserve SGX543 HSR (no discard in opaque shaders)
    }

    void UberShader::setOcclusion(float)
    {
        // SSAO disabled on Vita
    }

    void UberShader::setTint(float r, float g, float b, float a)
    {
        if (r == state.tint[0] && g == state.tint[1] && b == state.tint[2] && a == state.tint[3]) {
            return;
        }
        state.tint[0] = r;
        state.tint[1] = g;
        state.tint[2] = b;
        state.tint[3] = a;
        for (int32_t i = 0; i < ProgramCount; i++) {
            if (i != current) {
                stale[i] = true;
            }
        }
        if (locations[current].tint >= 0) {
            glUniform4f(locations[current].tint, r, g, b, a);
        }
    }

    void UberShader::setBlend(BlendMode mode)
    {
        int m = static_cast<int>(mode);
        if (vitaBlendMode == m) {
            return;
        }
        vitaBlendMode = m;
        switch (mode) {
        case BlendMode::Opaque:
        case BlendMode::Masked:
            glDisable(GL_BLEND);
            glDepthMask(GL_TRUE);
            break;
        case BlendMode::Translucent:
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR);
            glDepthMask(GL_FALSE);
            break;
        case BlendMode::Modulated:
            glEnable(GL_BLEND);
            glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR);
            glDepthMask(GL_FALSE);
            break;
        case BlendMode::Alpha:
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
            break;
        case BlendMode::Highlight:
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
            break;
        }
    }

    void UberShader::setDynamicLights(const std::vector<DynamicLight>& lights)
    {
        float* positions = state.lightPositions;
        float* colors = state.lightColors;
        float* directions = state.lightDirections;
        size_t count = std::min(lights.size(), MaxVitaDynamicLights);
        for (size_t i = 0; i < count; i++) {
            const DynamicLight& light = lights[i];
            positions[i * 4 + 0] = light.location.x;
            positions[i * 4 + 1] = light.location.y;
            positions[i * 4 + 2] = light.location.z;
            positions[i * 4 + 3] = light.radius;
            colors[i * 4 + 0] = light.color.x;
            colors[i * 4 + 1] = light.color.y;
            colors[i * 4 + 2] = light.color.z;
            colors[i * 4 + 3] = 0.0f;
            directions[i * 4 + 0] = light.direction.x;
            directions[i * 4 + 1] = light.direction.y;
            directions[i * 4 + 2] = light.direction.z;
            directions[i * 4 + 3] = light.cone;
        }
        state.lightCount = static_cast<int32_t>(count);
        stale[4] = true;
        stale[6] = true;
        if (current == 4 || current == 6) {
            const Locations& loc = locations[current];
            if (loc.lightCount >= 0) {
                glUniform1i(loc.lightCount, state.lightCount);
            }
            if (loc.lightPosition >= 0) {
                glUniform4fv(loc.lightPosition, static_cast<GLsizei>(MaxVitaDynamicLights), positions);
            }
            if (loc.lightColor >= 0) {
                glUniform4fv(loc.lightColor, static_cast<GLsizei>(MaxVitaDynamicLights), colors);
            }
            if (loc.lightDirection >= 0) {
                glUniform4fv(loc.lightDirection, static_cast<GLsizei>(MaxVitaDynamicLights), directions);
            }
        }
    }

    void UberShader::bindTexture(uint32_t texture)
    {
        glBindTexture(GL_TEXTURE_2D, texture);
    }

    void UberShader::bindLightmap(uint32_t texture)
    {
        if (vitaBoundTex1 != texture) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, texture);
            glActiveTexture(GL_TEXTURE0);
            vitaBoundTex1 = texture;
        }
    }

    int32_t UberShader::stream(const std::vector<GLVertex>& vertices)
    {
        size_t bytes = vertices.size() * sizeof(GLVertex);
        bindVaoCached(streamVao);
        glBindBuffer(GL_ARRAY_BUFFER, streamVbo);
        if (bytes > streamCapacity) {
            streamCapacity = std::max(bytes, size_t { 2 } << 20);
            streamCapacities[streamSlot] = streamCapacity;
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(streamCapacity), nullptr, GL_STREAM_DRAW);
            streamOffset = 0;
        } else if (streamOffset + bytes > streamCapacity) {
            // Grow this frame's slot if a single frame ever exceeds 2MB so we never overwrite earlier draws in the same frame
            streamCapacity = std::max(streamCapacity * 2, streamOffset + bytes);
            streamCapacities[streamSlot] = streamCapacity;
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(streamCapacity), nullptr, GL_STREAM_DRAW);
            streamOffset = 0;
        }
        // Use unsynchronized map without INVALIDATE bits to avoid vitaGL reallocating & copying the entire 4MB buffer per draw
        void* dst = glMapBufferRange(GL_ARRAY_BUFFER, static_cast<GLintptr>(streamOffset), static_cast<GLsizeiptr>(bytes), GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (dst) {
            std::memcpy(dst, vertices.data(), bytes);
            glUnmapBuffer(GL_ARRAY_BUFFER);
        }
        int32_t first = static_cast<int32_t>(streamOffset / sizeof(GLVertex));
        streamOffset += bytes;
        return first;
    }

    void UberShader::draw(const std::vector<GLVertex>& vertices, uint32_t primitive)
    {
        if (vertices.empty()) {
            return;
        }
        int32_t first = stream(vertices);
        glDrawArrays(primitive, first, static_cast<GLsizei>(vertices.size()));
    }

    void UberShader::upload(const std::vector<GLVertex>& vertices)
    {
        uploadBase = stream(vertices);
    }

    void UberShader::drawRange(int32_t first, int32_t count)
    {
        bindVaoCached(streamVao);
        glDrawArrays(GL_TRIANGLES, uploadBase + first, count);
    }

    uint32_t UberShader::createStatic(const std::vector<GLVertex>& vertices, uint32_t& buffer)
    {
        GLuint vao = 0;
        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &buffer);
        vitaBoundVao = 0;
        bindVaoCached(vao);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertices.size() * sizeof(GLVertex)), vertices.data(), GL_STATIC_DRAW);
        setupAttributes();
        return vao;
    }

    void UberShader::bindStatic(uint32_t vao)
    {
        bindVaoCached(vao);
    }

    void UberShader::drawStatic(uint32_t vao, int32_t first, int32_t count)
    {
        bindVaoCached(vao);
        glDrawArrays(GL_TRIANGLES, first, count);
    }

    void UberShader::drawStaticRanges(uint32_t vao, const int32_t* firsts, const int32_t* counts, int32_t ranges)
    {
        bindVaoCached(vao);
        if (ranges == 1) {
            glDrawArrays(GL_TRIANGLES, firsts[0], counts[0]);
            return;
        }
        glMultiDrawArrays(GL_TRIANGLES, firsts, counts, ranges);
    }

    // No-op post-processing passes on PS Vita (direct-to-backbuffer rendering at 111 MHz stock GPU)
    GammaPass::GammaPass() = default;
    GammaPass::~GammaPass() = default;
    void GammaPass::resize(int, int) {}
    void GammaPass::draw(int, int, float) {}
    void GammaPass::apply(int, int, float) {}
    void GammaPass::bindTarget(int, int) {}
    void GammaPass::resolve(int, int, float) {}

    namespace {
        constexpr int VitaSceneWidth = 640;
        constexpr int VitaSceneHeight = 368;

        const char* vitaBlitVert = R"(
void main(
    float2 aPos,
    float2 aUV,
    out float4 oPosition : POSITION,
    out float2 vUV : TEXCOORD0
) {
    vUV = aUV;
    oPosition = float4(aPos, 0.0, 1.0);
}
)";

        const char* vitaBlitFrag = R"(
half4 main(
    float2 vUV : TEXCOORD0,
    uniform sampler2D uTex : TEXUNIT0
) : COLOR {
    return half4(tex2D(uTex, vUV));
}
)";
    }

    ScenePass::ScenePass() = default;
    ScenePass::~ScenePass()
    {
        releaseTextures();
        if (program) {
            glDeleteProgram(program);
        }
        if (vao) {
            glDeleteVertexArrays(1, &vao);
        }
        if (colorBuffer) {
            glDeleteBuffers(1, &colorBuffer);
        }
    }

    void ScenePass::begin(int width, int height, int, bool)
    {
        if (!framebuffer) {
            glGenTextures(1, &texture);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VitaSceneWidth, VitaSceneHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            glGenRenderbuffers(1, &depthBuffer);
            glBindRenderbuffer(GL_RENDERBUFFER, depthBuffer);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, VitaSceneWidth, VitaSceneHeight);

            glGenFramebuffers(1, &framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthBuffer);

            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                releaseTextures();
            } else {
                bufferWidth = VitaSceneWidth;
                bufferHeight = VitaSceneHeight;
                GLuint v = loadGxp(GL_VERTEX_SHADER, vita_gxp::vitaBlitVert_gxp, vita_gxp::vitaBlitVert_gxp_size);
                GLuint f = loadGxp(GL_FRAGMENT_SHADER, vita_gxp::vitaBlitFrag_gxp, vita_gxp::vitaBlitFrag_gxp_size);
                program = glCreateProgram();
                glAttachShader(program, v);
                glAttachShader(program, f);
                glBindAttribLocation(program, 0, "aPos");
                glBindAttribLocation(program, 1, "aUV");
                glLinkProgram(program);
                glDeleteShader(v);
                glDeleteShader(f);
                glUseProgram(program);
                GLint texLoc = glGetUniformLocation(program, "uTex");
                if (texLoc >= 0) {
                    glUniform1i(texLoc, 0);
                }

                const float quad[6 * 4] = {
                    -1.0f, -1.0f, 0.0f, 0.0f,
                     1.0f, -1.0f, 1.0f, 0.0f,
                     1.0f,  1.0f, 1.0f, 1.0f,
                    -1.0f, -1.0f, 0.0f, 0.0f,
                     1.0f,  1.0f, 1.0f, 1.0f,
                    -1.0f,  1.0f, 0.0f, 1.0f,
                };
                glGenVertexArrays(1, &vao);
                glGenBuffers(1, &colorBuffer);
                bindVaoCached(vao);
                glBindBuffer(GL_ARRAY_BUFFER, colorBuffer);
                glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
                glEnableVertexAttribArray(0);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(0));
                glEnableVertexAttribArray(1);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(2 * sizeof(float)));
            }
        }

        if (framebuffer) {
            offscreen = true;
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
            glDisable(GL_SCISSOR_TEST);
            glViewport(0, 0, bufferWidth, bufferHeight);
            glDepthMask(GL_TRUE);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            return;
        }

        offscreen = false;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, width, height);
        glDepthMask(GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    void ScenePass::end(int width, int height, bool)
    {
        if (!offscreen) {
            return;
        }
        offscreen = false;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, width, height);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        vitaBlendMode = -1;
        useProgramCached(program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        vitaBoundTex0 = texture;
        bindVaoCached(vao);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glDepthMask(GL_TRUE);
    }

    bool ScenePass::occluding() const { return false; }
    uint32_t ScenePass::sceneFramebuffer() const { return framebuffer; }
    uint32_t ScenePass::sceneDepth() const { return 0; }
    uint32_t ScenePass::sceneMask() const { return 0; }
    void ScenePass::releaseTextures()
    {
        if (framebuffer) {
            glDeleteFramebuffers(1, &framebuffer);
            framebuffer = 0;
        }
        if (texture) {
            glDeleteTextures(1, &texture);
            texture = 0;
        }
        if (depthBuffer) {
            glDeleteRenderbuffers(1, &depthBuffer);
            depthBuffer = 0;
        }
    }
    void ScenePass::releaseMask() {}
    void ScenePass::setMaskWrites(bool) {}
    void ScenePass::clearMask() {}

    OcclusionPass::OcclusionPass() = default;
    OcclusionPass::~OcclusionPass() = default;
    void OcclusionPass::release() {}
    void OcclusionPass::releaseResolve() {}
    void OcclusionPass::resize(int, int, int) {}
    void OcclusionPass::resolve(uint32_t, int, int) {}
    void OcclusionPass::run(const Program&, uint32_t, int, int, uint32_t) {}
    void OcclusionPass::apply(uint32_t, uint32_t, uint32_t, int, int, OcclusionQuality, float, float, float, float) {}
}

#endif // __vita__
