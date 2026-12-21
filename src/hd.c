#include "hd.h"
#include "effect_events.h"
#include "hd_flares.h"
#include "hud_instruments.h"
#include "particles.h"
#include "psx_gpu.h"
#include "scene_texture.h"
#include "vid_brdf.h"
#include "vid_psx_sampling.h"
#include "vid_shadow.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER) && defined(_M_IX86)
#include <xmmintrin.h>
#endif

enum
{
    HD_DRAW_VECTORS = 22,
    HD_LIGHT_FIRST = 6,
    HD_LIGHT_VECTORS = 7
};

enum
{
    HD_AIRCRAFT_SHADOW_SIZE = 512,
    HD_MORPH_ROWS = 256,
    HD_MORPH_WIDTH = SCENE_MESH_VERTEX_CAPACITY
};

enum
{
    HD_DEPTH_BANDS = 16,
    HD_DEPTH_PALETTE_X = 320,
    HD_DEPTH_PALETTE_Y = 256,
    HD_DEPTH_PALETTE_W = 16,
    HD_DEPTH_PALETTE_H = 64,
    HD_DEPTH_BUCKETS = 4096,
    HD_FOG_BASE_BAND = HD_DEPTH_BANDS + 1,
    HD_FOG_ANIMATION_BAND = HD_FOG_BASE_BAND + 1,
    HD_PALETTE_WORDS = HD_DEPTH_PALETTE_W * HD_DEPTH_PALETTE_H
};

enum
{
    HD_COLOR_SOURCE,
    HD_COLOR_PRELIT,
    HD_COLOR_NORMAL
};

enum
{
    HD_DRAW_FEEDBACK = 512,
    HD_DRAW_LEGACY_HORIZON = 1024,
    HD_DRAW_FAR_TERRAIN = 32,
    HD_DRAW_VIEW_EFFECT = 64,
    HD_DRAW_FILTERED = 128,
    HD_DRAW_FILTERED_WINDOW = 256
};

typedef struct
{
    float center[3];
    uint32 first, count, blend;
} HD_TRANSLUCENT_FACE;

typedef struct
{
    uint32 first, count, bucket;
} HD_BUCKET_FACE;

typedef struct
{
    uint32 first, count;
} HD_BUCKET_LIST;

typedef struct
{
    uint32 first, count;
    uint16 page, clut, region[2];
} HD_MIP_SPAN;

typedef struct HD_MIP_IMAGE
{
    struct HD_MIP_IMAGE *next;
    HD_MIP_SPAN layout;
    VID_TEXTURE *texture[2];
    VID_MATERIAL *material[3][4], *fade[3];
    uint64 fingerprint;
    uint32 epoch;
    sint32 radial, valid;
} HD_MIP_IMAGE;

typedef struct
{
    const HD_MESH *mesh;
    const HD_TRANSLUCENT_FACE *face;
    float data[HD_DRAW_VECTORS][4];
    sint32 bucket;
    uint64 order;
    VID_MATERIAL *material;
} HD_TRANSLUCENT_DRAW;

struct HD_RENDERER
{
    VID_SHADER *shader;
    HD_FLARES *flares;
    VID_SHADER *heat_shader;
    VID_TARGET *heat_image;
    VID_TEXTURE *heat_pattern;
    VID_MATERIAL *heat_material;
    VID_GEOMETRY *heat_geometry;
    sint32 heat_width, heat_height;
    VID_TEXTURE *vram;
    uint16 *vram_words;
    VID_TEXTURE *depth_palettes, *morph;
    const uint8 *morph_source[HD_MORPH_ROWS];
    uint32 morph_count;
    VID_TARGET *aircraft_shadow;
    VID_MATERIAL *aircraft_caster;
    VID_MATERIAL *material[4];
    VID_MATERIAL *world_mask[4][4], *terrain_fade[3];
    VID_MATERIAL *effect_material[5][4];
    VID_MATERIAL *screen_effect_material[5][4];
    VID_SHADER *ui_shader;
    VID_MATERIAL *ui_material[4][4];
    VID_MATERIAL *ui_mask[4][4];
    HD_TRANSLUCENT_DRAW *translucent;
    uint32 translucent_count, translucent_capacity;
    uint32 version;
    sint32 vram_synced;
    sint32 depth_palette_ready;
    sint32 depth_mask;
    uint8 depth_band[HD_DEPTH_BUCKETS];
    HD_MIP_IMAGE *static_mips;
    const uint16 *unfogged_palette;
    uint32 mip_epoch;
};

struct HD_MESH
{
    VID_GEOMETRY *geometry;
    uint32 count, texture_revision;
    uint32 second_group_first;
    SVECTOR *points;
    uint32 point_count;
    struct HD_MESH *aircraft_next;
    const SCENE_MESH_MODEL_HEADER *aircraft_model;
    const uint8 *aircraft_vertices;
    uint32 aircraft_color;
    HD_MIP_SPAN *mips;
    uint32 mip_count, mip_capacity;
    float radius;
    HD_TRANSLUCENT_FACE *translucent;
    uint32 translucent_count;
};

static const char hd_mesh_vertex[] = "layout(location=0) in vec4 aPos;\n"
                                     "layout(location=1) in vec2 aUV;\n"
                                     "layout(location=2) in vec4 aColor;\n"
                                     "layout(location=3) in vec4 aNormal;\n"
                                     "layout(location=4) in vec4 aExtra;\n"
                                     "layout(location=5) in uvec4 aTex;\n"
                                     "layout(location=6) in uvec2 aImageRegion;\n"
                                     "uniform vec4 uDraw[22]; uniform highp sampler2D uAux5;\n"
                                     "out vec2 vUV; out vec4 vColor; out float vDepth; out vec2 vFog;\n"
                                     "out vec3 vView;\n"
                                     "out vec3 vLocal, vEye, vNormal; flat out uint vLighting;\n"
                                     "out vec2 vScreen; flat out vec4 vClip;\n"
                                     "flat out uvec3 vTexture; flat out uvec2 vImageRegion;\n"
                                     "void main() {\n"
                                     "    vec4 point = vec4(aPos.xyz, 1.0);\n"
                                     "    if (uDraw[15].y > 0.0 && aExtra.x >= 0.0) {\n"
                                     "        int index = int(aExtra.x);\n"
                                     "        vec3 target = texelFetch(uAux5, ivec2(index, int(uDraw[15].y)), 0).xyz;\n"
                                     "        if (aExtra.y > 0.0) target.z = texelFetch(uAux5, ivec2(int(aExtra.y) - 1, int(uDraw[15].y)), 0).z;\n"
                                     "        point.xyz += (target - aPos.xyz) * uDraw[14].x;\n"
                                     "        if (uDraw[15].z > 0.0)\n"
                                     "            point.xyz += (texelFetch(uAux5, ivec2(index, int(uDraw[15].z)), 0).xyz - aPos.xyz) * uDraw[14].y;\n"
                                     "    }\n"
                                     "    if ((aTex.z & 32u) != 0u) point.xyz = aExtra.xyz;\n"
                                     "    vec3 view = uDraw[4].y * vec3(dot(uDraw[0], point), dot(uDraw[1], point), dot(uDraw[2], point));\n"
                                     "    bool particle = (aTex.z & 64u) != 0u;\n"
                                     "    if (particle) view = aExtra.xyz;\n"
                                     "    vec4 projection = uDraw[3];\n"
                                     "    gl_Position = vec4(view.x * projection.x + view.z * uDraw[13].x, -view.y * projection.y + view.z * uDraw[13].w,\n"
                                     "                       view.z * projection.z + projection.w, view.z);\n"
                                     "    vUV = aUV; vColor = aColor; vDepth = view.z; vFog = vec2(aExtra.w, 0.0);\n"
                                     "    vView = view;\n"
                                     "    vLocal = point.xyz; vLighting = aTex.w; vNormal = aNormal.xyz;\n"
                                     "    vEye = -vec3(dot(vec3(uDraw[0].x, uDraw[1].x, uDraw[2].x), view),\n"
                                     "                 dot(vec3(uDraw[0].y, uDraw[1].y, uDraw[2].y), view),\n"
                                     "                 dot(vec3(uDraw[0].z, uDraw[1].z, uDraw[2].z), view));\n"
                                     "    if (uDraw[19].w == 1.0)\n"
                                     "        gl_Position = vec4(dot(uDraw[16], point), dot(uDraw[17], point), dot(uDraw[18], point), 1.0);\n"
                                     "    if (aTex.w == 1u) {\n"
                                     "        vec3 base = aColor.rgb * 16.0;\n"
                                     "        vec3 difference = clamp(uDraw[12].xyz - base, -32768.0, 32767.0);\n"
                                     "        vColor.rgb = clamp(floor((base + difference * uDraw[12].w) / 16.0), 0.0, 255.0);\n"
                                     "    } else if (aTex.w == 2u && uDraw[19].w < 2.0) {\n"
                                     "        vec3 light = vec3(dot(uDraw[6].xyz, aNormal.xyz), dot(uDraw[7].xyz, aNormal.xyz),\n"
                                     "                          dot(uDraw[8].xyz, aNormal.xyz));\n"
                                     "        light = clamp(floor(light), 0.0, 32767.0);\n"
                                     "        vec3 mac = vec3(dot(uDraw[9].xyz, light) + uDraw[9].w,\n"
                                     "                        dot(uDraw[10].xyz, light) + uDraw[10].w,\n"
                                     "                        dot(uDraw[11].xyz, light) + uDraw[11].w);\n"
                                     "        vColor.rgb = clamp(floor(mac / 16.0), 0.0, 255.0);\n"
                                     "    }\n"
                                     "    vTexture = aTex.xyz;\n"
                                     "    vImageRegion = aImageRegion;\n"
                                     "    vScreen = particle ? view.xy : vec2(0.0);\n"
                                     "    vClip = particle ? uDraw[6] : vec4(-1.0, -1.0, 1.0, 1.0);\n"
                                     "}\n";

static const char hd_ui_vertex[] = "layout(location=0) in vec4 aPos;\n"
                                   "layout(location=1) in vec2 aUV;\n"
                                   "layout(location=2) in vec4 aColor;\n"
                                   "layout(location=4) in float aSkyZ;\n"
                                   "layout(location=5) in uvec4 aTex;\n"
                                   "layout(location=6) in uvec2 aSkyGrid;\n"
                                   "uniform vec4 uDraw[22];\n"
                                   "out vec2 vUV; out vec4 vColor; out float vDepth; out vec2 vFog;\n"
                                   "out vec3 vView;\n"
                                   "out vec3 vLocal, vEye, vNormal; flat out uint vLighting;\n"
                                   "out vec2 vScreen; flat out vec4 vClip; flat out uvec3 vTexture; flat out uvec2 vImageRegion;\n"
                                   "vec2 skyProject(vec3 p, vec3 x, vec3 y, vec3 z, float focal) {\n"
                                   "    return vec2(dot(x,p), dot(y,p)) * focal / max(dot(z,p), focal * 0.5);\n"
                                   "}\n"
                                   "vec3 slicePoint(uint grid, vec3 origin) {\n"
                                   "    float z = origin.z + 8192.0 - float((grid >> 4u) & 15u) * 1024.0;\n"
                                   "    float y = origin.y + float(grid >> 8u) * 2048.0;\n"
                                   "    float x = origin.x - 8192.0 + float(grid & 15u) * 1024.0;\n"
                                   "    return vec3(vec2(x,y) * (1.0 - abs(z) * (15.0 / 131072.0)), z);\n"
                                   "}\n"
                                   "vec2 sliceScreen(uint grid) {\n"
                                   "    vec3 point = slicePoint(grid, vec3(uDraw[6].w, uDraw[7].w, uDraw[8].w));\n"
                                   "    return uDraw[18].xy + skyProject(point, uDraw[6].xyz, uDraw[7].xyz, uDraw[8].xyz, uDraw[12].x);\n"
                                   "}\n"
                                   "vec2 skyStroke() {\n"
                                   "    vec2 a = aPos.xy, b = aPos.zw;\n"
                                   "    if (uDraw[12].x > 0.0) {\n"
                                   "        a = sliceScreen(aSkyGrid.x);\n"
                                   "        b = sliceScreen(aSkyGrid.y);\n"
                                   "    }\n"
                                   "    uint corner = aTex.w - 2u;\n"
                                   "    vec2 d = b - a;\n"
                                   "    float extent = length(d);\n"
                                   "    bool joined = (corner & 4u) != 0u;\n"
                                   "    if (extent == 0.0 && joined) return a;\n"
                                   "    d = extent > 0.0 ? d / extent : vec2(1.0, 0.0);\n"
                                   "    bool end = (corner & 1u) != 0u;\n"
                                   "    float along = end || joined ? 0.5 : -0.5;\n"
                                   "    float side = (corner & 2u) != 0u ? 0.5 : -0.5;\n"
                                   "    return (end ? b : a) + vec2(0.5) + d * along + vec2(-d.y, d.x) * side;\n"
                                   "}\n"
                                   "void main() {\n"
                                   "    uint maskPass = uint(uDraw[5].w);\n"
                                   "    float depth = maskPass > 0u && ((maskPass - 1u) & 1u) != 0u ? -1.0 : 0.0;\n"
                                   "    vec2 screen = aPos.xy;\n"
                                   "    if (aTex.w == 1u && uDraw[3].x > 0.0) {\n"
                                   "        vec3 point = vec3(aPos.zw, aSkyZ);\n"
                                   "        point.z += uDraw[3].z;\n"
                                   "        vec2 smoothPos = skyProject(point, uDraw[6].xyz, uDraw[7].xyz, uDraw[8].xyz, uDraw[3].x);\n"
                                   "        screen = uDraw[18].xy + smoothPos;\n"
                                   "    } else if (aTex.w == 10u) {\n"
                                   "        uint endpoint = aSkyGrid.x;\n"
                                   "        vec4 motion = uDraw[6u + (endpoint >> 1u)];\n"
                                   "        screen = uDraw[18].xy + ((endpoint & 1u) == 0u ? motion.xy : motion.zw);\n"
                                   "    } else if (aTex.w == 11u) {\n"
                                   "        screen += aPos.zw * uDraw[3].w;\n"
                                   "    } else if (aTex.w == 13u) {\n"
                                   "        screen += aPos.zw * uDraw[13].w;\n"
                                   "    } else if (aTex.w == 14u) {\n"
                                   "        float motion = mod(aPos.w + 5.0, 10.0) - 5.0;\n"
                                   "        screen.y += mod(aSkyZ + motion * uDraw[13].w, 10.0) - aSkyZ;\n"
                                   "    } else if (aTex.w == 15u) {\n"
                                   "        screen.x = uDraw[18].x + (screen.x - uDraw[18].x) * uDraw[18].z;\n"
                                   "    } else if (aTex.w > 1u && aTex.w < 10u) screen = skyStroke();\n"
                                   "    gl_Position = vec4(screen * uDraw[1].xy + uDraw[1].zw, depth, 1.0);\n"
                                   "    if (aTex.w == 17u) gl_Position.x += aPos.z * (2.0 * uDraw[2].z);\n"
                                   "    vScreen = screen; vClip = uDraw[0]; vTexture = aTex.xyz;\n"
                                   "    vImageRegion = aSkyGrid;\n"
                                   "    vUV = aUV; vColor = aColor; vDepth = 1.0; vFog = vec2(0.0);\n"
                                   "    vView = vec3(0.0);\n"
                                   "    vLocal = vEye = vNormal = vec3(0.0); vLighting = 0u;\n"
                                   "    if (aTex.w == 16u) {\n"
                                   "        vec3 point = vec3(aPos.zw, aSkyZ + uDraw[3].z);\n"
                                   "        vec3 eye = vec3(dot(uDraw[6].xyz, point), dot(uDraw[7].xyz, point), dot(uDraw[8].xyz, point));\n"
                                   "        vec2 center = uDraw[18].xy * uDraw[1].xy + uDraw[1].zw;\n"
                                   "        gl_Position = vec4(eye.xy * uDraw[3].x * uDraw[1].xy + center * eye.z, eye.z - 2.0 * uDraw[3].y, eye.z);\n"
                                   "        vScreen = vec2(0.0); vClip = vec4(-1.0, -1.0, 1.0, 1.0); vDepth = eye.z;\n"
                                   "    }\n"
                                   "}\n";

static const char hd_mesh_fragment[] = "flat in uvec3 vTexture;\n"
                                       "flat in uvec2 vImageRegion;\n"
                                       "in vec2 vScreen; flat in vec4 vClip;\n"
                                       "in vec3 vView;\n"
                                       "in vec3 vLocal, vEye, vNormal; flat in uint vLighting;\n"
                                       "uniform vec4 uDraw[22];\n"
                                       "uniform sampler2D uAux0, uAux1, uAux2;\n"
                                       "uniform highp sampler2DArrayShadow uAux3;\n" VID_SHADOW_SAMPLING_GLSL VID_BRDF_GLSL "\nuniform sampler2D uAux4; uniform highp sampler2D uAux5;\n"
                                       "\n#define VID_PSX_ADDRESS hdTapAddress\n"
                                       "ivec2 hdTapAddress(ivec2 texel, ivec4 region, uint repeatAxes);\n" VID_PSX_SAMPLING_GLSL "uint feedbackWord() {\n"
                                       "    vec2 uv = vScreen * uDraw[2].xy + uDraw[2].zw;\n"
                                       "    uv.y = 1.0 - uv.y;\n"
                                       "    uvec3 rgb = uvec3(round(texture(uAux0, uv).rgb * 31.0));\n"
                                       "    return rgb.r | (rgb.g << 5u) | (rgb.b << 10u) | (uint(texture(uAux1, uv).r) << 15u);\n"
                                       "}\n"
                                       "uint transportWord(vec4 color) {\n"
                                       "    uvec3 rgb = uvec3(round(color.rgb * 31.0));\n"
                                       "    return rgb.r | (rgb.g << 5u) | (rgb.b << 10u) | (uint(color.a) << 15u);\n"
                                       "}\n"
                                       "uint vidPsxWord(ivec2 address) {\n"
                                       "    ivec2 palette = address - ivec2(320, 256);\n"
                                       "    int band = int(uDraw[13].z) - 1;\n"
                                       "    uint mode = (vTexture.x >> 7u) & 3u;\n"
                                       "    int clutIndex = address.x - int((vTexture.y & 63u) * 16u);\n"
                                       "    if (mode < 2u && address.y == int(vTexture.y >> 6u) && clutIndex >= 0 && clutIndex < (mode == 0u ? 16 : 256) &&\n"
                                       "        all(greaterThanEqual(palette, ivec2(0))) && all(lessThan(palette, ivec2(16, 64)))) {\n"
                                       "        if (uDraw[14].w > 0.0) {\n"
                                       "            uint base = transportWord(texelFetch(uAux2, palette + ivec2(0, 17 * 64), 0));\n"
                                       "            uint animated = transportWord(texelFetch(uAux2, palette + ivec2(0, 18 * 64), 0));\n"
                                       "            return base != 0u ? base | 65536u | (animated << 17u) : 0u;\n"
                                       "        }\n"
                                       "        if (band >= 0) return transportWord(texelFetch(uAux2, ivec2(palette.x, band * 64 + palette.y), 0));\n"
                                       "    }\n"
                                       "    return transportWord(texelFetch(uTex, address, 0));\n"
                                       "}\n"
                                       "uvec2 textureWindowMask() {\n"
                                       "    uint window = uint(uDraw[4].x);\n"
                                       "    return (uvec2(window, window >> 5u) & 31u) << 3u;\n"
                                       "}\n"
                                       "uvec2 textureWindowAddress(uvec2 uv) {\n"
                                       "    uint window = uint(uDraw[4].x);\n"
                                       "    uvec2 mask = textureWindowMask();\n"
                                       "    uvec2 offset = ((uvec2(window >> 10u, window >> 15u) & 31u) << 3u);\n"
                                       "    return ((uv & ~mask) | (offset & mask)) & 255u;\n"
                                       "}\n"
                                       "ivec2 hdTapAddress(ivec2 texel, ivec4 region, uint repeatAxes) {\n"
                                       "    ivec2 bounded = vidPsxAddress(texel, region, repeatAxes);\n"
                                       "    uvec2 mask = textureWindowMask();\n"
                                       "    if (any(notEqual(mask, uvec2(0u)))) {\n"
                                       "        ivec2 mapped = ivec2(textureWindowAddress(uvec2(texel + region.xy)));\n"
                                       "        mapped = clamp(mapped, region.xy, region.xy + region.zw - 1);\n"
                                       "        if (mask.x != 0u) bounded.x = mapped.x;\n"
                                       "        if (mask.y != 0u) bounded.y = mapped.y;\n"
                                       "    }\n"
                                       "    return bounded;\n"
                                       "}\n"
                                       "uint textureWord() {\n"
                                       "    uvec2 uv = textureWindowAddress(uvec2(ivec2(floor(vUV))));\n"
                                       "    return vidPsxDecode(vTexture.x, vTexture.y, ivec2(uv & 255u));\n"
                                       "}\n"
                                       "void main() {\n"
                                       "    if ((vTexture.z & 1024u) != 0u && uDraw[18].w > 0.0) discard;\n"
                                       "    vec2 mipDx = dFdx(vUV), mipDy = dFdy(vUV);\n"
                                       "    float lightMode = uDraw[19].w;\n"
                                       "    vec3 viewDir = vec3(0.0), normal = vec3(0.0);\n"
                                       "    float visibility = 1.0;\n"
                                       "    if (lightMode >= 2.0) {\n"
                                       "        vec3 eyeNormal = cross(dFdx(vLocal), dFdy(vLocal));\n"
                                       "        viewDir = normalize(vEye);\n"
                                       "        normal = vLighting == 2u && dot(vNormal, vNormal) > 0.0 ? normalize(vNormal) : normalize(eyeNormal);\n"
                                       "        if (vLighting != 2u && dot(normal, viewDir) < 0.0) normal = -normal;\n"
                                       "        if (lightMode == 2.0) {\n"
                                       "            vec4 point = vec4(vLocal, 1.0);\n"
                                       "            vec3 q = vec3(dot(uDraw[16], point), dot(uDraw[17], point), dot(uDraw[18], point)) * 0.5 + 0.5;\n"
                                       "            vec2 texel = vec2(uDraw[20].w);\n"
                                       "            vec2 gradient = clamp(vidShadowGradient(dFdx(q), dFdy(q)), vec2(-12.0), vec2(12.0));\n"
                                       "            if (all(greaterThan(q, vec3(texel * 2.0, 0.0))) && all(lessThan(q, vec3(1.0 - texel * 2.0, 1.0)))) {\n"
                                       "                float filterBias = 0.75 * dot(abs(gradient), texel) + 0.0002;\n"
                                       "                q.z -= filterBias;\n"
                                       "                visibility = vidShadowTent3Array(uAux3, q, 0.0, texel, gradient);\n"
                                       "            }\n"
                                       "        }\n"
                                       "    }\n"
                                       "    vec2 screen = (vTexture.z & 64u) != 0u ? vScreen * uDraw[7].x / vDepth : vScreen;\n"
                                       "    if (any(lessThan(screen, vClip.xy)) || any(greaterThanEqual(screen, vClip.zw))) discard;\n"
                                       "    bool textured = (vTexture.z & 4u) != 0u;\n"
                                       "    uint word = (vTexture.z & 512u) != 0u ? feedbackWord() : textured ? textureWord() : 32768u;\n"
                                       "    if (word == 0u) discard;\n"
                                       "    bool blend = (vTexture.z & 2u) != 0u && (word & 32768u) != 0u;\n"
                                       "    if (lightMode == 1.0) {\n"
                                       "        if (blend) discard;\n"
                                       "        outColor = vec4(0.0); return;\n"
                                       "    }\n"
                                       "    bool radialFog = uDraw[14].w > 0.0;\n"
                                       "    uint maskPass = uint(uDraw[5].w);\n"
                                       "    if (maskPass > 0u) {\n"
                                       "        uint maskFlags = maskPass - 1u;\n"
                                       "        bool maskWrite = (maskFlags & 2u) != 0u || uDraw[13].y > 0.0 || (textured && (word & 32768u) != 0u);\n"
                                       "        if (maskWrite != ((maskFlags & 1u) != 0u)) discard;\n"
                                       "    }\n"
                                       "    float blendPass = uDraw[5].z;\n"
                                       "    if (blend != (blendPass > 0.0)) discard;\n"
                                       "    uvec3 rgb = uvec3(word, word >> 5u, word >> 10u) & 31u;\n"
                                       "    vec3 expanded = vec3((rgb << 3u) | (rgb >> 2u));\n"
                                       "    vec3 rgb5 = vec3(rgb);\n"
                                       "    uint clutX = (vTexture.y & 63u) * 16u;\n"
                                       "    bool partialFog = uDraw[14].w > 0.0 && ((vTexture.x >> 7u) & 3u) == 1u &&\n"
                                       "        clutX <= 320u && clutX + 255u >= 320u && (vTexture.y >> 6u) - 256u < 64u;\n"
                                       "    if (uDraw[15].w > 0.0) {\n"
                                       "        vec2 size = vec2((vImageRegion.y & 255u) + 1u, (vImageRegion.y >> 8u) + 1u);\n"
                                       "        vec2 uv = vUV - vec2(vImageRegion.x & 255u, vImageRegion.x >> 8u);\n"
                                       "        vec2 scale = 1.0 / vec2(textureSize(uAux4, 0));\n"
                                       "        vec2 at = uv;\n"
                                       "        if (size.x == 256.0) at.x = mod(at.x, 256.0) + 128.0;\n"
                                       "        if (size.y == 256.0) at.y = mod(at.y, 256.0) + 128.0;\n"
                                       "        vec2 gx = mipDx * scale, gy = mipDy * scale;\n"
                                       "        vec4 filtered = (word & 32768u) == 0u ? textureGrad(uAux4, at * scale, gx, gy) : textureGrad(uAux5, at * scale, gx, gy);\n"
                                       "        if (filtered.a == 0.0) discard;\n"
                                       "        expanded = (filtered.rgb / filtered.a) * 255.0;\n"
                                       "        rgb5 = (filtered.rgb / filtered.a) * 31.0;\n"
                                       "    } else if (!partialFog && (vTexture.z & 128u) != 0u && ((vTexture.z & 256u) != 0u || (uint(uDraw[4].x) & 1023u) == 0u)) {\n"
                                       "        ivec4 region = ivec4(vImageRegion.x & 255u, vImageRegion.x >> 8u,\n"
                                       "                             (vImageRegion.y & 255u) + 1u, (vImageRegion.y >> 8u) + 1u);\n"
                                       "        uint repeatAxes = (region.z == 256 ? 1u : 0u) | (region.w == 256 ? 2u : 0u);\n"
                                       "        uint stpClass = (word & 32768u) == 0u ? 1u : 2u;\n"
                                       "        vec4 filtered = vidPsxFilter(vUV - vec2(region.xy), vTexture.x, vTexture.y, region, repeatAxes, stpClass, false);\n"
                                       "        if (filtered.a == 0.0) discard;\n"
                                       "        expanded = filtered.rgb * 255.0;\n"
                                       "        rgb5 = filtered.rgb * 31.0;\n"
                                       "    }\n"
                                       "    float quotient = min(uDraw[5].x / max(vDepth, 1.0), 131071.0);\n"
                                       "    float cue = clamp(quotient * uDraw[4].z + uDraw[4].w, 0.0, 1.0);\n"
                                       "    vec3 farColor = (vTexture.z & 32u) != 0u ? uDraw[12].xyz : vec3(uDraw[5].y);\n"
                                       "    vec3 baseShade = vColor.rgb;\n"
                                       "    if (lightMode >= 2.0 && vLighting == 2u) {\n"
                                       "        vec2 fill = max(vec2(dot(uDraw[7].xyz, normal), dot(uDraw[8].xyz, normal)) * 4096.0, 0.0);\n"
                                       "        baseShade = clamp(vec3(dot(uDraw[9].yz, fill) + uDraw[9].w, dot(uDraw[10].yz, fill) + uDraw[10].w, dot(uDraw[11].yz, fill) + uDraw[11].w) / 16.0, 0.0, 255.0);\n"
                                       "    }\n"
                                       "    vec3 shade = radialFog ? baseShade : mix(baseShade, farColor, cue);\n"
                                       "    float diffuse = lightMode >= 2.0 ? max(dot(normal, uDraw[19].xyz), 0.0) : 0.0;\n"
                                       "    if (lightMode >= 2.0 && vLighting == 2u) shade += uDraw[20].rgb * (256.0 * diffuse * visibility);\n"
                                       "    if (lightMode == 2.0 && vLighting == 1u) {\n"
                                       "        vec3 direct = min(max(shade - uDraw[12].rgb, vec3(0.0)), uDraw[20].rgb * (256.0 * diffuse));\n"
                                       "        shade -= direct * (1.0 - visibility);\n"
                                       "    }\n"
                                       "    vec3 color = vColor.rgb;\n"
                                       "    if (textured) color = (vTexture.z & 1u) != 0u ? expanded : min(rgb5 * shade / 16.0, vec3(255.0));\n"
                                       "    if (lightMode >= 2.0 && diffuse > 0.0) {\n"
                                       "        float specular = vidBrdfSpecular(vec3(0.42, 0.04, 0.12), vec2(0.24, 0.04), normal, viewDir, uDraw[19].xyz);\n"
                                       "        vec3 linear = pow(clamp(color / 255.0, 0.0, 1.0), vec3(2.2));\n"
                                       "        linear += uDraw[20].rgb * (specular * visibility * 0.75);\n"
                                       "        color = pow(clamp(linear, 0.0, 1.0), vec3(1.0 / 2.2)) * 255.0;\n"
                                       "    }\n"
                                       "    float distanceToEye = length(vView);\n"
                                       "    if (radialFog) {\n"
                                       "        float t = clamp((distanceToEye - uDraw[15].x) * uDraw[14].w, 0.0, 1.0);\n"
                                       "        float fog = (word & 131072u) != 0u ? t : sin(t * 1.570796327);\n"
                                       "        color = mix(color, uDraw[14].rgb, fog);\n"
                                       "    }\n"
                                       "    if (blendPass == 4.0) {\n"
                                       "        uvec3 quarter = uvec3(color) >> 5u;\n"
                                       "        color = vec3((quarter << 3u) | (quarter >> 2u));\n"
                                       "    }\n"
                                       "    float alpha = blendPass == 1.0 ? 0.5 : 1.0;\n"
                                       "    if (uDraw[21].x > 0.0) {\n"
                                       "        float coverage = 1.0 - smoothstep(uDraw[21].x * 0.875, uDraw[21].x, distanceToEye);\n"
                                       "        if ((vTexture.z & 32u) != 0u) coverage *= smoothstep(0.0, 1.0, vFog.x);\n"
                                       "        if (coverage <= 0.0) discard;\n"
                                       "        alpha *= coverage;\n"
                                       "    }\n"
                                       "    outColor = vec4(color / 255.0, alpha);\n"
                                       "}\n";

static const char hd_menu_tunnel_vertex[] = "layout(location=0) in vec4 aPos; layout(location=1) in vec2 aUV; \n"
                                            "uniform vec4 uDraw[4]; uniform highp sampler2D uAux1;\n"
                                            "out vec2 vUV; out vec3 vView; out vec4 vColor; out float vDepth; out vec2 vFog; out float vRow;\n"
                                            "void main() {\n"
                                            "    int row = int(aPos.y);\n"
                                            "    int previous = row + textureSize(uAux1, 0).y / 2;\n"
                                            "    vec4 center = mix(texelFetch(uAux1, ivec2(0, previous), 0), texelFetch(uAux1, ivec2(0, row), 0), uDraw[3].x);\n"
                                            "    bool sprite = aPos.z > 0.0;\n"
                                            "    vView = center.xyz;\n"
                                            "    if (sprite) {\n"
                                            "        if (center.w == 0.0) vView.z = -1.0;\n"
                                            "        float size = max(256.0, 2.0 * vView.z / uDraw[3].y);\n"
                                            "        vView.xy += (aUV - vec2(40.0, 232.0)) * vec2(0.5, 1.0) * size / 16.0;\n"
                                            "    } else {\n"
                                            "        vec3 right = mix(texelFetch(uAux1, ivec2(1, previous), 0).xyz, texelFetch(uAux1, ivec2(1, row), 0).xyz, uDraw[3].x);\n"
                                            "        vec3 down = mix(texelFetch(uAux1, ivec2(2, previous), 0).xyz, texelFetch(uAux1, ivec2(2, row), 0).xyz, uDraw[3].x);\n"
                                            "        vView += aPos.x * right + aPos.w * down;\n"
                                            "    }\n"
                                            "    vColor = vec4(1.0); vDepth = vView.z; vFog = vec2(0.0);\n"
                                            "    vec2 xy = vView.xy * uDraw[3].y * uDraw[0].xy + vView.z * uDraw[0].zw;\n"
                                            "    gl_Position = vec4(xy, uDraw[1].x * vView.z + uDraw[1].y, vView.z);\n"
                                            "    vRow = sprite ? -1.0 : aPos.y;\n"
                                            "    vUV = aUV - vec2(0.0, sprite ? 0.0 : uDraw[2].w);\n"
                                            "}\n";

static const char hd_menu_tunnel_fragment[] = "uniform vec4 uDraw[4]; uniform sampler2D uAux0; in vec3 vView; in float vRow;\n" VID_PSX_SAMPLING_GLSL "uint vidPsxWord(ivec2 address) {\n"
                                              "    vec4 color = address.y == 209 && address.x >= 1008 ? texelFetch(uAux0, ivec2(address.x - 1008, 0), 0) : texelFetch(uTex, address, 0);\n"
                                              "    uvec3 rgb = uvec3(round(color.rgb * 31.0));\n"
                                              "    return rgb.r | (rgb.g << 5u) | (rgb.b << 10u) | (uint(color.a) << 15u);\n"
                                              "}\n"
                                              "void main() {\n"
                                              "    bool sprite = vRow < 0.0;\n"
                                              "    if (!sprite && (vRow < uDraw[1].z || vRow > uDraw[1].w)) discard;\n"
                                              "    ivec4 region = sprite ? ivec4(32, 224, 16, 16) : ivec4(0, 192, 32, 64);\n"
                                              "    uint repeatAxes = sprite ? 0u : 3u;\n"
                                              "    vec2 uv = sprite ? vUV - vec2(region.xy) : vUV;\n"
                                              "    ivec2 nearest = vidPsxAddress(ivec2(floor(uv)), region, repeatAxes);\n"
                                              "    uint clut = sprite ? 0x343Fu : 0x347Fu;\n"
                                              "    uint word = vidPsxDecode(15u, clut, nearest);\n"
                                              "    if (word == 0u) discard;\n"
                                              "    uint stp = (word & 32768u) == 0u ? 1u : 2u;\n"
                                              "    vec4 rgba = vidPsxFilter(uv, 15u, clut, region, repeatAxes, stp, false);\n"
                                              "    if (rgba.a == 0.0) discard;\n"
                                              "    float q = min(uDraw[3].y * 65536.0 / max(length(vView), 1.0), 131071.0);\n"
                                              "    float fog = clamp((q * uDraw[3].z + uDraw[3].w) / 16777216.0, 0.0, 1.0);\n"
                                              "    outColor = vec4(mix(rgba.rgb * (sprite ? 180.0 / 128.0 : 131.0 / 128.0), uDraw[2].rgb, fog), 1.0);\n"
                                              "}\n";

static void hd_ui_free_materials(HD_RENDERER *renderer)
{
    for (uint32 mask = 0; mask < 4; ++mask)
        for (uint32 blend = 0; blend < 4; ++blend)
        {
            vid_mat_free(renderer->ui_material[mask][blend]);
            renderer->ui_material[mask][blend] = NULL;
            vid_mat_free(renderer->ui_mask[mask][blend]);
            renderer->ui_mask[mask][blend] = NULL;
        }
    vid_shader_free(renderer->ui_shader);
    renderer->ui_shader = NULL;
}

static void hd_free_static_mips(HD_RENDERER *renderer)
{
    while (renderer->static_mips)
    {
        HD_MIP_IMAGE *image = renderer->static_mips;
        renderer->static_mips = image->next;
        for (uint32 mask = 0; mask < 3; ++mask)
        {
            for (uint32 pass = 0; pass < 4; ++pass)
                vid_mat_free(image->material[mask][pass]);
            vid_mat_free(image->fade[mask]);
        }
        vid_tex_free(image->texture[0]);
        vid_tex_free(image->texture[1]);
        free(image);
    }
}

void hd_free(HD_RENDERER *renderer)
{
    if (!renderer)
        return;
    hd_flares_free(renderer->flares);
    vid_mat_free(renderer->heat_material);
    vid_mesh_free(renderer->heat_geometry);
    vid_target_free(renderer->heat_image);
    vid_tex_free(renderer->heat_pattern);
    vid_shader_free(renderer->heat_shader);
    hd_free_static_mips(renderer);
    for (uint32 i = 0; i < 4; ++i)
        vid_mat_free(renderer->material[i]);
    for (uint32 mask = 0; mask < 4; ++mask)
        for (uint32 i = 0; i < 4; ++i)
            vid_mat_free(renderer->world_mask[mask][i]);
    for (uint32 mask = 0; mask < 5; ++mask)
        for (uint32 i = 0; i < 4; ++i)
            vid_mat_free(renderer->effect_material[mask][i]);
    for (uint32 mask = 0; mask < 5; ++mask)
        for (uint32 i = 0; i < 4; ++i)
            vid_mat_free(renderer->screen_effect_material[mask][i]);
    for (uint32 i = 0; i < 3; ++i)
        vid_mat_free(renderer->terrain_fade[i]);
    hd_ui_free_materials(renderer);
    vid_mat_free(renderer->aircraft_caster);
    vid_target_free(renderer->aircraft_shadow);
    vid_shader_free(renderer->shader);
    vid_tex_free(renderer->vram);
    free(renderer->vram_words);
    vid_tex_free(renderer->depth_palettes);
    vid_tex_free(renderer->morph);
    free(renderer->translucent);
    free(renderer);
}

HD_RENDERER *hd_create(void)
{
    HD_RENDERER *renderer = calloc(1, sizeof(*renderer));
    if (!renderer)
        return NULL;
    const HD_FLARES_CONFIG flare_config = {.mode = HD_FLARES_PASSTHROUGH};
    renderer->flares = hd_flares_create(&flare_config);
    renderer->vram = vid_tex_create_fmt(GPU_VRAM_WIDTH, GPU_VRAM_HEIGHT, VID_RGBA5551);
    renderer->vram_words = malloc(GPU_VRAM_WIDTH * GPU_VRAM_HEIGHT * sizeof(*renderer->vram_words));
    renderer->depth_palettes = vid_tex_create_fmt(HD_DEPTH_PALETTE_W, (HD_FOG_ANIMATION_BAND + 1) * HD_DEPTH_PALETTE_H, VID_RGBA5551);
    renderer->morph = vid_tex_create_fmt(HD_MORPH_WIDTH, HD_MORPH_ROWS, VID_RGBA32F);
    renderer->shader = vid_shader_create(hd_mesh_vertex, hd_mesh_fragment);
    if (!renderer->flares || !renderer->vram || !renderer->vram_words || !renderer->depth_palettes || !renderer->morph || !renderer->shader)
    {
        hd_free(renderer);
        return NULL;
    }
    renderer->aircraft_shadow = vid_target_create_depth_array(HD_AIRCRAFT_SHADOW_SIZE, 1);
    if (renderer->aircraft_shadow)
    {
        renderer->aircraft_caster = vid_mat_create();
        if (!renderer->aircraft_caster)
        {
            vid_target_free(renderer->aircraft_shadow);
            renderer->aircraft_shadow = NULL;
        }
        else
        {
            VID_MATERIAL_DATA *caster = vid_mat_data(renderer->aircraft_caster);
            caster->shader = renderer->shader;
            caster->texture = renderer->vram;
            caster->aux[2] = renderer->depth_palettes;
            caster->aux[5] = renderer->morph;
            caster->depth_test = caster->depth_write = 1;
            vid_mat_commit(renderer->aircraft_caster);
        }
    }
    const uint32 blend[4] = {VID_BLEND_NONE, VID_BLEND_ALPHA, VID_BLEND_ADD, VID_BLEND_SUBTRACT};
    for (uint32 i = 0; i < 4; ++i)
    {
        renderer->material[i] = vid_mat_create();
        if (!renderer->material[i])
        {
            hd_free(renderer);
            return NULL;
        }
        VID_MATERIAL_DATA *material = vid_mat_data(renderer->material[i]);
        material->texture = renderer->vram;
        material->aux[2] = renderer->depth_palettes;
        material->aux[5] = renderer->morph;
        material->aux[3] = renderer->aircraft_shadow ? vid_target_texture(renderer->aircraft_shadow) : NULL;
        material->shader = renderer->shader;
        material->depth_test = 1;
        material->depth_write = i == 0;
        material->cull = 1;
        material->blend = blend[i];
        vid_mat_commit(renderer->material[i]);
    }
    for (uint32 mask = 0; mask < 4; ++mask)
        for (uint32 i = 0; i < 4; ++i)
        {
            VID_MATERIAL *handle = vid_mat_create();
            if (!handle)
            {
                hd_free(renderer);
                return NULL;
            }
            renderer->world_mask[mask][i] = handle;
            VID_MATERIAL_DATA *material = vid_mat_data(handle);
            *material = *vid_mat_read(renderer->material[i]);
            material->mask = (mask & 2u ? VID_MASK_TEST_CLEAR : 0) | (mask & 1u ? VID_MASK_WRITE_SET : VID_MASK_WRITE_CLEAR);
            vid_mat_commit(handle);
        }
    for (uint32 mask = 0; mask < 3; ++mask)
    {
        VID_MATERIAL *handle = vid_mat_create();
        if (!handle)
        {
            hd_free(renderer);
            return NULL;
        }
        renderer->terrain_fade[mask] = handle;
        VID_MATERIAL_DATA *material = vid_mat_data(handle);
        *material = *vid_mat_read(mask ? renderer->world_mask[mask - 1u][0] : renderer->material[0]);
        material->blend = VID_BLEND_ALPHA;
        vid_mat_commit(handle);
    }
    return renderer;
}

static uint16 hd_vram_word(uint32 word)
{
    return (uint16)(((word & 31u) << 11) | ((word & 0x3E0u) << 1) | ((word & 0x7C00u) >> 9) | (word >> 15));
}

void hd_sync_vram(HD_RENDERER *renderer)
{
    uint32 version = gpu_vram_version();
    if (renderer->vram_synced && renderer->version == version)
        return;
    uint16 *pixels = (uint16 *)vid_tex_data(renderer->vram);
    uint32 first = GPU_VRAM_HEIGHT, last = 0;
    for (uint32 y = 0; y < GPU_VRAM_HEIGHT; ++y)
    {
        const uint32 offset = y * GPU_VRAM_WIDTH;
        const size_t bytes = GPU_VRAM_WIDTH * sizeof(*renderer->vram_words);
        if (renderer->vram_synced && !memcmp(renderer->vram_words + offset, VRAM + offset, bytes))
            continue;
        memcpy(renderer->vram_words + offset, VRAM + offset, bytes);
        for (uint32 x = offset; x < offset + GPU_VRAM_WIDTH; ++x)
            pixels[x] = hd_vram_word(VRAM[x]);
        if (first == GPU_VRAM_HEIGHT)
            first = y;
        last = y + 1u;
    }
    if (last)
        vid_tex_commit_rows(renderer->vram, first, last - first);
    renderer->version = version;
    renderer->vram_synced = 1;
}

static sint32 hd_find_image_region(uint32 page, const uint16 *texels, uint32 count, uint16 packed[2])
{
    PSX_RECT region;
    if (!scene_texture_find_region(page, texels, count, &region))
        return 0;
    packed[0] = (uint16)(region.x | region.y << 8);
    packed[1] = (uint16)((region.w - 1) | (region.h - 1) << 8);
    return 1;
}

enum { HD_SAMPLE_CATALOG, HD_SAMPLE_SKY, HD_SAMPLE_ATLAS };

static uint16 hd_surface_sampling(const GpuDrawPrimitive *primitive, uint16 region[2], uint32 policy)
{
    if (primitive->count < 3 || primitive->count > 4 || !(primitive->flags & GPU_DRAW_TEXTURE))
        return 0;
    uint32 window = primitive->texture_window;
    const uint32 mask[] = {(window & 31u) << 3u, ((window >> 5u) & 31u) << 3u};
    const uint32 offset[] = {(window >> 7u) & mask[0], (window >> 12u) & mask[1]};
    uint16 texels[8];
    uint32 left = 255, top = 255, right = 0, bottom = 0;
    for (uint32 i = 0; i < primitive->count; ++i)
    {
        uint32 u = (uint32)primitive->vertex[i].u;
        uint32 v = (uint32)primitive->vertex[i].v;
        /* prove the complete window range against the TIM rectangle before filtering */
        uint32 lower_u = mask[0] ? offset[0] : u;
        uint32 lower_v = mask[1] ? offset[1] : v;
        uint32 upper_u = mask[0] ? offset[0] | (255u & ~mask[0]) : u;
        uint32 upper_v = mask[1] ? offset[1] | (255u & ~mask[1]) : v;
        texels[2u * i] = (uint16)(lower_u | lower_v << 8u);
        texels[2u * i + 1u] = (uint16)(upper_u | upper_v << 8u);
        if (lower_u < left) left = lower_u;
        if (lower_v < top) top = lower_v;
        if (upper_u > right) right = upper_u;
        if (upper_v > bottom) bottom = upper_v;
    }
    if (policy == HD_SAMPLE_ATLAS && !window)
    {
        /* the source quad's UV rectangle identifies a cell in the atlas */
        region[0] = (uint16)(left | top << 8);
        region[1] = (uint16)((right - left) | (bottom - top) << 8);
    }
    else if (!hd_find_image_region(primitive->page, texels, primitive->count * 2u, region))
    {
        if (policy == HD_SAMPLE_CATALOG)
            return 0;
        region[0] = (uint16)(left | top << 8);
        region[1] = (uint16)((right - left) | (bottom - top) << 8);
    }
    return HD_DRAW_FILTERED | HD_DRAW_FILTERED_WINDOW;
}

static sint32 hd_uses_bucket_palette(uint32 page, uint32 clut)
{
    uint32 mode = (page >> 7u) & 3u;
    uint32 clut_x = (clut & 63u) * 16u;
    uint32 clut_y = clut >> 6u;
    return mode <= 1u && clut_x < HD_DEPTH_PALETTE_X + HD_DEPTH_PALETTE_W && clut_x + (mode ? 256u : 16u) > HD_DEPTH_PALETTE_X && clut_y - HD_DEPTH_PALETTE_Y < HD_DEPTH_PALETTE_H;
}

static sint32 hd_write_face(HD_MESH *mesh, VID_VERTEX16 *dst, const SVECTOR *points, const uint32 *color, const uint32 uv[3], uint32 corners)
{
    static const uint8 order[] = {0, 1, 2, 2, 1, 3};
    uint32 code = color[0] >> 24;
    uint32 output_count = corners == 4 ? 6 : 3;
    uint16 texels[] = {(uint16)uv[0], (uint16)uv[1], (uint16)uv[2], (uint16)(uv[2] >> 16)};
    uint16 region[2];
    uint32 filtered = hd_find_image_region(uv[1] >> 16, texels, corners, region) ? HD_DRAW_FILTERED : 0;
    if (code & 2u)
    {
        if (!mesh->translucent)
        {
            mesh->translucent = malloc((size_t)(mesh->count / 3u) * sizeof(*mesh->translucent));
            if (!mesh->translucent)
                return 0;
        }
        HD_TRANSLUCENT_FACE *face = &mesh->translucent[mesh->translucent_count++];
        face->first = (uint32)(dst - vid_mesh_data_16(mesh->geometry));
        face->count = output_count;
        face->blend = (uv[1] >> 21u) & 3u;
        face->center[0] = face->center[1] = face->center[2] = 0;
        for (uint32 i = 0; i < corners; ++i)
        {
            face->center[0] += points[i].vx;
            face->center[1] += points[i].vy;
            face->center[2] += points[i].vz;
        }
        for (uint32 i = 0; i < 3; ++i)
            face->center[i] /= (float)corners;
    }
    for (uint32 vertex = 0; vertex < output_count; ++vertex)
    {
        uint32 corner = order[vertex];
        uint16 texel = texels[corner];
        VID_VERTEX16 *out = &dst[vertex];
        out->pos[0] = points[corner].vx;
        out->pos[1] = points[corner].vy;
        out->pos[2] = points[corner].vz;
        out->uv[0] = (sint16)(texel & 255u);
        out->uv[1] = (sint16)((texel >> 8) & 255u);
        out->color[0] = (uint8)color[corner];
        out->color[1] = (uint8)(color[corner] >> 8);
        out->color[2] = (uint8)(color[corner] >> 16);
        out->color[3] = 255;
        out->tex[0] = (uint16)(uv[1] >> 16);
        out->tex[1] = (uint16)(uv[0] >> 16);
        out->tex[2] = (uint16)((code & 3u) | GPU_DRAW_TEXTURE | filtered);
        if (filtered)
        {
            out->rect[0] = region[0];
            out->rect[1] = region[1];
        }
    }
    return 1;
}

static sint32 hd_emit_face(HD_MESH *mesh, VID_VERTEX16 *dst, const SCENE_VERTEX_TRIPLE *vertices, uint32 count, uint32 indices, const uint32 *color, const uint32 uv[3], uint32 corners)
{
    SVECTOR points[4];
    uint32 command = corners == 4 ? 0x3C : 0x34;
    if (((color[0] >> 24) & ~3u) != command)
        return 0;
    for (uint32 corner = 0; corner < corners; ++corner)
    {
        uint32 index = (indices >> (8 * corner)) & 255u;
        if (index >= count)
            return 0;
        const SCENE_VERTEX_TRIPLE *triple = &vertices[index / 3];
        uint32 member = index % 3;
        points[corner] = (SVECTOR){triple->point[member].x, triple->point[member].y, triple->z[member], 0};
    }
    if (!hd_write_face(mesh, dst, points, color, uv, corners))
        return 0;
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    for (uint32 vertex = 0; vertex < (corners == 4 ? 6u : 3u); ++vertex)
        dst[vertex].extra[0] = (float)((indices >> (8u * order[vertex])) & 255u);
    return 1;
}

void hd_free_mesh(HD_MESH *mesh)
{
    if (!mesh)
        return;
    vid_mesh_free(mesh->geometry);
    free(mesh->translucent);
    free(mesh->points);
    free(mesh->mips);
    free(mesh);
}

static HD_MESH *hd_allocate_mesh(uint64 count)
{
    if (!count || count > UINT32_MAX / sizeof(VID_VERTEX16))
        return NULL;
    HD_MESH *mesh = calloc(1, sizeof(*mesh));
    if (!mesh)
        return NULL;
    mesh->count = (uint32)count;
    mesh->texture_revision = scene_texture_region_revision();
    mesh->geometry = vid_mesh_create_16(mesh->count);
    if (!mesh->geometry)
    {
        free(mesh);
        return NULL;
    }
    memset(vid_mesh_data_16(mesh->geometry), 0, (size_t)mesh->count * sizeof(VID_VERTEX16));
    return mesh;
}

static sint32 hd_emit_model_group(HD_MESH *mesh, VID_VERTEX16 **dst, const SCENE_VERTEX_TRIPLE *vertices, uint32 count, SCENE_FACE_GROUP faces, uint32 corners, uint32 color_kind, SCENE_NORMAL_REFERENCE normals)
{
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    uint32 output = corners == 4 ? 6 : 3;
    for (uint32 i = 0; (sint32)i < (sint32)faces.count; ++i, *dst += output)
    {
        const uint8 *data = faces.records + i * faces.stride;
        if (color_kind == HD_COLOR_NORMAL)
        {
            const SCENE_LIT_MESH_FACE *face = (const SCENE_LIT_MESH_FACE *)data;
            SVECTOR normal[4];
            uint32 colors[4] = {corners == 4 ? 0x3C808080u : 0x34808080u, 0x808080u, 0x808080u, 0x808080u};
            uint32 uv[3];
            memcpy(uv, face->data.uv, sizeof(uv));
            for (uint32 corner = 0; corner < corners; ++corner)
            {
                SCENE_NORMAL_REFERENCE ref = normals;
                uint32 offset = (uint32)face->data.normal_indices[corner] * sizeof(SVECTOR);
                if (ref.offset > ref.view.bytes || offset > ref.view.bytes - ref.offset)
                    return 0;
                ref.offset += offset;
                if (sizeof(SVECTOR) > ref.view.bytes - ref.offset)
                    return 0;
                memcpy(&normal[corner], scene_normal_data(ref, sizeof(SVECTOR)), sizeof(SVECTOR));
            }
            if (!hd_emit_face(mesh, *dst, vertices, count, face->projected_indices, colors, uv, corners))
                return 0;
            for (uint32 vertex = 0; vertex < output; ++vertex)
            {
                const SVECTOR *source = &normal[order[vertex]];
                VID_VERTEX16 *out = &(*dst)[vertex];
                out->n[0] = source->vx;
                out->n[1] = source->vy;
                out->n[2] = source->vz;
            }
        }
        else if (corners == 3)
        {
            const SCENE_MESH_TRIANGLE_FACE *face = (const SCENE_MESH_TRIANGLE_FACE *)data;
            if (!hd_emit_face(mesh, *dst, vertices, count, face->projected_indices, face->color, face->uv, corners))
                return 0;
        }
        else
        {
            const SCENE_MESH_QUAD_FACE *face = (const SCENE_MESH_QUAD_FACE *)data;
            if (!hd_emit_face(mesh, *dst, vertices, count, face->projected_indices, face->color, face->uv, corners))
                return 0;
        }
        for (uint32 vertex = 0; vertex < output; ++vertex)
            (*dst)[vertex].tex[3] = (uint16)color_kind;
    }
    return 1;
}

static HD_MESH *hd_create_model(const SCENE_MESH_MODEL_HEADER *model, const RESOURCE_ASSET_SOURCE *source, const RESOURCE_ASSET_SOURCE *face_source, uint32 color_kind)
{
    SCENE_VERTEX_TRIPLE vertices[SCENE_MESH_VERTEX_CAPACITY / 3];
    if (!model || !source->data || source->bytes < sizeof(uint32))
        return NULL;
    sint32 count = scene_geometry_read_vertex_count(source->data);
    if (count <= 0 || count > SCENE_MESH_VERTEX_CAPACITY)
        return NULL;
    uint32 groups = ((uint32)count + 2u) / 3u;
    if (groups > (source->bytes - sizeof(uint32)) / SCENE_VERTEX_TRIPLE_BYTES)
        return NULL;
    for (uint32 i = 0; i < groups; ++i)
        vertices[i] = scene_geometry_read_vertex_triple(source->data + sizeof(uint32) + i * SCENE_VERTEX_TRIPLE_BYTES);

    sint32 lit = color_kind == HD_COLOR_NORMAL;
    SCENE_FACE_GROUP triangles = scene_model_face_group(face_source, model->triangles, lit ? sizeof(SCENE_LIT_MESH_FACE) : sizeof(SCENE_MESH_TRIANGLE_FACE));
    SCENE_FACE_GROUP quads = scene_model_face_group(face_source, model->quads, lit ? sizeof(SCENE_LIT_MESH_FACE) : sizeof(SCENE_MESH_QUAD_FACE));
    SCENE_NORMAL_REFERENCE normals = {0};
    if (lit)
    {
        if (!face_source->data || model->normals < face_source->encoded_base)
            return NULL;
        normals.view = (GAME_SCENE_NORMAL_DATA){face_source->data, face_source->bytes, face_source->encoded_base};
        normals.offset = model->normals - face_source->encoded_base;
    }
    uint32 triangle_count = (sint32)triangles.count > 0 ? triangles.count : 0;
    uint32 quad_count = (sint32)quads.count > 0 ? quads.count : 0;
    HD_MESH *mesh = hd_allocate_mesh((uint64)triangle_count * 3u + (uint64)quad_count * 6u);
    if (!mesh)
        return NULL;
    mesh->second_group_first = triangle_count * 3u;
    VID_VERTEX16 *dst = vid_mesh_data_16(mesh->geometry);
    if (!hd_emit_model_group(mesh, &dst, vertices, (uint32)count, triangles, 3, color_kind, normals) || !hd_emit_model_group(mesh, &dst, vertices, (uint32)count, quads, 4, color_kind, normals))
    {
        hd_free_mesh(mesh);
        return NULL;
    }
    mesh->point_count = (uint32)count;
    if (color_kind != HD_COLOR_SOURCE)
    {
        mesh->points = malloc((size_t)count * sizeof(*mesh->points));
        if (!mesh->points)
        {
            hd_free_mesh(mesh);
            return NULL;
        }
        for (uint32 i = 0; i < (uint32)count; ++i)
        {
            const SCENE_VERTEX_TRIPLE *triple = &vertices[i / 3u];
            uint32 j = i % 3u;
            mesh->points[i] = (SVECTOR){triple->point[j].x, triple->point[j].y, triple->z[j], 0};
        }
        /* fit the referenced surface and omit unused control points */
        for (const VID_VERTEX16 *vertex = vid_mesh_data_16(mesh->geometry); vertex < dst; ++vertex)
            mesh->points[(uint32)vertex->extra[0]].pad = 1;
    }
    vid_mesh_commit(mesh->geometry);
    vid_mesh_static(mesh->geometry);
    return mesh;
}

static uint16 hd_morph_target(HD_RENDERER *renderer, const RESOURCE_ASSET_SOURCE *source, uint32 count)
{
    if (!source->data || !count || source->bytes < sizeof(uint32) + ((count + 2u) / 3u) * SCENE_VERTEX_TRIPLE_BYTES ||
        scene_geometry_read_vertex_count(source->data) != (sint32)count)
        return 0;
    for (uint32 i = 1; i <= renderer->morph_count; ++i)
        if (renderer->morph_source[i] == source->data)
            return (uint16)i;
    if (renderer->morph_count + 1u == HD_MORPH_ROWS)
        return 0;
    const uint32 row = ++renderer->morph_count;
    renderer->morph_source[row] = source->data;
    float (*pixels)[4] = (float (*)[4])vid_tex_data(renderer->morph) + row * HD_MORPH_WIDTH;
    for (uint32 group = 0; group < (count + 2u) / 3u; ++group)
    {
        const SCENE_VERTEX_TRIPLE triple = scene_geometry_read_vertex_triple(source->data + sizeof(uint32) + group * SCENE_VERTEX_TRIPLE_BYTES);
        for (uint32 j = 0; j < 3u && group * 3u + j < count; ++j)
        {
            uint32 i = group * 3u + j;
            pixels[i][0] = triple.point[j].x;
            pixels[i][1] = triple.point[j].y;
            pixels[i][2] = triple.z[j];
        }
    }
    vid_tex_commit_rows(renderer->morph, row, 1);
    return (uint16)row;
}

HD_MESH *hd_create_mesh(const SCENE_GEOMETRY_MESH *input)
{
    if (input->vertex_source.encoded_base != input->vertices_address)
        return NULL;
    return hd_create_model(input->model_data, &input->vertex_source, &input->model_source, HD_COLOR_SOURCE);
}

static sint32 hd_write_quad_face(HD_MESH *mesh, VID_VERTEX16 *dst, const RESOURCE_ASSET_SOURCE *source, const SCENE_QUAD_FACE_TEXTURE *face, const uint32 *colors)
{
    SVECTOR points[4];
    sint32 xy_indices[4], z_indices[4];
    for (uint32 corner = 0; corner < 4; ++corner)
    {
        uint32 offsets = face->vertex_offsets[corner / 2] >> ((corner & 1u) * 16);
        uint32 xy = offsets & 255u;
        uint32 z = (offsets >> 8) & 255u;
        if (xy > source->bytes - 4 || z > source->bytes - 2)
            return 0;
        memcpy(&points[corner].vx, source->data + xy, sizeof(sint16));
        memcpy(&points[corner].vy, source->data + xy + sizeof(sint16), sizeof(sint16));
        memcpy(&points[corner].vz, source->data + z, sizeof(sint16));
        const uint32 xy_member = xy % SCENE_VERTEX_TRIPLE_BYTES;
        const uint32 z_member = z % SCENE_VERTEX_TRIPLE_BYTES - offsetof(SCENE_VERTEX_TRIPLE, z);
        const uint32 xy_index = xy / SCENE_VERTEX_TRIPLE_BYTES * 3u + xy_member / sizeof(XY);
        const uint32 z_index = z / SCENE_VERTEX_TRIPLE_BYTES * 3u + z_member / sizeof(sint16);
        const sint32 valid = xy_member < sizeof(((SCENE_VERTEX_TRIPLE *)0)->point) && xy_member % sizeof(XY) == 0u &&
            z_member < sizeof(((SCENE_VERTEX_TRIPLE *)0)->z) && z_member % sizeof(sint16) == 0u &&
            xy_index < mesh->point_count && z_index < mesh->point_count;
        xy_indices[corner] = valid ? (sint32)xy_index : -1;
        z_indices[corner] = valid ? (sint32)z_index : -1;
    }
    if (!hd_write_face(mesh, dst, points, colors, face->uv, 4))
        return 0;
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    for (uint32 vertex = 0; vertex < 6; ++vertex)
    {
        const uint32 corner = order[vertex];
        dst[vertex].extra[0] = (float)xy_indices[corner];
        dst[vertex].extra[1] = (float)(z_indices[corner] + 1);
    }
    return 1;
}

static void hd_static_mip_span(HD_MESH *mesh, const VID_VERTEX16 *vertex, uint32 first, uint32 count)
{
    if (!(vertex->tex[2] & HD_DRAW_FILTERED) || !vertex->rect[1])
        return;
    const HD_MIP_SPAN span = {first, count, (uint16)(vertex->tex[0] & 0x19Fu), vertex->tex[1], {vertex->rect[0], vertex->rect[1]}};
    if (mesh->mip_count)
    {
        HD_MIP_SPAN *last = &mesh->mips[mesh->mip_count - 1u];
        if (last->first + last->count == first && last->page == span.page && last->clut == span.clut && last->region[0] == span.region[0] && last->region[1] == span.region[1])
        {
            last->count += count;
            return;
        }
    }
    if (mesh->mip_count == mesh->mip_capacity)
    {
        uint64 capacity = (uint64)mesh->mip_capacity * 2u + 8u;
        if (capacity > UINT32_MAX / sizeof(*mesh->mips))
            return;
        HD_MIP_SPAN *ranges = realloc(mesh->mips, (size_t)capacity * sizeof(*ranges));
        if (!ranges)
            return;
        mesh->mips = ranges;
        mesh->mip_capacity = (uint32)capacity;
    }
    mesh->mips[mesh->mip_count++] = span;
}

static HD_MESH *hd_create_quad_mesh(RESOURCE_ASSET_SOURCE vertices, SCENE_FACE_GROUP gouraud, SCENE_FACE_GROUP flat, sint32 static_surfaces)
{
    if (!vertices.data || vertices.bytes < sizeof(uint32))
        return NULL;
    sint32 count = scene_geometry_read_vertex_count(vertices.data);
    if (count <= 0 || count > SCENE_SPRITE_PROJECTION_CAPACITY)
        return NULL;
    uint32 bytes = ((uint32)count + 2u) / 3u * SCENE_VERTEX_TRIPLE_BYTES;
    if (bytes > vertices.bytes - 4)
        return NULL;
    vertices.data += 4;
    vertices.bytes = bytes;
    uint32 gouraud_count = (sint32)gouraud.count > 0 ? gouraud.count : 0;
    uint32 flat_count = (sint32)flat.count > 0 ? flat.count : 0;
    HD_MESH *mesh = hd_allocate_mesh(((uint64)gouraud_count + flat_count) * 6u);
    if (!mesh)
        return NULL;
    mesh->second_group_first = gouraud_count * 6u;
    mesh->point_count = (uint32)count;
    VID_VERTEX16 *dst = vid_mesh_data_16(mesh->geometry);
    for (uint32 i = 0; i < gouraud_count; ++i, dst += 6)
    {
        const SCENE_GOURAUD_QUAD_FACE *face = (const SCENE_GOURAUD_QUAD_FACE *)(gouraud.records + i * gouraud.stride);
        if (!hd_write_quad_face(mesh, dst, &vertices, &face->texture, face->color))
        {
            hd_free_mesh(mesh);
            return NULL;
        }
    }
    for (uint32 i = 0; i < flat_count; ++i, dst += 6)
    {
        const SCENE_FLAT_QUAD_FACE *face = (const SCENE_FLAT_QUAD_FACE *)(flat.records + i * flat.stride);
        const uint32 color[4] = {face->color, face->color, face->color, face->color};
        if (!hd_write_quad_face(mesh, dst, &vertices, &face->texture, color))
        {
            hd_free_mesh(mesh);
            return NULL;
        }
    }
    if (static_surfaces)
    {
        const VID_VERTEX16 *data = vid_mesh_data_16(mesh->geometry);
        for (uint32 i = 0; i < mesh->count; ++i)
        {
            const sint16 *point = data[i].pos;
            float x = point[0], y = point[1], z = point[2];
            mesh->radius = fmaxf(mesh->radius, x * x + y * y + z * z);
        }
        mesh->radius = sqrtf(mesh->radius);
        for (uint32 first = 0; first < mesh->count; first += 6u)
            hd_static_mip_span(mesh, &data[first], first, 6u);
    }
    vid_mesh_commit(mesh->geometry);
    vid_mesh_static(mesh->geometry);
    return mesh;
}

static HD_MESH *hd_create_terrain_mesh(const TERRAIN_MODEL_TABLE *models, uint32 id)
{
    const SCENE_TERRAIN_MODEL_HEADER *header = terrain_model_header(models, id);
    return hd_create_quad_mesh(terrain_model_vertices(models, header), terrain_model_faces(models, header, 0), terrain_model_faces(models, header, 1), 1);
}

HD_WORLD_POSE hd_world_pose(const NATIVE_POSE *input)
{
    HD_WORLD_POSE pose;
    MATRIXF matrix;
    VECTORF angles = {
        (input->angles[0] & 0x3FFFu) * (RAD12 / 4.0f),
        (input->angles[1] & 0x3FFFu) * (RAD12 / 4.0f),
        (input->angles[2] & 0x3FFFu) * (RAD12 / 4.0f),
    };
    RotMatrixYXZf(&angles, &matrix);
    MatrixQuatf(&matrix, &pose.rotation);
    memcpy(pose.position, input->position, sizeof(pose.position));
    return pose;
}

HD_POSE hd_view_pose(const HD_WORLD_POSE camera[2], const HD_WORLD_POSE object[2], uint32 level, float phase)
{
    HD_POSE pose;
    QUATF camera_rotation, model_rotation;
    MATRIXF view;
    float position[3];
    if (level > 2)
        abort();
    float units_per_word = (float)(1u << level) / 4096.0f;
    pose.scale = 1.0f / (float)(1u << level);
    phase = phase < 0.0f ? 0.0f : phase > 1.0f ? 1.0f : phase;
    SlerpQuatf(&camera[0].rotation, &camera[1].rotation, phase, &camera_rotation);
    SlerpQuatf(&object[0].rotation, &object[1].rotation, phase, &model_rotation);
    camera_rotation.x = -camera_rotation.x;
    camera_rotation.y = -camera_rotation.y;
    camera_rotation.z = -camera_rotation.z;
    MulQuatf(&camera_rotation, &model_rotation, &pose.rotation);
    QuatMatrixf(&camera_rotation, &view);
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        /* interpolate signed displacements across the native position wrap */
        float relative = (float)(sint32)(object[1].position[axis] - camera[1].position[axis]);
        float camera_motion = (float)(sint32)(camera[1].position[axis] - camera[0].position[axis]);
        float model_motion = (float)(sint32)(object[1].position[axis] - object[0].position[axis]);
        position[axis] = (relative + (1.0f - phase) * (camera_motion - model_motion)) * units_per_word;
    }
    VECTORF offset = {position[0], position[1], position[2]};
    ApplyMatrixf(&view, &offset, &pose.translation);
    return pose;
}

static sint32 hd_begin_geometry_pass(HD_RENDERER *renderer, VID_RECT viewport, float focal, float near_plane, float far_plane, uint32 texture_window, float data[HD_DRAW_VECTORS][4])
{
    if (viewport.w <= 0 || viewport.h <= 0 || focal <= 0.0f || near_plane <= 0.0f || far_plane <= near_plane)
        return 0;
    data[3][1] = focal * (2.0f / 240.0f);
    data[3][0] = data[3][1] * (float)viewport.h / (float)viewport.w;
    data[3][2] = (far_plane + near_plane) / (far_plane - near_plane);
    data[13][1] = (float)renderer->depth_mask;
    data[3][3] = -2.0f * near_plane * far_plane / (far_plane - near_plane);
    data[4][0] = (float)(texture_window & 0xFFFFFu);
    vid_viewport(viewport);
    data[5][3] = vid_mask_available() ? 1.0f : 0.0f;
    vid_pass(data[5][3] ? renderer->world_mask[0][0] : renderer->material[0]);
    renderer->translucent_count = 0;
    return 1;
}

static const uint8 hd_blend_pass[4] = {1, 2, 3, 2};

static sint32 hd_queue_face(HD_RENDERER *renderer, const HD_MESH *mesh, const HD_TRANSLUCENT_FACE *face, const float data[HD_DRAW_VECTORS][4], sint32 bucket, VID_MATERIAL *material, float mask_pass)
{
    if (renderer->translucent_count == renderer->translucent_capacity)
    {
        uint64 capacity = (uint64)renderer->translucent_capacity * 2u + 32u;
        if (capacity > UINT32_MAX / sizeof(HD_TRANSLUCENT_DRAW))
            return 0;
        HD_TRANSLUCENT_DRAW *draws = realloc(renderer->translucent, (size_t)capacity * sizeof(*draws));
        if (!draws)
            return 0;
        renderer->translucent = draws;
        renderer->translucent_capacity = (uint32)capacity;
    }
    uint32 order = renderer->translucent_count++;
    HD_TRANSLUCENT_DRAW *draw = &renderer->translucent[order];
    draw->mesh = mesh;
    draw->face = face;
    draw->order = (uint64)order << 32;
    draw->bucket = bucket;
    draw->material = material;
    memcpy(draw->data, data, sizeof(draw->data));
    draw->data[5][2] = vid_mat_read(material)->blend ? (float)(face->blend + 1u) : 0.0f;
    draw->data[5][3] = mask_pass;
    return 1;
}

static float hd_palette_band(const HD_RENDERER *renderer, uint32 bucket)
{
    return renderer->depth_palette_ready && bucket < HD_DEPTH_BUCKETS ? (float)(renderer->depth_band[bucket] + 1u) : 0.0f;
}

static uint16 hd_mip_palette_word(const HD_RENDERER *renderer, uint32 clut, uint32 index, sint32 radial)
{
    uint32 x = ((clut & 63u) * 16u + index) & 1023u, y = (clut >> 6u) & 511u;
    if (radial && x - HD_DEPTH_PALETTE_X < HD_DEPTH_PALETTE_W && y - HD_DEPTH_PALETTE_Y < HD_DEPTH_PALETTE_H)
        return renderer->unfogged_palette[(y - HD_DEPTH_PALETTE_Y) * HD_DEPTH_PALETTE_W + x - HD_DEPTH_PALETTE_X];
    return VRAM[y * GPU_VRAM_WIDTH + x];
}

static void hd_update_static_mip(HD_RENDERER *renderer, HD_MIP_IMAGE *image, uint32 w, uint32 h)
{
    uint32 depth = (image->layout.page >> 7u) & 3u;
    uint32 shift = 2u - depth;
    uint32 x = (image->layout.page & 15u) * 64u;
    uint32 y = ((image->layout.page >> 4u) & 1u) * 256u + (image->layout.region[0] >> 8u);
    uint32 start = image->layout.region[0] & 255u;
    uint32 width = w == 256u ? 512u : w, height = h == 256u ? 512u : h;
    uint16 clut[256];
    uint64 fingerprint = 14695981039346656037ull;
    uint32 colors = depth == 0 ? 16u : depth == 1 ? 256u : 0u;
    for (uint32 i = 0; i < colors; ++i)
    {
        clut[i] = hd_mip_palette_word(renderer, image->layout.clut, i, image->radial);
        fingerprint = (fingerprint ^ clut[i]) * 1099511628211ull;
    }
    for (uint32 v = 0; v < h; ++v)
        for (uint32 word = start >> shift; word <= (start + w - 1u) >> shift; ++word)
            fingerprint = (fingerprint ^ VRAM[(y + v) * GPU_VRAM_WIDTH + ((x + word) & 1023u)]) * 1099511628211ull;
    image->epoch = renderer->mip_epoch;
    if (image->valid && image->fingerprint == fingerprint)
        return;
    uint8 *rgba[2] = {vid_tex_data(image->texture[0]), vid_tex_data(image->texture[1])};
    memset(rgba[0], 0, (size_t)width * height * 4u);
    memset(rgba[1], 0, (size_t)width * height * 4u);
    for (uint32 v = 0; v < height; ++v)
        for (uint32 u = 0; u < width; ++u)
        {
            uint32 texel = w == 256u ? (u + 128u) & 255u : start + u;
            uint32 row = h == 256u ? (v + 128u) & 255u : v;
            uint32 word = VRAM[(y + row) * GPU_VRAM_WIDTH + ((x + (texel >> shift)) & 1023u)];
            if (colors)
            {
                uint32 bits = depth ? 8u : 4u;
                word = clut[(word >> ((texel & ((1u << shift) - 1u)) * bits)) & (colors - 1u)];
            }
            if (!word)
                continue;
            uint8 *pixel = rgba[word >> 15u] + ((size_t)v * width + u) * 4u;
            for (uint32 channel = 0; channel < 3u; ++channel)
            {
                uint32 component = (word >> (channel * 5u)) & 31u;
                pixel[channel] = (uint8)((component << 3u) | (component >> 2u));
            }
            pixel[3] = 255;
        }
    vid_tex_commit(image->texture[0]);
    vid_tex_commit(image->texture[1]);
    image->fingerprint = fingerprint;
    image->valid = 1;
}

static VID_MATERIAL *hd_mip_material(HD_RENDERER *renderer, const HD_MIP_SPAN *span, const float data[HD_DRAW_VECTORS][4], uint32 mask, uint32 pass)
{
    const sint32 fade = pass == 0 && data[21][0] > 0.0f;
    VID_MATERIAL *base = fade ? renderer->terrain_fade[mask] : mask ? renderer->world_mask[mask - 1u][pass] : renderer->material[pass];
    if (!span || ((uint32)data[4][0] & 1023u))
        return base;
    sint32 banded = hd_uses_bucket_palette(span->page, span->clut);
    sint32 radial = banded && renderer->unfogged_palette && data[14][3] > 0.0f;
    if (banded && ((!radial && renderer->depth_palette_ready) || (radial && (span->page & 128u))))
        return base;
    uint32 w = (span->region[1] & 255u) + 1u, h = (span->region[1] >> 8u) + 1u;
    HD_MIP_IMAGE *image = renderer->static_mips;
    while (image && (image->layout.page != span->page || image->layout.clut != span->clut || image->layout.region[0] != span->region[0] || image->layout.region[1] != span->region[1] || image->radial != radial))
        image = image->next;
    if (!image)
    {
        image = calloc(1, sizeof(*image));
        if (!image)
            return base;
        image->layout = *span;
        image->radial = radial;
        for (uint32 i = 0; i < 2u; ++i)
            image->texture[i] = vid_tex_create(w == 256u ? 512u : w, h == 256u ? 512u : h);
        if (!image->texture[0] || !image->texture[1])
        {
            vid_tex_free(image->texture[0]);
            vid_tex_free(image->texture[1]);
            free(image);
            return base;
        }
        image->next = renderer->static_mips;
        renderer->static_mips = image;
    }
    if (!image->valid || image->epoch != renderer->mip_epoch)
        hd_update_static_mip(renderer, image, w, h);
    VID_MATERIAL **handle = fade ? &image->fade[mask] : &image->material[mask][pass];
    if (!*handle)
    {
        *handle = vid_mat_create();
        if (!*handle)
            return base;
        VID_MATERIAL_DATA *material = vid_mat_data(*handle);
        *material = *vid_mat_read(base);
        for (uint32 i = 0; i < 2u; ++i)
        {
            material->aux[4u + i] = image->texture[i];
            material->aux_filter[4u + i] = VID_FILTER_TRILINEAR;
        }
        vid_mat_commit(*handle);
    }
    return *handle;
}

static sint32 hd_queue_translucent(HD_RENDERER *renderer, const HD_MESH *mesh, float data[HD_DRAW_VECTORS][4], const HD_BUCKET_FACE *faces, uint32 count)
{
    sint32 masked = data[5][3] != 0;
    uint32 palette = 0, mip = 0;
    float base_band = data[13][2];
    for (uint32 i = 0; i < mesh->translucent_count; ++i)
    {
        const HD_TRANSLUCENT_FACE *face = &mesh->translucent[i];
        float depth = data[2][3];
        for (uint32 axis = 0; axis < 3; ++axis)
            depth += face->center[axis] * data[2][axis];
        sint32 bucket = (sint32)floorf(depth * data[4][1] / 8.0f);
        while (palette < count && faces[palette].first + faces[palette].count <= face->first)
            ++palette;
        data[13][2] = palette < count && faces[palette].first <= face->first ? hd_palette_band(renderer, faces[palette].bucket) : base_band;
        uint32 pass = hd_blend_pass[face->blend];
        while (mip < mesh->mip_count && mesh->mips[mip].first + mesh->mips[mip].count <= face->first)
            ++mip;
        const HD_MIP_SPAN *span = mip < mesh->mip_count && mesh->mips[mip].first <= face->first ? &mesh->mips[mip] : NULL;
        VID_MATERIAL *material = hd_mip_material(renderer, span, data, masked ? 2u : 0u, pass);
        data[15][3] = vid_mat_read(material)->aux[4] != NULL;
        if (!hd_queue_face(renderer, mesh, face, data, bucket, material, masked ? 2.0f : 0.0f))
            return 0;
    }
    data[13][2] = base_band;
    data[15][3] = 0.0f;
    return 1;
}

static int hd_translucent_order(const void *left, const void *right)
{
    const HD_TRANSLUCENT_DRAW *a = left, *b = right;
    if (a->bucket != b->bucket)
        return a->bucket > b->bucket ? -1 : 1;
    /* original ordering-table links prepend within each bucket */
    return (a->order < b->order) - (a->order > b->order);
}

static sint32 hd_draw_translucent(HD_RENDERER *renderer)
{
    if (!renderer->translucent_count)
        return 1;
    qsortPSX(renderer->translucent, renderer->translucent_count, sizeof(*renderer->translucent), hd_translucent_order);
    VID_MATERIAL *previous = NULL;
    for (uint32 i = 0; i < renderer->translucent_count; ++i)
    {
        const HD_TRANSLUCENT_DRAW *draw = &renderer->translucent[i];
        if (draw->material != previous)
        {
            vid_pass(draw->material);
            previous = draw->material;
        }
        vid_uniforms(draw->data[0], HD_DRAW_VECTORS);
        if (!vid_submit(draw->mesh->geometry, NULL, draw->face->first, draw->face->count))
            return 0;
    }
    renderer->translucent_count = 0;
    return 1;
}

static sint32 hd_submit_material_ranges(HD_RENDERER *renderer, const HD_MESH *mesh, float data[HD_DRAW_VECTORS][4], const HD_BUCKET_FACE *faces, uint32 count)
{
    if (!mesh->mip_count && !count)
    {
        if (data[21][0] > 0.0f)
            vid_pass(renderer->terrain_fade[(uint32)data[5][3]]);
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        return vid_submit(mesh->geometry, NULL, 0, mesh->count);
    }
    float base_band = data[13][2];
    uint32 palette = 0, mip = 0;
    uint32 mask = (uint32)data[5][3];
    for (uint32 first = 0; first < mesh->count;)
    {
        uint32 end = mesh->count;
        float band = base_band;
        while (palette < count && faces[palette].first + faces[palette].count <= first)
            ++palette;
        if (palette < count)
        {
            const HD_BUCKET_FACE *face = &faces[palette];
            if (first < face->first)
                end = face->first;
            else
            {
                band = hd_palette_band(renderer, face->bucket);
                end = face->first + face->count;
                uint32 next = palette + 1u;
                while (next < count && faces[next].first == end && hd_palette_band(renderer, faces[next].bucket) == band)
                    end += faces[next++].count;
            }
        }
        while (mip < mesh->mip_count && mesh->mips[mip].first + mesh->mips[mip].count <= first)
            ++mip;
        const HD_MIP_SPAN *span = NULL;
        if (mip < mesh->mip_count)
        {
            const HD_MIP_SPAN *candidate = &mesh->mips[mip];
            if (candidate->first <= first)
                span = candidate;
            uint32 boundary = span ? span->first + span->count : candidate->first;
            if (end > boundary)
                end = boundary;
        }
        VID_MATERIAL *material = hd_mip_material(renderer, span, data, mask, 0);
        data[13][2] = band;
        data[15][3] = vid_mat_read(material)->aux[4] != NULL;
        vid_pass(material);
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        if (!vid_submit(mesh->geometry, NULL, first, end - first))
            return 0;
        first = end;
    }
    data[13][2] = base_band;
    data[15][3] = 0.0f;
    vid_pass(mask ? renderer->world_mask[mask - 1u][0] : renderer->material[0]);
    return 1;
}

static sint32 hd_submit_geometry(HD_RENDERER *renderer, const HD_MESH *mesh, const HD_POSE *pose, float data[HD_DRAW_VECTORS][4], const HD_BUCKET_FACE *faces, uint32 count)
{
    MATRIXF matrix;
    QuatMatrixf(&pose->rotation, &matrix);
    for (uint32 row = 0; row < 3; ++row)
        memcpy(data[row], matrix.m[row], sizeof(matrix.m[row]));
    data[0][3] = pose->translation.vx;
    data[1][3] = pose->translation.vy;
    data[2][3] = pose->translation.vz;
    data[4][1] = pose->scale;
    if (!renderer->depth_palette_ready)
        count = 0;
    if (!hd_queue_translucent(renderer, mesh, data, faces, count))
        return 0;
    if (!hd_submit_material_ranges(renderer, mesh, data, faces, count))
        return 0;
    if (data[5][3])
    {
        data[5][3] = 2.0f;
        vid_pass(renderer->world_mask[1][0]);
        if (!hd_submit_material_ranges(renderer, mesh, data, faces, count))
            return 0;
        data[5][3] = 1.0f;
        vid_pass(renderer->world_mask[0][0]);
    }
    return 1;
}

sint32 hd_draw_mesh(HD_RENDERER *renderer, const HD_MESH *mesh, const HD_POSE *pose, VID_RECT viewport, float focal, float near_plane, float far_plane, uint32 texture_window)
{
    float data[HD_DRAW_VECTORS][4] = {0};
    return hd_begin_geometry_pass(renderer, viewport, focal, near_plane, far_plane, texture_window, data) && hd_submit_geometry(renderer, mesh, pose, data, NULL, 0) && hd_draw_translucent(renderer);
}

enum
{
    HD_TERRAIN_MODELS = 0x200,
    HD_TERRAIN_PASSES = 2
};

static const float hd_mission_near = 31.0f;
static const float hd_mission_far = 31.0f + 0x77D9;
enum { HD_TERRAIN_GRID = 55, HD_FAR_TERRAIN_VERTICES = 78 * 78 * 6 };

typedef struct
{
    HD_MESH *mesh;
    uint32 position[3];
    HD_BUCKET_LIST palette;
} HD_TERRAIN_TILE;

typedef struct
{
    HD_TERRAIN_TILE tiles[HD_TERRAIN_GRID * HD_TERRAIN_GRID + SCENE_TERRAIN_TILE_CAPACITY];
    uint32 count;
    float depth_cue[2];
} HD_TERRAIN_PASS;

typedef struct
{
    HD_MESH *mesh;
    const void *model, *geometry_model;
    const uint8 *vertices;
    HD_WORLD_POSE pose[2];
    uint32 level;
    sint32 seen, continuous, sprite, aircraft, palette_source_matches;
    HD_BUCKET_LIST palette;
    uint16 morph_row;
    float morph[2];
} HD_MISSION_OBJECT;

enum
{
    HD_MESH_EFFECTS_PER_OBJECT = 6,
    HD_MESH_EFFECT_CAPACITY = HD_MISSION_OBJECT_CAPACITY * HD_MESH_EFFECTS_PER_OBJECT
};

enum
{
    HD_MESH_EFFECT_BILLBOARD,
    HD_MESH_EFFECT_GLOW,
    HD_MESH_EFFECT_RING
};

typedef struct
{
    const void *packet;
    GpuDrawPrimitive draw[2];
    HD_TRANSLUCENT_FACE face;

    union
    {
        VECTORF corners[2][4];
        float offsets[4][2];
    } source;

    uint32 slot, bucket, command_word, halves, step, draw_order;
    uint8 form, variant, continuous, seen, native;
} HD_MESH_EFFECT_QUAD;

enum
{
    HD_AIRCRAFT_PARTS = 5
};

typedef struct
{
    HD_MESH *mesh;
    const SCENE_MESH_MODEL_HEADER *model;
    const uint8 *vertices;
} HD_AIRCRAFT_PART;

typedef struct
{
    HD_AIRCRAFT_PART parts[HD_AIRCRAFT_PARTS];
    HD_WORLD_POSE pose[2];
    HD_POSE relative_pose[2];
    float lighting[HD_LIGHT_VECTORS][4];
    uint16 morph_rows[10];
    float controls[2][4];
    uint32 level, mesh_level, view_relative, palette_bucket;
    sint32 seen, continuous;
} HD_AIRCRAFT;

typedef struct
{
    uint32 position[2][2][3];
    GpuDrawPrimitive draw;
    uint32 shape, radius, variant, lifetime[2];
    uint8 seen, continuous;
} HD_MISSION_PARTICLE;

enum
{
    HD_TRAIL_GROUPS = 32,
    HD_TRAIL_SECTIONS = 32,
    HD_TRAIL_DRAWS = HD_TRAIL_GROUPS * (HD_TRAIL_SECTIONS - 1) * (3 + 4)
};

enum
{
    HD_ENGINE_EMITTERS = 2,
    HD_ENGINE_QUADS = 2,
    HD_ENGINE_DRAWS = (SCENE_GEOMETRY_ANIMATED_CAPACITY - 1) * HD_ENGINE_EMITTERS * HD_ENGINE_QUADS,
    HD_HEAT_SEGMENTS = 16,
    HD_HEAT_POINTS = HD_ENGINE_EMITTERS * HD_HEAT_SEGMENTS,
    HD_HEAT_CAPACITY = (SCENE_GEOMETRY_ANIMATED_CAPACITY - 1) * HD_HEAT_POINTS
};

typedef struct
{
    uint32 position[2][4][3];
    VECTORF view[4];
    uint32 sequence;
    uint8 seen, published;
} HD_TRAIL_SECTION;

typedef struct
{
    uint32 color[4];
    sint16 clip[4];
    uint16 palette_bucket;
    uint8 observed, mask, blend;
} HD_EFFECT_SURFACE;

typedef struct
{
    const void *packet;
    const HD_TRAIL_SECTION *ends[2];
    HD_EFFECT_SURFACE surface;
    sint16 side[2];
    uint8 family, line;
} HD_TRAIL_DRAW;

typedef struct
{
    const uint32 *packet;
    VECTORF corners[2][4];
    HD_EFFECT_SURFACE surface;
    uint8 continuous, seen;
} HD_ENGINE_FACE;

typedef struct
{
    HD_ENGINE_FACE *faces;
    uint32 slot;
} HD_ENGINE_DRAW;

typedef struct
{
    VECTORF position[2];
    float pattern_row[2];
    uint8 seen, continuous;
} HD_HEAT_SEGMENT;

typedef struct
{
    SVECTOR points[2][HD_HALO_SECTORS + 1];

    struct
    {
        const void *packet;
        HD_EFFECT_SURFACE surface;
    } sectors[HD_HALO_SECTORS];

    const void *first;
    size_t bytes;
    XY center;
    uint32 slot;
    uint8 continuous;
} HD_HALO;

enum
{
    HD_DRIFT_DOTS,
    HD_DRIFT_SPRITE,
    HD_DRIFT_BILLBOARD,
    HD_DRIFT_SLOTS = EFFECT_DRIFT_PRIMARY_SLOTS + EFFECT_DRIFT_SECONDARY_SLOTS
};

typedef struct
{
    uint32 position[2][3];
    MATRIXF transform[2];
    SVECTOR points[EFFECT_DRIFT_SHAPE_DOTS];
    uint32 colors[EFFECT_DRIFT_SHAPE_DOTS];
    HD_EFFECT_SURFACE surface;
    GpuDrawPrimitive primitive;
    float corners[2][4][2];
    const void *packet;
    uint8 count, continuous, form, has_basis;
} HD_DRIFT;

typedef struct
{
    uint32 position[2][3];
    float radius[2][2];
    HD_EFFECT_SURFACE surface;
    const void *packet;
    uint16 bucket;
    uint8 sectors, annulus, continuous;
} HD_RADIAL;

typedef struct
{
    uint32 position[2][3];
    QUATF rotation[2];
    float scale[2];
    uint8 seen, continuous;
} HD_RENDER_MESH_POSE;

typedef struct
{
    HD_EFFECT_SURFACE surface;
    HD_TRANSLUCENT_FACE face;
    const void *packet;
    uint16 bucket;
    uint8 slot, sector;
} HD_RENDER_MESH_DRAW;

typedef struct
{
    HD_EFFECT_SURFACE surface;
    HD_TRANSLUCENT_FACE face;
    const void *packet, *order;
    float offset[2][4][2];
    uint8 slot, second;
} HD_SEGMENT_DRAW;

typedef struct
{
    HD_SEGMENT_DRAW draws[HD_SEGMENT_QUADS];
    uint8 seen, previous, circle;
} HD_SEGMENT_LAYER;

typedef struct
{
    uint32 position[2][2][3];
    HD_SEGMENT_LAYER layer[HD_SEGMENT_LAYERS];
    uint16 bucket;
    uint8 continuous;
} HD_SEGMENT;

enum
{
    HD_SCREEN_EFFECT_TRIANGLES = 16,
    HD_COCKPIT_QUADS = 5
};

typedef struct
{
    const uint8 *first;
    size_t bytes;
    GpuDrawPrimitive primitive[HD_SCREEN_EFFECT_TRIANGLES];
    HD_TRANSLUCENT_FACE faces[HD_SCREEN_EFFECT_TRIANGLES];
    float rewind[HD_SCREEN_EFFECT_TRIANGLES][3][2];
    struct
    {
        const void *packet;
        XY points[4];
        float rewind[4][2];
        uint32 kind, flip;
    } pose[HD_COCKPIT_QUADS];
    uint32 pose_mask, previous_mask;
    uint32 count;
} HD_SCREEN_EFFECT;

enum
{
    HD_WEATHER_CAPACITY = HD_WEATHER_LAYERS * HD_WEATHER_SAMPLES,
    HD_DETAIL_SPRITE_START = HD_WEATHER_CAPACITY + HD_DETAIL_STRIPS,
    HD_LOCAL_QUAD_CAPACITY = HD_DETAIL_SPRITE_START + UINT8_MAX
};

enum
{
    HD_LOCAL_WEATHER,
    HD_LOCAL_STRIP,
    HD_LOCAL_BILLBOARD,
    HD_LOCAL_PLANE
};

typedef struct
{
    SVECTOR corners[2][4];
    const void *packet;
    GpuDrawPrimitive draw[2];
    HD_TRANSLUCENT_FACE face;
    uint16 bucket;
    uint16 size[2];
    uint32 source_color;
    uint16 weather_page;
    uint8 weather_variant, weather_layer;
    uint8 form, halves, continuous;
} HD_LOCAL_QUAD;

enum
{
    HD_DETAIL_LINE_CAPACITY = HD_DETAIL_LINE_GROUPS * HD_DETAIL_LINES_PER_GROUP,
    HD_DETAIL_LINE_COMMAND_WORDS = 4,
    HD_DETAIL_LINE_GROUP_BYTES = (1 + HD_DETAIL_LINES_PER_GROUP * HD_DETAIL_LINE_COMMAND_WORDS) * sizeof(uint32)
};

typedef struct
{
    VECTORF endpoints[2][2];
    GpuDrawPrimitive draw;
    HD_TRANSLUCENT_FACE face;
    uint8 observed, continuous;
} HD_DETAIL_LINE;

typedef struct
{
    const void *packet;
    uint32 kind;

    union
    {
        SVECTOR corners[4];
        uint16 grid[3];
        uint8 row_endpoint[4];
    } source;
} HD_SKY_PACKET;

enum
{
    HD_SKY_DOME,
    HD_SKY_SLICE,
    HD_SKY_HORIZON,
    HD_SKY_PANORAMA
};

enum
{
    HD_SKY_PACKET_CAPACITY = HD_SKY_SLICE_GROUPS * HD_SKY_SLICE_WINDOW * HD_SKY_SLICE_POINTS,
    HD_SKY_PACKET_PART = 1 + 2 * HD_SKY_TUNNEL_ROWS * HD_SKY_TUNNEL_POINTS,
    HD_SKY_NOISE_SOURCE = HD_SKY_PACKET_PART + 2 * HD_SKY_PACKET_CAPACITY,
    HD_SKY_MODE_FOUR_SOURCE,
    HD_SKY_DOME_SOURCE
};

typedef char hd_sky_packet_capacity_check[HD_SKY_PACKET_CAPACITY >= (HD_SKY_DOME_LEVELS + 2) * HD_SKY_DOME_SEGMENTS ? 1 : -1];

typedef struct
{
    SVECTOR points[HD_SKY_NOISE_POINTS];
    sint32 base[3];
    uint32 point_count;
    float attenuation;
} HD_SKY_NOISE_FRAME;

typedef struct
{
    SVECTOR points[4];
    uint32 colors[4];
    uint16 uv[4], page, clut;
    uint8 count, blend;
} HD_SKY_DOME_FACE;

static struct
{
    HD_RENDERER *renderer;
    VID_TARGET *target;
    HD_MISSION_OBJECT objects[HD_MISSION_OBJECT_CAPACITY];
    uint8 object_order[HD_MISSION_OBJECT_CAPACITY];
    uint32 object_count, sprite_count;
    float sprite_depth_cue[2];
    HD_MESH_EFFECT_QUAD mesh_effects[HD_MISSION_OBJECT_CAPACITY][HD_MESH_EFFECTS_PER_OBJECT];
    HD_MESH_EFFECT_QUAD *mesh_effect_order[HD_MESH_EFFECT_CAPACITY];
    HD_MESH_EFFECT_QUAD *mesh_billboard_order[HD_MISSION_OBJECT_CAPACITY];
    uint32 mesh_billboard_count;
    uint32 mesh_effect_count;
    uint32 mesh_effect_step, mesh_effect_observed;
    const uint8 *mesh_effect_first;
    size_t mesh_effect_bytes;

    struct
    {
        const uint32 *ordering;
        sint32 bucket, next_band;
        sint32 requested, force_mask;
        uint16 boundary[HD_DEPTH_BANDS];
        HD_BUCKET_FACE *faces;
        uint32 count, capacity;
    } depth_palette;

    struct
    {
        uint16 base[HD_PALETTE_WORDS], current[HD_PALETTE_WORDS];
        uint8 animated[HD_PALETTE_WORDS];
        uint32 color;
        sint16 near_plane, far_plane;
        sint32 available, copying, ready;
    } terrain_fog;

    HD_MESH *aircraft_models;
    HD_AIRCRAFT aircraft[MISSION_ACTOR_COUNT];
    VECTORF mission_sun;
    float mission_sun_color[3];
    float shadow_projection[3][4], shadow_phase;
    uint32 shadow_window;
    sint32 shadow_ready;
    uint8 aircraft_order[MISSION_ACTOR_COUNT];
    uint32 aircraft_count;
    HD_MESH *terrain_models[HD_TERRAIN_MODELS];
    uint8 terrain_loaded[HD_TERRAIN_MODELS];
    uint32 terrain_texture_revision;
    HD_TERRAIN_PASS terrain[HD_TERRAIN_PASSES];
    uint32 terrain_anchor[3];
    uint32 far_terrain_revision;
    sint32 far_terrain_seen;
    uint32 terrain_count;
    HD_MESH far_terrain;
    float far_terrain_cue[2];
    float far_terrain_color[3];
    HD_MISSION_PARTICLE particles[PARTICLE_CAPACITY];
    uint8 particle_order[PARTICLE_CAPACITY];
    uint32 particle_count;
    HD_MESH particle_mesh;
    HD_TRANSLUCENT_FACE particle_faces[PARTICLE_CAPACITY];
    const void *particle_packets;
    size_t particle_bytes;
    XY particle_center;
    HD_TRAIL_SECTION trail_sections[HD_TRAIL_FAMILIES][HD_TRAIL_GROUPS][HD_TRAIL_SECTIONS];
    HD_TRAIL_DRAW trail_draws[HD_TRAIL_DRAWS];
    HD_TRANSLUCENT_FACE effect_faces[HD_TRAIL_DRAWS + HD_ENGINE_DRAWS + HD_HALO_SECTORS];
    HD_MESH effect_mesh, flare_mesh[2];
    const void *trail_packets;
    size_t trail_bytes;
    uint32 trail_count, effect_capacity;
    XY trail_center;
    HD_ENGINE_FACE engines[MISSION_ACTOR_COUNT][HD_ENGINE_EMITTERS][HD_ENGINE_QUADS];
    HD_ENGINE_DRAW engine_draws[HD_ENGINE_DRAWS / HD_ENGINE_QUADS];
    uint32 engine_count;
    HD_HEAT_SEGMENT heat[MISSION_ACTOR_COUNT][HD_ENGINE_EMITTERS][HD_HEAT_SEGMENTS];
    uint32 heat_count;
    const void *engine_first;
    size_t engine_bytes;
    XY engine_center;
    HD_HALO halo;
    HD_DRIFT drift[HD_DRIFT_SLOTS];
    HD_TRANSLUCENT_FACE drift_faces[HD_DRIFT_SLOTS];
    uint16 drift_order[HD_DRIFT_SLOTS];
    uint32 drift_count, drift_primitives;
    const uint8 *drift_first;
    size_t drift_bytes;
    XY drift_center;
    HD_RADIAL radial[EFFECT_RENDER_CAPACITY];
    HD_TRANSLUCENT_FACE radial_faces[EFFECT_RENDER_CAPACITY];
    uint8 radial_order[EFFECT_RENDER_CAPACITY];
    uint32 radial_count, radial_sectors;
    HD_RENDER_MESH_POSE render_mesh[EFFECT_RENDER_CAPACITY];
    HD_RENDER_MESH_DRAW render_mesh_draws[EFFECT_RENDER_CAPACITY * HD_RENDER_MESH_SECTORS];
    uint32 render_mesh_count;
    HD_SEGMENT segments[EFFECT_SEGMENT_CAPACITY];
    HD_SEGMENT_DRAW *segment_draws[EFFECT_SEGMENT_CAPACITY * HD_SEGMENT_LAYERS * HD_SEGMENT_QUADS];
    uint32 segment_count;
    HD_SCREEN_EFFECT cockpit_effect;
    HD_TRANSLUCENT_FACE scene_halo_faces;
    struct
    {
        const void *first;
        size_t bytes;
        VECTORF direction;
        uint32 color, tick;
    } scene_halo;
    struct
    {
        VECTORF direction, disk[4];
        uint32 flags;
        float ground;
    } flare;
    const uint8 *flare_packets;
    size_t flare_bytes;
    HD_LOCAL_QUAD local_quads[HD_LOCAL_QUAD_CAPACITY];
    HD_LOCAL_QUAD *local_quad_order[HD_LOCAL_QUAD_CAPACITY];
    HD_LOCAL_QUAD *local_source_order[HD_LOCAL_QUAD_CAPACITY];
    uint32 local_quad_count, local_source_count;
    const void *local_quad_packets;
    size_t local_quad_bytes;
    XY local_quad_center;
    HD_DETAIL_LINE detail_lines[HD_DETAIL_LINE_CAPACITY];
    HD_MESH detail_line_mesh;
    uint32 detail_line_count, detail_line_bucket;
    const uint8 *detail_line_packets;
    const void *detail_tint_packet;
    XY screen_effect_center;
    const uint8 *render_first;
    size_t render_bytes;
    XY render_center;
    HD_WORLD_POSE camera[2];
    NATIVE_POSE source_camera;
    GAME_CAMERA_PROJ projection;
    const uint32 *hud_first;
    const void *shake_bars;
    size_t shake_bar_bytes;
    float shake[2][2];
    const void *sky_packets;

    struct
    {
        const void *first;

        struct
        {
            uint32 radial[2];
            sint16 distance;
        } quads[HD_SKY_TUNNEL_ROWS * HD_SKY_TUNNEL_POINTS];

        uint32 count, ticks, focal, previous_focal, rewind;
        sint32 continuous;
    } sky_tunnel;

    struct
    {
        const void *first;
        size_t bytes;
        sint32 seen;
        uint16 part;
        VID_GEOMETRY *rings, *slices;
    } sky_mode_four;

    HD_SKY_DOME_FACE dome_faces[(HD_SKY_DOME_LEVELS + 2) * HD_SKY_DOME_SEGMENTS];
    uint32 dome_count;
    VID_GEOMETRY *dome_geometry;
    HD_SKY_PACKET sky_geometry[HD_SKY_PACKET_CAPACITY];
    uint32 sky_geometry_count, sky_dome_focal, sky_panorama;
    MATRIXF sky_dome_basis;
    struct
    {
        HD_MESH mesh;
        sint32 active, height, wide;
        uint32 color;
    } panorama;

    struct
    {
        SVECTOR rows[2][HD_SKY_HORIZON_ROWS][2];
        QUATF rotation[2];
        uint32 mode, focal, seen, previous, published;
        uint32 row_count, bands, gradients, colors[HD_SKY_HORIZON_ROWS + 1];
        VID_GEOMETRY *geometry;
    } horizon;

    struct
    {
        HD_SKY_NOISE_FRAME frame[2];

        const void *commands[HD_SKY_NOISE_POINTS];

        uint32 bank, count;
        sint32 interpolate, continuous, anchor_seen;
        const void *anchor;
        VID_GEOMETRY *geometry;
    } sky_noise;

    struct
    {
        sint32 origin[3], rewind[3];
        uint32 focal;
        sint32 continuous;
    } sky_slices;

    size_t sky_bytes;
    const void *feedback_packets;
    size_t feedback_bytes;
    const void *screen_feedback_packets;
    size_t screen_feedback_bytes;
    sint32 screen_feedback_active;

    struct
    {
        const void *first;
        size_t bytes;
    } screen_packets[2];

    uint32 screen_packet_count;
    uint32 mode, view_actor, shot_phase;
    sint32 capture_enabled;
    sint32 view_valid, view_seen, view_continuous, step_open;
} hd_mission;

typedef struct
{
    uint32 first, count, window;
    sint32 clip[4];
    uint8 blend, textured, mask, feedback;
    uint8 copy_page;
    uint8 tunnel;
    uint8 sky_source;
    sint8 anchor;
    uint8 wide_clip;
} HD_UI_BATCH;

typedef struct
{
    GpuDrawPrimitive draw;
    uint16 sky_part;
    uint8 copy_page;
    uint8 tunnel;
    sint8 anchor;
    uint8 hud_motion, wide_clip;
    float hud_to[4][2], hud_delta[4][2], hud_tape_y;
} HD_UI_PRIMITIVE;

enum
{
    HD_TUNNEL_SIDES = MISSION_EFFECT_RING_VERTEX_COUNT,
    HD_TUNNEL_STEP = 390,
    HD_TUNNEL_TEXELS_PER_STEP = 4,
    HD_TUNNEL_PERIOD = 64,
    HD_TUNNEL_TEXTURE_STEPS = HD_TUNNEL_PERIOD / HD_TUNNEL_TEXELS_PER_STEP,
    HD_TUNNEL_WALL_VERTICES = (MISSION_EFFECT_RING_HISTORY - 1) * HD_TUNNEL_SIDES * 6,
    HD_TUNNEL_VERTICES = HD_TUNNEL_WALL_VERTICES + MISSION_EFFECT_SPRITE_COUNT * 6,
    HD_TUNNEL_POSE_ROWS = MISSION_EFFECT_RING_HISTORY + MISSION_EFFECT_SPRITE_COUNT
};

typedef struct
{
    VECTORF center, right, down;
} HD_TUNNEL_ROW;

static struct
{
    HD_TUNNEL_ROW from[MISSION_EFFECT_RING_HISTORY], to[MISSION_EFFECT_RING_HISTORY];
    struct { VECTORF center; sint32 phase; } particles[2][MISSION_EFFECT_SPRITE_COUNT];
    const void *sprite_packets;
    size_t sprite_bytes;
    const uint32 *ordering;
    const void *packets;
    size_t bytes;
    uint16 palette[16];
    uint8 fog[3];
    uint32 tick, texture_step, mode;
    float scroll_from, scroll_to;
    float visible[2][2];
    sint32 pending, observing, continuous, reseeded;
    VID_SHADER *shader;
    VID_GEOMETRY *geometry;
} hd_menu_tunnel;

static float hd_ui_phase = 1.0f;

typedef struct
{
    XY original[4];
    float screen[4][2];
    uint8 count;
} HD_HUD_POINTS_RECORD;

static struct
{
    HD_HUD_POINTS_RECORD points[2][HD_HUD_POINTS];
    struct
    {
        const void *first;
        size_t stride;
        uint32 count, key;
    } bindings[MISSION_ACTOR_COUNT * 4 + 96 + 96];
    uint32 bank, used;
    struct
    {
        const void *first;
        size_t bytes;
        sint8 edge;
    } anchors[8];
    uint32 anchor_count;
} hd_hud;

sint32 hd_hud_active(void)
{
    return hd_mission.step_open && hd_mission.view_seen;
}

void hd_hud_anchor_packets(const void *packet, size_t bytes, sint32 edge)
{
    if (!hd_hud_active() || !packet || !bytes)
        return;
    XASSERT(hd_hud.anchor_count < sizeof(hd_hud.anchors) / sizeof(*hd_hud.anchors));
    if (hd_hud.anchor_count == sizeof(hd_hud.anchors) / sizeof(*hd_hud.anchors))
        return;
    hd_hud.anchors[hd_hud.anchor_count].first = packet;
    hd_hud.anchors[hd_hud.anchor_count].bytes = bytes;
    hd_hud.anchors[hd_hud.anchor_count++].edge = (sint8)edge;
}

void hd_hud_points(uint32 key, uint32 count, const XY *original, const float (*screen)[2])
{
    XASSERT(key < HD_HUD_POINTS && count > 0 && count <= 4);
    if (key >= HD_HUD_POINTS || count == 0 || count > 4)
        return;
    HD_HUD_POINTS_RECORD *record = &hd_hud.points[hd_hud.bank][key];
    memcpy(record->original, original, count * sizeof(*original));
    memcpy(record->screen, screen, count * sizeof(*screen));
    record->count = (uint8)count;
}

void hd_hud_bind(const void *packet, size_t stride, uint32 count, uint32 key)
{
    if (!packet || !stride || !count || key >= HD_HUD_POINTS || !hd_hud.points[hd_hud.bank][key].count)
        return;
    XASSERT(hd_hud.used < sizeof(hd_hud.bindings) / sizeof(*hd_hud.bindings));
    if (hd_hud.used == sizeof(hd_hud.bindings) / sizeof(*hd_hud.bindings))
        return;
    hd_hud.bindings[hd_hud.used].first = packet;
    hd_hud.bindings[hd_hud.used].stride = stride;
    hd_hud.bindings[hd_hud.used].count = count;
    hd_hud.bindings[hd_hud.used++].key = key;
}

static void hd_hud_observe(HD_UI_PRIMITIVE *captured, const void *packet, uint32 half)
{
    for (uint32 i = 0; i < hd_hud.used; ++i)
    {
        const size_t stride = hd_hud.bindings[i].stride;
        const uintptr_t offset = (uintptr_t)packet - (uintptr_t)hd_hud.bindings[i].first;
        if (offset >= stride * hd_hud.bindings[i].count || offset % stride != 0)
            continue;
        uint32 key = hd_hud.bindings[i].key;
        if (key >= HD_HUD_COMPASS && key < HD_HUD_ATTITUDE)
            captured->wide_clip = 1;
        const HD_HUD_POINTS_RECORD *now = &hd_hud.points[hd_hud.bank][key];
        const HD_HUD_POINTS_RECORD *before = &hd_hud.points[hd_hud.bank ^ 1u][key];
        if (before->count != now->count)
            before = now;
        for (uint32 j = 0; j < captured->draw.count; ++j)
        {
            const uint32 corner = now->count == 1 ? 0u : j + half;
            if (corner >= now->count)
                return;
            captured->hud_to[j][0] = now->screen[corner][0] - now->original[corner].x;
            captured->hud_to[j][1] = now->screen[corner][1] - now->original[corner].y;
            for (uint32 axis = 0; axis < 2; ++axis)
                captured->hud_delta[j][axis] = before->screen[corner][axis] - now->screen[corner][axis];
        }
        if (key == HD_HUD_ALTITUDE_TAPE)
            captured->hud_tape_y = now->screen[0][1];
        captured->hud_motion = 1;
        return;
    }
}

typedef struct
{
    HD_UI_PRIMITIVE *primitive;
    HD_UI_BATCH *batch;
    VID_GEOMETRY *geometry;
    VID_TEXTURE *tunnel_positions;
    VID_TEXTURE *tunnel_palette;
    VID_MATERIAL *tunnel_material;
    uint32 tunnel_count;
    float tunnel_scroll[2], tunnel_visible[2][2];
    VID_TARGET *tunnel_background;
    sint32 tunnel_has_background;
    uint32 tunnel_first;
    uint8 tunnel_fog[3];
    sint32 tunnel_submitted;
    PSX_RECT source;
    uint32 count, capacity, geometry_capacity, batches, batch_capacity;
    uint8 clear[3], copy_destination;
    sint32 capturing, valid, dirty, mask_check, mask_batches, hud, feedback, clears;
} HD_UI_FRAME;

static HD_UI_FRAME hd_ui_frames[2];
static HD_UI_FRAME hd_sky_frame;
static HD_UI_FRAME *hd_ui_frame = &hd_ui_frames[0];
static DISPENV hd_ui_display;
static sint32 hd_ui_display_valid;

enum
{
    HD_UI_TALL_PAGE = 2,
    HD_UI_PAGE_COUNT
};

enum
{
    HD_UI_TOP = 1,
    HD_UI_STRIP = 2,
    HD_UI_BOTTOM = 4,
    HD_UI_TAIL = 8
};

static const PSX_RECT hd_ui_page_rects[HD_UI_PAGE_COUNT] = {{0, 0, 320, 240}, {0, 256, 320, 240}, {0, 0, 320, 480}};

static struct
{
    VID_TARGET *image;
    sint32 w, h, valid;
} hd_ui_pages[HD_UI_PAGE_COUNT];

static const uint8 hd_ui_page_bands[HD_UI_PAGE_COUNT] = {HD_UI_TOP, HD_UI_BOTTOM | HD_UI_TAIL, HD_UI_TOP | HD_UI_STRIP | HD_UI_BOTTOM};
/* each bit records that the tall image owns its overlap with a short page */
static uint32 hd_ui_tall_owns;
static uint32 hd_ui_black_bands;
static VID_TARGET *hd_ui_strip_image;
static VID_GEOMETRY *hd_ui_strip_geometry;
static sint32 hd_ui_strip_valid;
static VID_TARGET *hd_ui_page_scratch;
static VID_TARGET *hd_ui_copy_scratch, *hd_ui_copy_target;

enum
{
    HD_UI_COPY_OUT = 0x80
};

enum
{
    HD_FEEDBACK_SLOTS = 2,
    HD_FEEDBACK_BLEND_MODES = 4
};

static struct
{
    VID_TARGET *image[HD_FEEDBACK_SLOTS];
    VID_MATERIAL *material[HD_FEEDBACK_SLOTS][HD_FEEDBACK_BLEND_MODES];
    VID_MATERIAL *resolve;
    VID_SHADER *resolve_shader;
    VID_GEOMETRY *quad;
    uint32 latest, source;
} hd_feedback = {.latest = HD_FEEDBACK_SLOTS, .source = HD_FEEDBACK_SLOTS};

static void hd_feedback_capture(void);

static struct
{
    GpuRenderList *list;
    PSX_RECT region;
    sint32 pending;
} hd_software_pages[2];

static const PSX_RECT hd_software_screen = {0, 0, 320, GPU_VRAM_HEIGHT};
static GpuRenderList *hd_software_scratch;
static sint32 hd_software_selected, hd_software_tracking, hd_software_recording;
static sint32 hd_software_clear_expected;

static sint32 hd_software_overlaps(const PSX_RECT *a, const PSX_RECT *b)
{
    return a && a->w > 0 && a->h > 0 && a->x < b->x + b->w && a->x + a->w > b->x && a->y < b->y + b->h && a->y + a->h > b->y;
}

static sint32 hd_software_inside_screen(const PSX_RECT *area)
{
    return area->x >= 0 && area->y >= 0 && area->x + area->w <= hd_software_screen.w && area->y + area->h <= hd_software_screen.h;
}

static sint32 hd_software_wrapped(const PSX_RECT *area)
{
    return area && (area->x < 0 || area->y < 0 || area->x + area->w > GPU_VRAM_WIDTH || area->y + area->h > GPU_VRAM_HEIGHT);
}

static void hd_software_barrier(const PSX_RECT *read, const PSX_RECT *write)
{
    /* writes to the source atlas can change any retained texture */
    sint32 all = (!read && !write) || hd_software_wrapped(read) || (write && !hd_software_inside_screen(write));
    for (uint32 i = 0; i < 2; ++i)
    {
        const PSX_RECT *region = &hd_software_pages[i].region;
        if (hd_software_pages[i].pending && (all || hd_software_overlaps(read, region) || hd_software_overlaps(write, region)))
        {
            if (!gpu_render_list_replay(hd_software_pages[i].list))
                abort();
            hd_software_pages[i].pending = 0;
        }
    }
}

void hd_software_select(sint32 hd)
{
    hd_software_selected = hd;
}

void hd_software_expect_clear(void)
{
    hd_software_clear_expected = 1;
}

static sint32 hd_software_is_page(const DRAWENV *environment, uint32 bank)
{
    const PSX_RECT *clip = &environment->clip;
    return bank < 2 && clip->x == 0 && clip->y == (sint32)bank * 256 && clip->w == 320 && clip->h == 240;
}

void hd_software_prepare(const DRAWENV *environment, uint32 bank)
{
    if (!environment->isbg || !hd_software_is_page(environment, bank) || !hd_software_pages[bank].pending || !gpu_get_raster())
        return;
    GpuRasterState raster;
    gpu_export_raster(&raster);
    /* a clear with mask checking disabled supersedes the entire retained page */
    if (!(raster.draw_flags & 0x1000u))
        hd_software_pages[bank].pending = 0;
}

void hd_software_begin(const DRAWENV *environment, uint32 bank)
{
    if (!hd_software_selected || !hd_mission.renderer || (!environment->isbg && !hd_software_clear_expected) || !hd_software_is_page(environment, bank) || (environment->isbg && hd_software_pages[bank].pending))
        return;
    if (!hd_software_scratch)
        hd_software_scratch = gpu_render_list_create();
    if (!hd_software_tracking && hd_software_scratch)
    {
        gpu_set_vram_barrier(hd_software_barrier);
        hd_software_tracking = 1;
    }
    hd_software_recording = gpu_render_list_suspend_bounded(hd_software_scratch, &environment->clip, &hd_software_screen, !environment->isbg);
    hd_software_pages[bank].region = environment->clip;
}

void hd_software_end(uint32 bank)
{
    if (!hd_software_recording)
        return;
    if (gpu_render_list_end(hd_software_scratch))
    {
        /* the complete clear lets the new list supersede the retained page */
        GpuRenderList *previous = hd_software_pages[bank].list;
        hd_software_pages[bank].list = hd_software_scratch;
        hd_software_pages[bank].pending = 1;
        hd_software_scratch = previous;
    }
    hd_software_recording = 0;
}

static void hd_software_release(void)
{
    if (hd_software_tracking)
        gpu_set_vram_barrier(NULL);
    for (uint32 i = 0; i < 2; ++i)
        gpu_render_list_free(hd_software_pages[i].list);
    gpu_render_list_free(hd_software_scratch);
    hd_software_scratch = NULL;
    hd_software_clear_expected = 0;
    memset(hd_software_pages, 0, sizeof(hd_software_pages));
    hd_software_tracking = hd_software_recording = 0;
}

static void hd_feedback_release(void)
{
    for (uint32 i = 0; i < HD_FEEDBACK_SLOTS; ++i)
    {
        for (uint32 blend = 0; blend < HD_FEEDBACK_BLEND_MODES; ++blend)
            vid_mat_free(hd_feedback.material[i][blend]);
        vid_target_free(hd_feedback.image[i]);
    }
    vid_mat_free(hd_feedback.resolve);
    vid_shader_free(hd_feedback.resolve_shader);
    vid_mesh_free(hd_feedback.quad);
    memset(&hd_feedback, 0, sizeof(hd_feedback));
    hd_feedback.latest = hd_feedback.source = HD_FEEDBACK_SLOTS;
}

static void hd_ui_free_frame(HD_UI_FRAME *frame)
{
    if (frame->capturing)
        gpu_set_draw_observer(NULL, NULL);
    vid_mesh_free(frame->geometry);
    vid_tex_free(frame->tunnel_positions);
    vid_target_free(frame->tunnel_background);
    vid_mat_free(frame->tunnel_material);
    vid_tex_free(frame->tunnel_palette);
    free(frame->primitive);
    free(frame->batch);
    memset(frame, 0, sizeof(*frame));
}

static void hd_ui_release(void)
{
    hd_ui_display_valid = 0;
    if (hd_menu_tunnel.observing)
        gpu_set_linked_tag_observer(NULL, NULL);
    for (uint32 i = 0; i < 2; ++i)
        hd_ui_free_frame(&hd_ui_frames[i]);
    hd_ui_free_frame(&hd_sky_frame);
    vid_mesh_free(hd_mission.panorama.mesh.geometry);
    hd_mission.panorama.mesh = (HD_MESH){0};
    vid_mesh_free(hd_mission.horizon.geometry);
    hd_mission.horizon.geometry = NULL;
    vid_mesh_free(hd_mission.sky_noise.geometry);
    hd_mission.sky_noise.geometry = NULL;
    vid_mesh_free(hd_mission.sky_mode_four.rings);
    vid_mesh_free(hd_mission.sky_mode_four.slices);
    hd_mission.sky_mode_four.rings = hd_mission.sky_mode_four.slices = NULL;
    vid_mesh_free(hd_mission.dome_geometry);
    hd_mission.dome_geometry = NULL;
    vid_shader_free(hd_menu_tunnel.shader);
    vid_mesh_free(hd_menu_tunnel.geometry);
    memset(&hd_menu_tunnel, 0, sizeof(hd_menu_tunnel));
    for (uint32 i = 0; i < HD_UI_PAGE_COUNT; ++i)
    {
        vid_target_free(hd_ui_pages[i].image);
        hd_ui_pages[i].image = NULL;
        hd_ui_pages[i].valid = 0;
    }
    vid_target_free(hd_ui_page_scratch);
    hd_ui_page_scratch = NULL;
    vid_target_free(hd_ui_copy_scratch);
    hd_ui_copy_scratch = hd_ui_copy_target = NULL;
    hd_ui_tall_owns = 0;
    hd_ui_black_bands = 0;
    vid_target_free(hd_ui_strip_image);
    vid_mesh_free(hd_ui_strip_geometry);
    hd_ui_strip_image = NULL;
    hd_ui_strip_geometry = NULL;
    hd_ui_strip_valid = 0;
}

static HD_MESH *hd_aircraft_model(const SCENE_MESH_MODEL_HEADER *model, const RESOURCE_ASSET_SOURCE *vertices, const RESOURCE_ASSET_SOURCE *source, uint32 color)
{
    const uint32 revision = scene_texture_region_revision();
    for (HD_MESH *cached = hd_mission.aircraft_models; cached; cached = cached->aircraft_next)
        if (cached->aircraft_model == model && cached->aircraft_vertices == vertices->data && cached->aircraft_color == color && cached->texture_revision == revision)
            return cached;
    HD_MESH *mesh = hd_create_model(model, vertices, source, color);
    if (mesh)
    {
        mesh->aircraft_model = model;
        mesh->aircraft_vertices = vertices->data;
        mesh->aircraft_color = color;
        mesh->aircraft_next = hd_mission.aircraft_models;
        hd_mission.aircraft_models = mesh;
    }
    return mesh;
}

static void hd_release_object_mesh(HD_MESH *mesh)
{
    if (mesh && !mesh->aircraft_model)
        hd_free_mesh(mesh);
}

static void hd_release_aircraft(HD_AIRCRAFT *aircraft)
{
    *aircraft = (HD_AIRCRAFT){0};
}

void hd_mission_reset(void)
{
    if (hd_mission.depth_palette.ordering || hd_mission.sky_noise.anchor || hd_mission.sky_mode_four.first)
        gpu_set_linked_tag_observer(NULL, NULL);
    free(hd_mission.depth_palette.faces);
    memset(&hd_mission.depth_palette, 0, sizeof(hd_mission.depth_palette));
    hd_mission.terrain_fog.ready = 0;
    hd_mission.shadow_ready = 0;
    if (hd_mission.renderer)
    {
        hd_flares_reset(hd_mission.renderer->flares);
        hd_free_static_mips(hd_mission.renderer);
        hd_mission.renderer->unfogged_palette = NULL;
        hd_mission.renderer->depth_palette_ready = 0;
        hd_mission.renderer->depth_mask = 0;
        hd_mission.renderer->morph_count = 0;
    }
    if (!hd_mission.renderer)
        return;
    for (uint32 i = 0; i < HD_MISSION_OBJECT_CAPACITY; ++i)
        hd_release_object_mesh(hd_mission.objects[i].mesh);
    for (uint32 i = 0; i < MISSION_ACTOR_COUNT; ++i)
        hd_release_aircraft(&hd_mission.aircraft[i]);
    while (hd_mission.aircraft_models)
    {
        HD_MESH *mesh = hd_mission.aircraft_models;
        hd_mission.aircraft_models = mesh->aircraft_next;
        hd_free_mesh(mesh);
    }
    for (uint32 i = 0; i < HD_TERRAIN_MODELS; ++i)
        hd_free_mesh(hd_mission.terrain_models[i]);
    memset(hd_mission.objects, 0, sizeof(hd_mission.objects));
    memset(hd_mission.terrain_models, 0, sizeof(hd_mission.terrain_models));
    memset(hd_mission.terrain_loaded, 0, sizeof(hd_mission.terrain_loaded));
    hd_mission.terrain_count = 0;
    hd_mission.object_count = hd_mission.sprite_count = 0;
    hd_mission.mesh_effect_count = hd_mission.mesh_billboard_count = 0;
    hd_mission.mesh_effect_bytes = 0;
    hd_mission.mesh_effect_step = 0;
    memset(hd_mission.mesh_effects, 0, sizeof(hd_mission.mesh_effects));
    hd_mission.aircraft_count = 0;
    hd_mission.far_terrain_seen = 0;
    hd_mission.particle_count = 0;
    hd_mission.particle_bytes = 0;
    memset(hd_mission.particles, 0, sizeof(hd_mission.particles));
    hd_mission_clear_trails();
    hd_mission.trail_count = 0;
    hd_mission.trail_bytes = 0;
    hd_mission.engine_count = 0;
    hd_mission.heat_count = 0;
    memset(hd_mission.heat, 0, sizeof(hd_mission.heat));
    memset(hd_mission.engines, 0, sizeof(hd_mission.engines));
    hd_mission.halo = (HD_HALO){0};
    hd_mission.drift_count = hd_mission.drift_primitives = 0;
    hd_mission.drift_bytes = 0;
    memset(hd_mission.drift, 0, sizeof(hd_mission.drift));
    hd_mission.radial_count = hd_mission.radial_sectors = 0;
    hd_mission.render_bytes = 0;
    hd_mission.render_mesh_count = 0;
    hd_mission.segment_count = 0;
    hd_mission.cockpit_effect.bytes = hd_mission.scene_halo.bytes = 0;
    hd_mission.cockpit_effect.count = 0;
    hd_mission.cockpit_effect.pose_mask = hd_mission.cockpit_effect.previous_mask = 0;
    hd_mission.scene_halo.color = 0;
    hd_mission.flare.flags = 0;
    hd_mission.flare_bytes = 0;
    hd_mission.local_quad_count = hd_mission.local_source_count = 0;
    hd_mission.local_quad_bytes = 0;
    memset(hd_mission.local_quads, 0, sizeof(hd_mission.local_quads));
    hd_mission.detail_line_count = 0;
    memset(hd_mission.detail_lines, 0, sizeof(hd_mission.detail_lines));
    memset(hd_mission.radial, 0, sizeof(hd_mission.radial));
    memset(hd_mission.render_mesh, 0, sizeof(hd_mission.render_mesh));
    memset(hd_mission.segments, 0, sizeof(hd_mission.segments));
    hd_mission.hud_first = NULL;
    hd_mission.shake_bar_bytes = 0;
    hd_mission.sky_packets = NULL;
    hd_mission.sky_tunnel.count = 0;
    hd_mission.sky_tunnel.continuous = 0;
    hd_mission.sky_geometry_count = 0;
    hd_mission.sky_panorama = 0;
    hd_mission.panorama.active = 0;
    hd_mission.horizon.seen = hd_mission.horizon.previous = hd_mission.horizon.published = 0;
    hd_mission.sky_noise.count = 0;
    hd_mission.sky_noise.anchor = NULL;
    hd_mission.sky_mode_four.first = NULL;
    hd_mission.sky_mode_four.bytes = 0;
    hd_mission.sky_mode_four.seen = 0;
    hd_mission.sky_noise.interpolate = hd_mission.sky_noise.continuous = 0;
    hd_mission.sky_slices.continuous = 0;
    hd_mission.sky_bytes = 0;
    hd_mission.feedback_packets = NULL;
    hd_mission.feedback_bytes = 0;
    hd_mission.screen_feedback_packets = NULL;
    hd_mission.screen_feedback_bytes = 0;
    hd_mission.screen_feedback_active = 0;
    hd_mission.screen_packet_count = 0;
    hd_feedback.latest = hd_feedback.source = HD_FEEDBACK_SLOTS;
    hd_sky_frame.valid = 0;
    hd_mission.step_open = hd_mission.view_valid = hd_mission.view_seen = hd_mission.view_continuous = 0;
}

void hd_mission_reseed(void)
{
    if (!hd_mission.renderer)
        return;
    hd_flares_reset(hd_mission.renderer->flares);
    hd_mission.cockpit_effect.previous_mask = 0;
    memset(hd_mission.cockpit_effect.rewind, 0, sizeof(hd_mission.cockpit_effect.rewind));
    hd_mission.shadow_ready = 0;
    hd_menu_tunnel.continuous = 0;
    hd_menu_tunnel.reseeded = 1;
    hd_ui_frames[0].dirty = hd_ui_frames[1].dirty = hd_sky_frame.dirty = 1;
    memset(hd_hud.points, 0, sizeof(hd_hud.points));
    hd_hud.used = 0;
    hd_hud.anchor_count = 0;
    hd_mission.view_continuous = 0;
    for (uint32 slot = 0; slot < MISSION_ACTOR_COUNT; ++slot)
    {
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 i = 0; i < HD_HEAT_SEGMENTS; ++i)
            {
                HD_HEAT_SEGMENT *segment = &hd_mission.heat[slot][emitter][i];
                segment->position[0] = segment->position[1];
                segment->pattern_row[0] = segment->pattern_row[1];
                segment->continuous = 0;
            }
        }
    }
    memset(hd_mission.shake, 0, sizeof(hd_mission.shake));
    hd_mission.sky_tunnel.continuous = 0;
    hd_mission.sky_tunnel.rewind = 0;
    hd_mission.sky_tunnel.previous_focal = hd_mission.sky_tunnel.focal;
    hd_mission.sky_slices.continuous = 0;
    memset(hd_mission.sky_slices.rewind, 0, sizeof(hd_mission.sky_slices.rewind));
    hd_mission.horizon.previous = hd_mission.horizon.published = 0;
    hd_mission.sky_noise.interpolate = hd_mission.sky_noise.continuous = 0;
    hd_mission.camera[0] = hd_mission.camera[1];
    ++hd_mission.mesh_effect_step;
    for (uint32 i = 0; i < hd_mission.mesh_effect_count; ++i)
    {
        HD_MESH_EFFECT_QUAD *quad = hd_mission.mesh_effect_order[i];
        if (quad->form == HD_MESH_EFFECT_RING)
            memcpy(quad->source.corners[0], quad->source.corners[1], sizeof(quad->source.corners[0]));
        quad->seen = 0;
    }
    for (uint32 i = 0; i < HD_LOCAL_QUAD_CAPACITY; ++i)
    {
        HD_LOCAL_QUAD *quad = &hd_mission.local_quads[i];
        memcpy(quad->corners[0], quad->corners[1], sizeof(quad->corners[0]));
        quad->size[0] = quad->size[1];
        quad->continuous = 0;
    }
    for (uint32 i = 0; i < HD_DETAIL_LINE_CAPACITY; ++i)
    {
        HD_DETAIL_LINE *line = &hd_mission.detail_lines[i];
        memcpy(line->endpoints[0], line->endpoints[1], sizeof(line->endpoints[0]));
        line->continuous = 0;
    }
    HD_HALO *halo = &hd_mission.halo;
    memcpy(halo->points[0], halo->points[1], sizeof(halo->points[0]));
    halo->continuous = 0;
    for (uint32 i = 0; i < hd_mission.drift_count; ++i)
    {
        HD_DRIFT *drift = &hd_mission.drift[hd_mission.drift_order[i]];
        memcpy(drift->position[0], drift->position[1], sizeof(drift->position[0]));
        drift->transform[0] = drift->transform[1];
        memcpy(drift->corners[0], drift->corners[1], sizeof(drift->corners[0]));
        drift->continuous = 0;
    }
    for (uint32 i = 0; i < hd_mission.radial_count; ++i)
    {
        HD_RADIAL *radial = &hd_mission.radial[hd_mission.radial_order[i]];
        memcpy(radial->position[0], radial->position[1], sizeof(radial->position[0]));
        memcpy(radial->radius[0], radial->radius[1], sizeof(radial->radius[0]));
        radial->continuous = 0;
    }
    for (uint32 i = 0; i < EFFECT_RENDER_CAPACITY; ++i)
    {
        HD_RENDER_MESH_POSE *pose = &hd_mission.render_mesh[i];
        if (pose->seen)
        {
            memcpy(pose->position[0], pose->position[1], sizeof(pose->position[0]));
            pose->rotation[0] = pose->rotation[1];
            pose->scale[0] = pose->scale[1];
        }
        pose->continuous = 0;
    }
    for (uint32 i = 0; i < EFFECT_SEGMENT_CAPACITY; ++i)
    {
        HD_SEGMENT *segment = &hd_mission.segments[i];
        if (segment->continuous)
            memcpy(segment->position[0], segment->position[1], sizeof(segment->position[0]));
        segment->continuous = 0;
    }
    for (uint32 i = 0; i < hd_mission.segment_count; ++i)
    {
        HD_SEGMENT_DRAW *draw = hd_mission.segment_draws[i];
        memcpy(draw->offset[0], draw->offset[1], sizeof(draw->offset[0]));
    }
    for (uint32 i = 0; i < PARTICLE_CAPACITY; ++i)
    {
        HD_MISSION_PARTICLE *particle = &hd_mission.particles[i];
        memcpy(particle->position[0], particle->position[1], sizeof(particle->position[0]));
        particle->continuous = 0;
    }
    for (uint32 family = 0; family < HD_TRAIL_FAMILIES; ++family)
        for (uint32 group = 0; group < HD_TRAIL_GROUPS; ++group)
            for (uint32 i = 0; i < HD_TRAIL_SECTIONS; ++i)
            {
                HD_TRAIL_SECTION *section = &hd_mission.trail_sections[family][group][i];
                if (section->published)
                    memcpy(section->position[0], section->position[1], sizeof(section->position[0]));
            }
    for (uint32 i = 0; i < HD_MISSION_OBJECT_CAPACITY; ++i)
    {
        HD_MISSION_OBJECT *object = &hd_mission.objects[i];
        object->pose[0] = object->pose[1];
        object->morph[0] = object->morph[1];
        object->continuous = 0;
    }
    for (uint32 i = 0; i < MISSION_ACTOR_COUNT; ++i)
    {
        HD_AIRCRAFT *aircraft = &hd_mission.aircraft[i];
        aircraft->pose[0] = aircraft->pose[1];
        aircraft->relative_pose[0] = aircraft->relative_pose[1];
        memcpy(aircraft->controls[0], aircraft->controls[1], sizeof(aircraft->controls[0]));
        aircraft->continuous = 0;
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
            {
                HD_ENGINE_FACE *engine = &hd_mission.engines[i][emitter][j];
                memcpy(engine->corners[0], engine->corners[1], sizeof(engine->corners[0]));
                engine->continuous = 0;
            }
        }
    }
}

void hd_mission_stop(void)
{
    hd_software_release();
    hd_mission_reset();
    hd_feedback_release();
    hd_ui_release();
    hd_free(hd_mission.renderer);
    hd_mission.renderer = NULL;
    vid_target_free(hd_mission.target);
    hd_mission.target = NULL;
    vid_mesh_free(hd_mission.far_terrain.geometry);
    free(hd_mission.far_terrain.mips);
    hd_mission.far_terrain = (HD_MESH){0};
    vid_mesh_free(hd_mission.particle_mesh.geometry);
    hd_mission.particle_mesh = (HD_MESH){0};
    vid_mesh_free(hd_mission.effect_mesh.geometry);
    hd_mission.effect_mesh = (HD_MESH){0};
    for (uint32 pass = 0; pass < 2; ++pass)
    {
        vid_mesh_free(hd_mission.flare_mesh[pass].geometry);
        hd_mission.flare_mesh[pass] = (HD_MESH){0};
    }
    vid_mesh_free(hd_mission.detail_line_mesh.geometry);
    hd_mission.detail_line_mesh = (HD_MESH){0};
    hd_mission.effect_capacity = 0;
    hd_mission.capture_enabled = 0;
    hd_mission.terrain_fog.available = 0;
}

sint32 hd_mission_start(void)
{
    if (!hd_mission.renderer)
        hd_mission.renderer = hd_create();
    if (!hd_mission.target)
        hd_mission.target = vid_target_create_masked();
    hd_mission.capture_enabled = hd_mission.renderer && hd_mission.target;
    return hd_mission.capture_enabled;
}

sint32 hd_ui_start(void)
{
    if (!hd_mission.renderer)
        hd_mission.renderer = hd_create();
    if (!hd_mission.renderer)
        return 0;
    HD_RENDERER *renderer = hd_mission.renderer;
    if (renderer->ui_shader)
        return 1;
    renderer->ui_shader = vid_shader_create(hd_ui_vertex, hd_mesh_fragment);
    if (!renderer->ui_shader)
        return 0;
    static const uint32 depth_compare[4] = {VID_DEPTH_LEQUAL, VID_DEPTH_ALWAYS, VID_DEPTH_LEQUAL, VID_DEPTH_LESS};
    for (uint32 mask = 0; mask < 4; ++mask)
        for (uint32 blend = 0; blend < 4; ++blend)
        {
            VID_MATERIAL *handle = vid_mat_create();
            if (!handle)
            {
                hd_ui_free_materials(renderer);
                return 0;
            }
            renderer->ui_material[mask][blend] = handle;
            VID_MATERIAL_DATA *material = vid_mat_data(handle);
            material->texture = renderer->vram;
            material->shader = renderer->ui_shader;
            material->blend = vid_mat_read(renderer->material[blend])->blend;
            material->depth_test = material->depth_write = mask != 0;
            material->depth_compare = depth_compare[mask];
            vid_mat_commit(handle);
            handle = vid_mat_create();
            if (!handle)
            {
                hd_ui_free_materials(renderer);
                return 0;
            }
            renderer->ui_mask[mask][blend] = handle;
            material = vid_mat_data(handle);
            material->texture = renderer->vram;
            material->shader = renderer->ui_shader;
            material->blend = vid_mat_read(renderer->material[blend])->blend;
            material->mask = (mask & 2u ? VID_MASK_TEST_CLEAR : 0) | (mask & 1u ? VID_MASK_WRITE_SET : VID_MASK_WRITE_CLEAR);
            vid_mat_commit(handle);
        }
    return 1;
}

static void hd_ui_record_primitive(HD_UI_FRAME *frame, const void *packet, const GpuDrawPrimitive *primitive, sint32 feedback, uint16 sky_part)
{
    if (!frame->valid)
        return;
    const PSX_RECT *area = &frame->source;
    if (primitive->clip[0] >= area->x + area->w || primitive->clip[1] >= area->y + area->h || primitive->clip[2] <= area->x || primitive->clip[3] <= area->y)
        return;
    if (frame->count == frame->capacity)
    {
        uint64 capacity = (uint64)frame->capacity * 2 + 64;
        if (capacity > UINT32_MAX / sizeof(HD_UI_PRIMITIVE))
        {
            frame->valid = 0;
            return;
        }
        HD_UI_PRIMITIVE *draws = realloc(frame->primitive, (size_t)capacity * sizeof(*draws));
        if (!draws)
        {
            frame->valid = 0;
            return;
        }
        frame->primitive = draws;
        frame->capacity = (uint32)capacity;
    }
    HD_UI_PRIMITIVE *captured = &frame->primitive[frame->count++];
    captured->draw = *primitive;
    if (frame->hud)
    {
        const uint32 axes = hud_hd_radar_mirror(packet, (uint32)(frame - hd_ui_frames));
        for (uint32 j = 0; j < captured->draw.count; ++j)
        {
            captured->draw.vertex[j].u += axes & 1u;
            captured->draw.vertex[j].v += axes >> 1u;
        }
    }
    captured->sky_part = sky_part;
    captured->copy_page = 0;
    captured->tunnel = 0;
    if (feedback && (primitive->flags & GPU_DRAW_TEXTURE))
    {
        captured->draw.flags |= HD_DRAW_FEEDBACK;
        frame->feedback = 1;
    }
    captured->hud_motion = 0;
    captured->wide_clip = 0;
    captured->hud_tape_y = -1.0f;
    if (frame->hud && packet)
    {
        uint32 half;
        gpu_draw_observer_source(&half);
        hd_hud_observe(captured, packet, half);
    }
    captured->anchor = frame->hud ? (sint8)hud_hd_anchor(packet, (uint32)(frame - hd_ui_frames)) : 0;
    if (frame->hud && packet)
    {
        for (uint32 i = 0; i < hd_hud.anchor_count; ++i)
        {
            if ((uintptr_t)packet - (uintptr_t)hd_hud.anchors[i].first < hd_hud.anchors[i].bytes)
            {
                captured->anchor = hd_hud.anchors[i].edge;
                break;
            }
        }
    }
    frame->mask_check |= (primitive->mask & 2u) != 0;
}

static void hd_observe_effect_state(HD_EFFECT_SURFACE *surface, const GpuDrawPrimitive *primitive)
{
    for (uint32 i = 0; i < 4; ++i)
        surface->clip[i] = (sint16)primitive->clip[i];
    surface->blend = (primitive->page >> 5) & 3u;
    surface->mask = primitive->mask;
    /* mission draw producers start at the second ordering-table word */
    surface->palette_bucket = hd_mission.depth_palette.ordering && hd_mission.depth_palette.bucket > 0 ? (uint16)(hd_mission.depth_palette.bucket - 1) : HD_DEPTH_BUCKETS;
    surface->observed = 1;
}

static void hd_observe_effect(HD_EFFECT_SURFACE *surface, const void *packet, const GpuDrawPrimitive *primitive, sint32 line)
{
    if (surface->observed || !primitive)
        return;
    if (line)
        for (uint32 i = 0; i < 2; ++i)
            surface->color[i] = primitive->vertex[i].rgb;
    else
    {
        /* a tapered tip can collapse one projected half */
        const POLY_G4 *quad = packet;
        for (uint32 i = 0; i < 4; ++i)
        {
            RGBC color = quad->p[i].rgbc;
            surface->color[i] = ((uint32)color.r << 16) | ((uint32)color.g << 8) | color.b;
        }
    }
    hd_observe_effect_state(surface, primitive);
}

static void hd_observe_trail(const void *packet, const GpuDrawPrimitive *primitive)
{
    uint32 low = 0, high = hd_mission.trail_count;
    while (low < high)
    {
        uint32 middle = low + (high - low) / 2u;
        if ((uintptr_t)hd_mission.trail_draws[middle].packet < (uintptr_t)packet)
            low = middle + 1u;
        else
            high = middle;
    }
    if (low == hd_mission.trail_count || hd_mission.trail_draws[low].packet != packet)
        return;
    HD_TRAIL_DRAW *trail = &hd_mission.trail_draws[low];
    hd_observe_effect(&trail->surface, packet, primitive, trail->line);
}

static void hd_observe_drift(const void *packet, const GpuDrawPrimitive *primitive)
{
    uint32 first = 0, end = hd_mission.drift_count;
    while (first < end)
    {
        uint32 middle = first + (end - first) / 2u;
        const HD_DRIFT *drift = &hd_mission.drift[hd_mission.drift_order[middle]];
        if ((uintptr_t)drift->packet < (uintptr_t)packet)
            first = middle + 1u;
        else
            end = middle;
    }
    if (first < hd_mission.drift_count)
    {
        HD_DRIFT *drift = &hd_mission.drift[hd_mission.drift_order[first]];
        if (drift->packet == packet && !drift->surface.observed)
        {
            hd_observe_effect_state(&drift->surface, primitive);
            if (drift->form != HD_DRIFT_DOTS)
                drift->primitive = *primitive;
            if (drift->form == HD_DRIFT_BILLBOARD)
            {
                const POLY_FT4 *quad = packet;
                for (uint32 j = 0; j < 4; ++j)
                {
                    drift->primitive.vertex[j].rgb = primitive->vertex[0].rgb;
                    drift->primitive.vertex[j].u = quad->p[j].uv.u;
                    drift->primitive.vertex[j].v = quad->p[j].uv.v;
                }
            }
        }
    }
}

static void hd_ui_observe(void *context, const GpuDrawPrimitive *primitive)
{
    if (!primitive)
        return;
    uint32 half;
    const void *packet = gpu_draw_observer_source(&half);
    HD_UI_FRAME *frame = hd_ui_frame;
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.shake_bars < hd_mission.shake_bar_bytes)
        return;
    if (frame->tunnel_submitted && packet &&
        ((uintptr_t)packet - (uintptr_t)hd_menu_tunnel.packets < hd_menu_tunnel.bytes ||
         (uintptr_t)packet - (uintptr_t)hd_menu_tunnel.sprite_packets < hd_menu_tunnel.sprite_bytes))
        return;
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.mesh_effect_first < hd_mission.mesh_effect_bytes)
    {
        uint32 command = gpu_draw_observer_command_word();
        uint32 first = 0, end = hd_mission.mesh_effect_count;
        while (first < end)
        {
            uint32 middle = first + (end - first) / 2u;
            const HD_MESH_EFFECT_QUAD *quad = hd_mission.mesh_effect_order[middle];
            if ((uintptr_t)quad->packet < (uintptr_t)packet || (quad->packet == packet && quad->command_word < command))
                first = middle + 1;
            else
                end = middle;
        }
        if (first < hd_mission.mesh_effect_count && half < 2 && primitive->count == 3)
        {
            HD_MESH_EFFECT_QUAD *quad = hd_mission.mesh_effect_order[first];
            if (quad->packet == packet && quad->command_word == command)
            {
                if (!quad->halves)
                    quad->draw_order = hd_mission.mesh_effect_observed++;
                quad->draw[half] = *primitive;
                quad->halves |= 1u << half;
            }
        }
        return;
    }
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.local_quad_packets < hd_mission.local_quad_bytes)
    {
        if (packet == hd_mission.detail_tint_packet)
        {
            hd_ui_record_primitive(frame, packet, primitive, 0, 0);
            return;
        }
        if (primitive->count == 2 && hd_mission.detail_line_packets)
        {
            uintptr_t offset = (uintptr_t)packet - (uintptr_t)hd_mission.detail_line_packets;
            uint32 command = gpu_draw_observer_command_word() - 1u;
            if (offset < hd_mission.detail_line_count / HD_DETAIL_LINES_PER_GROUP * HD_DETAIL_LINE_GROUP_BYTES && offset % HD_DETAIL_LINE_GROUP_BYTES == 0 && command % HD_DETAIL_LINE_COMMAND_WORDS == 0 && command < HD_DETAIL_LINES_PER_GROUP * HD_DETAIL_LINE_COMMAND_WORDS)
            {
                uint32 slot = (uint32)(offset / HD_DETAIL_LINE_GROUP_BYTES) * HD_DETAIL_LINES_PER_GROUP + command / HD_DETAIL_LINE_COMMAND_WORDS;
                HD_DETAIL_LINE *line = &hd_mission.detail_lines[slot];
                line->draw = *primitive;
                line->observed = 1;
            }
            return;
        }
        uint32 first = 0, end = hd_mission.local_quad_count;
        while (first < end)
        {
            uint32 middle = first + (end - first) / 2u;
            if ((uintptr_t)hd_mission.local_quad_order[middle]->packet < (uintptr_t)packet)
                first = middle + 1u;
            else
                end = middle;
        }
        if (first < hd_mission.local_quad_count)
        {
            HD_LOCAL_QUAD *weather = hd_mission.local_quad_order[first];
            if (weather->packet == packet && half < 2 && primitive->count == 3)
            {
                weather->draw[half] = *primitive;
                weather->halves |= 1u << half;
            }
        }
        return;
    }
    if (frame->hud && packet)
    {
        if ((uintptr_t)packet - (uintptr_t)hd_mission.scene_halo.first < hd_mission.scene_halo.bytes)
            return;
        HD_SCREEN_EFFECT *effect = &hd_mission.cockpit_effect;
        if ((uintptr_t)packet - (uintptr_t)effect->first < effect->bytes)
        {
            if (effect->count < HD_SCREEN_EFFECT_TRIANGLES && primitive->count == 3 && half < 2)
            {
                const uint32 triangle = effect->count++;
                effect->primitive[triangle] = *primitive;
                memset(effect->rewind[triangle], 0, sizeof(effect->rewind[triangle]));
                for (uint32 i = 0; i < HD_COCKPIT_QUADS; ++i)
                    if ((effect->pose_mask & (1u << i)) && effect->pose[i].packet == packet)
                    {
                        for (uint32 j = 0; j < 3; ++j)
                            memcpy(effect->rewind[triangle][j], effect->pose[i].rewind[(half + j) ^ effect->pose[i].flip],
                                sizeof(effect->rewind[triangle][j]));
                        break;
                    }
            }
            return;
        }
    }
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.render_first < hd_mission.render_bytes)
    {
        for (uint32 i = 0; i < hd_mission.radial_count; ++i)
        {
            HD_RADIAL *radial = &hd_mission.radial[hd_mission.radial_order[i]];
            if (radial->packet != packet || radial->surface.observed)
                continue;
            if (radial->annulus)
                hd_observe_effect(&radial->surface, packet, primitive, 0);
            else
            {
                uint32 count = radial->sectors ? 3 : 1;
                for (uint32 j = 0; j < count; ++j)
                    radial->surface.color[j] = primitive->vertex[j].rgb;
                hd_observe_effect_state(&radial->surface, primitive);
            }
            return;
        }
        uint32 first = 0, end = hd_mission.render_mesh_count;
        while (first < end)
        {
            uint32 middle = first + (end - first) / 2u;
            if ((uintptr_t)hd_mission.render_mesh_draws[middle].packet < (uintptr_t)packet)
                first = middle + 1u;
            else
                end = middle;
        }
        if (first < hd_mission.render_mesh_count)
        {
            HD_RENDER_MESH_DRAW *draw = &hd_mission.render_mesh_draws[first];
            if (draw->packet == packet && !draw->surface.observed)
                hd_observe_effect_state(&draw->surface, primitive);
        }
        first = 0;
        end = hd_mission.segment_count;
        while (first < end)
        {
            uint32 middle = first + (end - first) / 2u;
            if ((uintptr_t)hd_mission.segment_draws[middle]->packet < (uintptr_t)packet)
                first = middle + 1u;
            else
                end = middle;
        }
        if (first < hd_mission.segment_count)
        {
            HD_SEGMENT_DRAW *draw = hd_mission.segment_draws[first];
            if (draw->packet == packet)
                hd_observe_effect(&draw->surface, packet, primitive, 0);
        }
        return;
    }
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.drift_first < hd_mission.drift_bytes)
    {
        hd_observe_drift(packet, primitive);
        return;
    }
    if (frame->hud && packet && hd_mission.drift_bytes && hd_mission.render_bytes && (uintptr_t)packet >= (uintptr_t)hd_mission.drift_first + hd_mission.drift_bytes && (uintptr_t)packet < (uintptr_t)hd_mission.render_first)
        return;
    HD_HALO *halo = &hd_mission.halo;
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)halo->first < halo->bytes)
    {
        for (uint32 i = 0; i < HD_HALO_SECTORS; ++i)
            if (halo->sectors[i].packet == packet)
            {
                HD_EFFECT_SURFACE *surface = &halo->sectors[i].surface;
                for (uint32 j = 0; j < 3; ++j)
                    surface->color[j] = primitive->vertex[j].rgb;
                hd_observe_effect_state(surface, primitive);
                break;
            }
        return;
    }
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.engine_first < hd_mission.engine_bytes)
    {
        for (uint32 i = 0; i < hd_mission.engine_count; ++i)
        {
            HD_ENGINE_DRAW *draw = &hd_mission.engine_draws[i];
            if (!draw->faces[0].packet || (uintptr_t)packet - (uintptr_t)draw->faces[0].packet >= HD_ENGINE_QUADS * sizeof(POLY_G4))
                continue;
            for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
                if (draw->faces[j].packet == packet)
                {
                    hd_observe_effect(&draw->faces[j].surface, packet, primitive, 0);
                    return;
                }
            return;
        }
        return;
    }
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.trail_packets < hd_mission.trail_bytes)
    {
        hd_observe_trail(packet, primitive);
        return;
    }
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.particle_packets < hd_mission.particle_bytes)
        return;
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.flare_packets < hd_mission.flare_bytes)
        return;
    uint16 sky_part = 0;
    if (frame->hud && packet && (uintptr_t)packet - (uintptr_t)hd_mission.sky_packets < hd_mission.sky_bytes)
    {
        if ((uintptr_t)packet - (uintptr_t)hd_mission.sky_mode_four.first < hd_mission.sky_mode_four.bytes)
            return;
        frame = &hd_sky_frame;
        uintptr_t offset = (uintptr_t)packet - (uintptr_t)hd_mission.sky_tunnel.first;
        uint32 count = hd_mission.sky_tunnel.count;
        if (primitive->count == 3 && half < 2 && offset < count * sizeof(POLY_GT4) && offset % sizeof(POLY_GT4) == 0)
            sky_part = (uint16)(1 + 2 * (offset / sizeof(POLY_GT4)) + half);
        else if (half < 2 && (primitive->count == 2 || primitive->count == 3))
        {
            uint32 first = 0, end = hd_mission.sky_geometry_count;
            while (first < end)
            {
                uint32 middle = (first + end) / 2;
                if ((uintptr_t)hd_mission.sky_geometry[middle].packet < (uintptr_t)packet)
                    first = middle + 1;
                else
                    end = middle;
            }
            if (first < hd_mission.sky_geometry_count && hd_mission.sky_geometry[first].packet == packet)
                sky_part = (uint16)(HD_SKY_PACKET_PART + 2 * first + half);
        }
        else if (primitive->count == 4 && hd_mission.sky_noise.count)
        {
            uintptr_t command = (uintptr_t)packet + gpu_draw_observer_command_word() * sizeof(uint32);
            uint32 first = 0, end = hd_mission.sky_noise.count;
            while (first < end)
            {
                uint32 middle = (first + end) / 2;
                if ((uintptr_t)hd_mission.sky_noise.commands[middle] < command)
                    first = middle + 1;
                else
                    end = middle;
            }
            if (first < hd_mission.sky_noise.count && (uintptr_t)hd_mission.sky_noise.commands[first] == command)
                return;
        }
    }
    sint32 feedback = frame->hud && packet && ((uintptr_t)packet - (uintptr_t)hd_mission.feedback_packets < hd_mission.feedback_bytes || (uintptr_t)packet - (uintptr_t)hd_mission.screen_feedback_packets < hd_mission.screen_feedback_bytes);
    hd_ui_record_primitive(frame, packet, primitive, feedback, sky_part);
}

static sint32 hd_ui_page_index(const PSX_RECT *rect)
{
    for (uint32 page = 0; page < HD_UI_PAGE_COUNT; ++page)
    {
        const PSX_RECT *area = &hd_ui_page_rects[page];
        if (rect->x == area->x && rect->y == area->y && rect->w == area->w && rect->h == area->h)
            return (sint32)page;
    }
    return -1;
}

static void hd_ui_observe_copy(void *context, const PSX_RECT *source, sint32 x, sint32 y)
{
    const PSX_RECT *draw = &hd_ui_frame->source;
    sint32 page = hd_ui_page_index(source), active = hd_ui_page_index(draw);
    if (hd_ui_frame->hud || active < 0 || active >= HD_UI_TALL_PAGE || page < 0 || page >= HD_UI_TALL_PAGE || x || y != (page ^ 1) * 256)
        return;
    const GpuDrawPrimitive event = {.clip = {draw->x, draw->y, draw->x + draw->w, draw->y + draw->h}};
    uint32 index = hd_ui_frame->count;
    hd_ui_record_primitive(hd_ui_frame, NULL, &event, 0, 0);
    if (hd_ui_frame->count == index)
        return;
    uint8 copy = (uint8)(page + 1);
    if (active == page)
    {
        copy = (uint8)(HD_UI_COPY_OUT | ((page ^ 1) + 1));
        hd_ui_frame->copy_destination = copy & ~HD_UI_COPY_OUT;
    }
    hd_ui_frame->primitive[index].copy_page = copy;
}

void hd_ui_set_phase(float phase)
{
    hd_ui_phase = phase < 0.0f ? 0.0f : phase > 1.0f ? 1.0f : phase;
}

static VECTORF hd_tunnel_lerp(const VECTOR *from, const VECTOR *to, float phase)
{
    return (VECTORF){
        (float)from->vx + ((float)to->vx - (float)from->vx) * phase,
        (float)from->vy + ((float)to->vy - (float)from->vy) * phase,
        (float)from->vz + ((float)to->vz - (float)from->vz) * phase,
    };
}

void hd_ui_begin_tunnel(const uint32 *ordering, uint32 tick, uint32 texture_step, sint32 remainder, uint32 mode, uint32 elapsed,
                        const VECTOR positions[MISSION_EFFECT_RING_HISTORY], const SVECTOR angles[MISSION_EFFECT_RING_HISTORY], const uint16 palette[MISSION_EFFECT_PALETTE_COUNT])
{
    if (!hd_mission.renderer || !ordering)
        return;
    const sint32 adjacent = hd_menu_tunnel.continuous && tick - hd_menu_tunnel.tick == 1u;
    hd_menu_tunnel.sprite_bytes = 0;
    hd_menu_tunnel.mode = mode;
    memcpy(hd_menu_tunnel.particles[0], hd_menu_tunnel.particles[1], sizeof(hd_menu_tunnel.particles[0]));
    for (uint32 slot = 0; slot < MISSION_EFFECT_SPRITE_COUNT; ++slot)
        hd_menu_tunnel.particles[1][slot].phase = -1;
    const float angle_unit = 6.28318530718f / 4096.0f;
    const float fraction = (float)remainder / HD_TUNNEL_STEP;
    if (adjacent)
        memcpy(hd_menu_tunnel.from, hd_menu_tunnel.to, sizeof(hd_menu_tunnel.from));
    /* unwrap the previous phase across the entire authored wall strip */
    texture_step &= HD_TUNNEL_TEXTURE_STEPS - 1u;
    hd_menu_tunnel.scroll_from = hd_menu_tunnel.scroll_to;
    if (adjacent && texture_step < hd_menu_tunnel.texture_step)
        hd_menu_tunnel.scroll_from -= HD_TUNNEL_PERIOD;
    hd_menu_tunnel.scroll_to = HD_TUNNEL_TEXELS_PER_STEP * ((float)texture_step + fraction);
    hd_menu_tunnel.visible[0][0] = hd_menu_tunnel.visible[1][0];
    hd_menu_tunnel.visible[0][1] = hd_menu_tunnel.visible[1][1];
    const float front = (float)elapsed + fraction;
    hd_menu_tunnel.visible[1][0] = mode == 3u ? front : 0.0f;
    hd_menu_tunnel.visible[1][1] = mode == 1u ? fminf(fmaxf(fminf(front + 8.0f, 48.0f), front), MISSION_EFFECT_RING_HISTORY - 1.0f) : MISSION_EFFECT_RING_HISTORY - 1.0f;
    hd_menu_tunnel.continuous = adjacent;
    hd_menu_tunnel.tick = tick;
    hd_menu_tunnel.texture_step = texture_step;
    hd_menu_tunnel.ordering = ordering;
    hd_menu_tunnel.pending = 1;
    memcpy(hd_menu_tunnel.palette, palette, sizeof(hd_menu_tunnel.palette));
    memcpy(hd_menu_tunnel.fog, game_runtime.display.background, sizeof(hd_menu_tunnel.fog));

    const VECTORF eye = {
        ((float)positions[62].vx - (float)positions[63].vx) * fraction,
        ((float)positions[62].vy - (float)positions[63].vy) * fraction,
        ((float)positions[62].vz - (float)positions[63].vz) * fraction,
    };
    const VECTORF aim = hd_tunnel_lerp(&positions[43], &positions[42], fraction);
    const VECTORF camera_angles = {atan2f(aim.vy - eye.vy, aim.vz - eye.vz), atan2f(aim.vx - eye.vx, aim.vz - eye.vz), 0.0f};
    MATRIXF camera;
    RotMatrixf(&camera_angles, &camera);
    TransposeMatrixf(&camera, &camera);
    for (uint32 row = 0; row < MISSION_EFFECT_RING_HISTORY; ++row)
    {
        const uint32 farther = row ? row - 1u : row;
        const VECTORF section = hd_tunnel_lerp(&positions[row], &positions[farther], fraction);
        const VECTORF ring_angles = {
            (angles[row].vx + fraction * (angles[farther].vx - angles[row].vx)) * angle_unit,
            (angles[row].vy + fraction * (angles[farther].vy - angles[row].vy)) * angle_unit,
            (angles[row].vz + fraction * (angles[farther].vz - angles[row].vz)) * angle_unit,
        };
        MATRIXF ring;
        RotMatrixf(&ring_angles, &ring);
        const VECTORF offset = {section.vx - eye.vx, section.vy - eye.vy, section.vz - eye.vz};
        HD_TUNNEL_ROW *pose = &hd_menu_tunnel.to[row];
        const VECTORF right = {ring.m[0][0], ring.m[1][0], ring.m[2][0]};
        const VECTORF down = {ring.m[0][1], ring.m[1][1], ring.m[2][1]};
        ApplyMatrixf(&camera, &offset, &pose->center);
        ApplyMatrixf(&camera, &right, &pose->right);
        ApplyMatrixf(&camera, &down, &pose->down);
    }
    hd_menu_tunnel.bytes = 0;
}

void hd_ui_capture_tunnel_sprite(uint32 slot, sint32 phase, const VECTOR *offset)
{
    if (!hd_menu_tunnel.pending || slot >= MISSION_EFFECT_SPRITE_COUNT || (uint32)phase >= MISSION_EFFECT_RING_HISTORY)
        return;
    const HD_TUNNEL_ROW *pose = &hd_menu_tunnel.to[phase];
    const float x = (float)offset->vx, y = (float)offset->vy, z = (float)offset->vz;
    const VECTORF right = pose->right, down = pose->down;
    hd_menu_tunnel.particles[1][slot].center = (VECTORF){
        pose->center.vx + x * right.vx + y * down.vx + z * (right.vy * down.vz - right.vz * down.vy),
        pose->center.vy + x * right.vy + y * down.vy + z * (right.vz * down.vx - right.vx * down.vz),
        pose->center.vz + x * right.vz + y * down.vz + z * (right.vx * down.vy - right.vy * down.vx),
    };
    hd_menu_tunnel.particles[1][slot].phase = phase;
}

void hd_ui_end_tunnel_sprites(const void *packets, size_t bytes)
{
    hd_menu_tunnel.sprite_packets = packets;
    hd_menu_tunnel.sprite_bytes = bytes;
}

void hd_ui_end_tunnel(const void *packets, size_t bytes)
{
    if (!hd_menu_tunnel.pending)
        return;
    if (!hd_menu_tunnel.continuous)
    {
        memcpy(hd_menu_tunnel.from, hd_menu_tunnel.to, sizeof(hd_menu_tunnel.from));
        memcpy(hd_menu_tunnel.visible[0], hd_menu_tunnel.visible[1], sizeof(hd_menu_tunnel.visible[0]));
        hd_menu_tunnel.scroll_from = hd_menu_tunnel.scroll_to;
    }
    hd_menu_tunnel.packets = packets;
    hd_menu_tunnel.bytes = bytes;
}

static VID_GEOMETRY *hd_create_menu_tunnel(void)
{
    VID_GEOMETRY *geometry = vid_mesh_create_3d(HD_TUNNEL_VERTICES);
    if (!geometry)
        return NULL;
    VID_VERTEX3D *vertices = vid_mesh_data_3d(geometry);
    static const uint8 corners[6] = {0, 1, 2, 2, 1, 3};
    float circle[HD_TUNNEL_SIDES][2];
    for (uint32 side = 0; side < HD_TUNNEL_SIDES; ++side)
    {
        const float angle = side * (6.28318530718f / HD_TUNNEL_SIDES);
        circle[side][0] = 2048.0f * cosf(angle);
        circle[side][1] = 2048.0f * sinf(angle);
    }
    uint32 count = 0;
    for (uint32 row = 1; row < MISSION_EFFECT_RING_HISTORY; ++row)
        for (uint32 side = 0; side < HD_TUNNEL_SIDES; ++side)
            for (uint32 i = 0; i < 6; ++i)
            {
                uint32 corner = corners[i], point = (side + (corner & 1u)) % HD_TUNNEL_SIDES;
                uint32 ring = row - (corner < 2u);
                vertices[count++] = (VID_VERTEX3D){
                    .pos = {circle[point][0], (float)ring, 0.0f, circle[point][1]},
                    .uv = {corner & 1u ? 32.0f : 0.0f, HD_TUNNEL_TEXELS_PER_STEP * ((float)ring - 48.0f)},
                };
            }
    for (uint32 slot = 0; slot < MISSION_EFFECT_SPRITE_COUNT; ++slot)
        for (uint32 i = 0; i < 6; ++i)
        {
            const uint32 corner = corners[i];
            vertices[count++] = (VID_VERTEX3D){
                .pos = {0.0f, (float)(MISSION_EFFECT_RING_HISTORY + slot), 1.0f},
                .uv = {corner & 1u ? 48.0f : 32.0f, corner & 2u ? 240.0f : 224.0f},
            };
        }
    vid_mesh_commit(geometry);
    vid_mesh_static(geometry);
    return geometry;
}

static sint32 hd_prepare_menu_tunnel(HD_UI_FRAME *frame)
{
    if (!hd_menu_tunnel.shader)
        hd_menu_tunnel.shader = vid_shader_create(hd_menu_tunnel_vertex, hd_menu_tunnel_fragment);
    if (!hd_menu_tunnel.geometry)
        hd_menu_tunnel.geometry = hd_create_menu_tunnel();
    if (!hd_menu_tunnel.shader || !hd_menu_tunnel.geometry)
        return 0;
    if (!frame->tunnel_positions)
        frame->tunnel_positions = vid_tex_create_fmt(3, 2 * HD_TUNNEL_POSE_ROWS, VID_RGBA32F);
    if (!frame->tunnel_palette)
        frame->tunnel_palette = vid_tex_create_fmt(16, 1, VID_RGBA5551);
    if (!frame->tunnel_positions || !frame->tunnel_palette)
        return 0;
    if (!frame->tunnel_material)
    {
        frame->tunnel_material = vid_mat_create();
        if (!frame->tunnel_material)
            return 0;
        VID_MATERIAL_DATA *material = vid_mat_data(frame->tunnel_material);
        material->shader = hd_menu_tunnel.shader;
        material->texture = hd_mission.renderer->vram;
        material->aux[0] = frame->tunnel_palette;
        material->aux[1] = frame->tunnel_positions;
        material->depth_test = material->depth_write = 1;
        vid_mat_commit(frame->tunnel_material);
    }
    uint16 *palette = (uint16 *)vid_tex_data(frame->tunnel_palette);
    for (uint32 i = 0; i < 16; ++i)
        palette[i] = hd_vram_word(hd_menu_tunnel.palette[i]);
    vid_tex_commit(frame->tunnel_palette);

    float (*points)[4] = (float (*)[4])vid_tex_data(frame->tunnel_positions);
    for (uint32 phase = 0; phase < 2; ++phase)
    {
        const HD_TUNNEL_ROW *rows = phase ? hd_menu_tunnel.from : hd_menu_tunnel.to;
        for (uint32 row = 0; row < MISSION_EFFECT_RING_HISTORY; ++row)
        {
            const VECTORF vectors[3] = {rows[row].center, rows[row].right, rows[row].down};
            for (uint32 column = 0; column < 3; ++column, ++points)
            {
                (*points)[0] = vectors[column].vx;
                (*points)[1] = vectors[column].vy;
                (*points)[2] = vectors[column].vz;
            }
        }
        for (uint32 slot = 0; slot < MISSION_EFFECT_SPRITE_COUNT; ++slot, points += 3)
        {
            const sint32 now = hd_menu_tunnel.particles[1][slot].phase;
            const sint32 before = hd_menu_tunnel.particles[0][slot].phase;
            const sint32 interpolate = phase && hd_menu_tunnel.continuous && before >= 0 && before <= now;
            const VECTORF *center = &hd_menu_tunnel.particles[!interpolate][slot].center;
            (*points)[0] = center->vx;
            (*points)[1] = center->vy;
            (*points)[2] = center->vz;
            (*points)[3] = now >= 0 ? 1.0f : 0.0f;
        }
    }
    hd_menu_tunnel.continuous = 1;
    hd_menu_tunnel.reseeded = 0;
    vid_tex_commit(frame->tunnel_positions);
    frame->tunnel_count = HD_TUNNEL_VERTICES;
    frame->tunnel_first = hd_menu_tunnel.mode ? 0 : HD_TUNNEL_WALL_VERTICES;
    frame->tunnel_scroll[0] = hd_menu_tunnel.scroll_from;
    frame->tunnel_scroll[1] = hd_menu_tunnel.scroll_to;
    memcpy(frame->tunnel_visible, hd_menu_tunnel.visible, sizeof(frame->tunnel_visible));
    memcpy(frame->tunnel_fog, hd_menu_tunnel.fog, sizeof(frame->tunnel_fog));
    return 1;
}

static void hd_observe_tunnel_boundary(void *context, const uint32 *tag)
{
    HD_UI_FRAME *frame = hd_ui_frame;
    if (tag != hd_menu_tunnel.ordering + 255u || !frame->tunnel_count || frame->tunnel_submitted)
        return;
    const PSX_RECT *area = &frame->source;
    GpuDrawPrimitive token = {.clip = {area->x, area->y, area->x + area->w, area->y + area->h}};
    uint32 index = frame->count;
    hd_ui_record_primitive(frame, NULL, &token, 0, 0);
    if (frame->count > index)
    {
        frame->primitive[index].tunnel = 1;
        frame->tunnel_submitted = 1;
    }
}

void hd_ui_capture_begin(const DRAWENV *environment, uint32 bank)
{
    if (!hd_mission.renderer || !hd_mission.renderer->ui_shader)
        return;
    if (bank >= 2)
        return;
    hd_ui_frame = &hd_ui_frames[bank];
    hd_ui_frame->source = environment->clip;
    hd_ui_frame->clear[0] = environment->isbg ? environment->r0 : 0;
    hd_ui_frame->clear[1] = environment->isbg ? environment->g0 : 0;
    hd_ui_frame->clear[2] = environment->isbg ? environment->b0 : 0;
    hd_ui_frame->clears = environment->isbg != 0;
    hd_ui_frame->copy_destination = 0;
    hd_ui_frame->count = 0;
    hd_ui_frame->mask_check = 0;
    hd_ui_frame->hud = 0;
    hd_ui_frame->feedback = 0;
    hd_ui_frame->valid = environment->clip.w > 0 && environment->clip.h > 0;
    hd_ui_frame->capturing = 1;
    hd_ui_frame->dirty = 1;
    gpu_set_draw_observer(hd_ui_observe, NULL);
    hd_ui_frame->tunnel_has_background = 0;
    hd_ui_frame->tunnel_count = 0;
    hd_ui_frame->tunnel_submitted = 0;
    if (hd_menu_tunnel.pending && hd_prepare_menu_tunnel(hd_ui_frame) && hd_ui_frame->tunnel_count)
    {
        gpu_set_linked_tag_observer(hd_observe_tunnel_boundary, NULL);
        hd_menu_tunnel.observing = 1;
    }
    gpu_observe_vram_copies(hd_ui_observe_copy);
}

static void hd_snapshot_depth_palette(uint32 band)
{
    uint16 *destination = (uint16 *)vid_tex_data(hd_mission.renderer->depth_palettes);
    destination += HD_DEPTH_PALETTE_W * band * HD_DEPTH_PALETTE_H;
    const uint16 *source = VRAM + HD_DEPTH_PALETTE_Y * GPU_VRAM_WIDTH + HD_DEPTH_PALETTE_X;
    for (uint32 row = 0; row < HD_DEPTH_PALETTE_H; ++row)
        for (uint32 column = 0; column < HD_DEPTH_PALETTE_W; ++column)
            destination[row * HD_DEPTH_PALETTE_W + column] = hd_vram_word(source[row * GPU_VRAM_WIDTH + column]);
}

static void hd_queue_sky_source(uint16 part, sint32 *seen)
{
    if (!hd_sky_frame.valid || *seen)
        return;
    const PSX_RECT *area = &hd_sky_frame.source;
    const GpuDrawPrimitive marker = {.clip = {area->x, area->y, area->x + area->w, area->y + area->h}};
    hd_ui_record_primitive(&hd_sky_frame, NULL, &marker, 0, part);
    *seen = 1;
}

static void hd_observe_mission_tag(void *context, const uint32 *tag)
{
    if (tag == hd_mission.sky_noise.anchor)
        hd_queue_sky_source(HD_SKY_NOISE_SOURCE, &hd_mission.sky_noise.anchor_seen);
    if (tag == hd_mission.sky_mode_four.first)
        hd_queue_sky_source(hd_mission.sky_mode_four.part, &hd_mission.sky_mode_four.seen);
    if (!hd_mission.depth_palette.ordering)
        return;
    uintptr_t offset = (uintptr_t)tag - (uintptr_t)hd_mission.depth_palette.ordering;
    if (offset >= HD_DEPTH_BUCKETS * sizeof(*tag))
        return;
    sint32 previous = hd_mission.depth_palette.bucket;
    while (hd_mission.depth_palette.next_band >= 0)
    {
        sint32 band = hd_mission.depth_palette.next_band;
        sint32 bucket = band == HD_DEPTH_BANDS ? HD_DEPTH_BUCKETS - 1 : 1 + hd_mission.depth_palette.boundary[band];
        if (previous != bucket)
            break;
        /* the next native OT tag follows the preceding bucket's transfers */
        hd_snapshot_depth_palette((uint32)band);
        --hd_mission.depth_palette.next_band;
    }
    hd_mission.depth_palette.bucket = (sint32)(offset / sizeof(*tag));
}

void hd_ui_capture_end(void)
{
    if (!hd_ui_frame->capturing)
        return;
    if (hd_menu_tunnel.observing)
    {
        gpu_set_linked_tag_observer(NULL, NULL);
        hd_menu_tunnel.observing = 0;
    }
    if (hd_mission.depth_palette.ordering || (hd_ui_frame->hud && (hd_mission.sky_noise.anchor || hd_mission.sky_mode_four.first)))
        gpu_set_linked_tag_observer(NULL, NULL);
    if (hd_ui_frame->hud && hd_mission.sky_noise.anchor)
    {
        hd_queue_sky_source(HD_SKY_NOISE_SOURCE, &hd_mission.sky_noise.anchor_seen);
        hd_mission.sky_noise.anchor = NULL;
    }
    if (hd_ui_frame->hud && hd_mission.sky_mode_four.first)
    {
        hd_queue_sky_source(hd_mission.sky_mode_four.part, &hd_mission.sky_mode_four.seen);
        hd_mission.sky_mode_four.first = NULL;
        hd_mission.sky_mode_four.bytes = 0;
    }
    if (hd_mission.depth_palette.ordering)
    {
        hd_mission.depth_palette.ordering = NULL;
        while (hd_mission.depth_palette.next_band >= 0)
            hd_snapshot_depth_palette((uint32)hd_mission.depth_palette.next_band--);
        vid_tex_commit(hd_mission.renderer->depth_palettes);
        hd_mission.renderer->depth_palette_ready = 1;
    }
    gpu_set_draw_observer(NULL, NULL);
    hd_ui_frame->capturing = 0;
}

static VID_VERTEX2D hd_ui_vertex_at(const HD_UI_PRIMITIVE *captured, uint32 index, float rewind)
{
    const GpuDrawPrimitive *primitive = &captured->draw;
    const GpuDrawVertex *in = &primitive->vertex[index];
    VID_VERTEX2D out = {0};
    out.pos[0] = (float)(in->x - hd_ui_frame->source.x);
    out.pos[1] = (float)(in->y - hd_ui_frame->source.y);
    if (captured->hud_motion)
        for (uint32 axis = 0; axis < 2; ++axis)
            out.pos[axis] += captured->hud_to[index][axis] + rewind * captured->hud_delta[index][axis];
    out.uv[0] = (float)in->u;
    out.uv[1] = (float)in->v;
    out.color[0] = (uint8)(in->rgb >> 16);
    out.color[1] = (uint8)(in->rgb >> 8);
    out.color[2] = (uint8)in->rgb;
    out.color[3] = 255;
    out.tex[0] = primitive->page;
    out.tex[1] = primitive->clut;
    out.tex[2] = (uint16)primitive->flags;
    return out;
}

static uint32 hd_ui_emit_at(VID_VERTEX2D *out, const HD_UI_PRIMITIVE *captured, float rewind)
{
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    const GpuDrawPrimitive *primitive = &captured->draw;
    if (primitive->count != 2)
    {
        uint32 count = primitive->count == 4 ? 6 : 3;
        for (uint32 i = 0; i < count; ++i)
            out[i] = hd_ui_vertex_at(captured, order[i], rewind);
        return count;
    }
    VID_VERTEX2D a = hd_ui_vertex_at(captured, 0, rewind);
    VID_VERTEX2D b = hd_ui_vertex_at(captured, 1, rewind);
    if (captured->sky_part >= HD_SKY_PACKET_PART)
    {
        uint32 part = captured->sky_part - HD_SKY_PACKET_PART;
        const uint16 *points = hd_mission.sky_geometry[part / 2u].source.grid + (part & 1u);
        uint16 joined = (primitive->flags & GPU_DRAW_JOINED) ? 4 : 0;
        for (uint32 i = 0; i < 6; ++i)
        {
            uint16 corner = order[i];
            out[i] = (corner & 1u) ? b : a;
            out[i].pos[0] = a.pos[0];
            out[i].pos[1] = a.pos[1];
            out[i].pos[2] = b.pos[0];
            out[i].pos[3] = b.pos[1];
            out[i].rect[0] = points[0];
            out[i].rect[1] = points[1];
            out[i].tex[3] = 2 + corner + joined;
        }
        return 6;
    }
    float x = b.pos[0] - a.pos[0], y = b.pos[1] - a.pos[1];
    float length = sqrtf(x * x + y * y);
    float dx = length > 0 ? x / length : 1.0f;
    float dy = length > 0 ? y / length : 0.0f;
    float start = (primitive->flags & GPU_DRAW_JOINED) ? 0.5f : -0.5f;
    if (!length && start > 0)
        return 0;
    a.pos[0] += 0.5f + dx * start;
    a.pos[1] += 0.5f + dy * start;
    b.pos[0] += 0.5f + dx * 0.5f;
    b.pos[1] += 0.5f + dy * 0.5f;
    VID_VERTEX2D points[4] = {a, b, a, b};
    for (uint32 i = 0; i < 4; ++i)
    {
        float half = i < 2 ? -0.5f : 0.5f;
        points[i].pos[0] -= dy * half;
        points[i].pos[1] += dx * half;
    }
    for (uint32 i = 0; i < 6; ++i)
    {
        out[i] = points[order[i]];
        if (captured->anchor == HD_HUD_ANCHOR_BRIDGE)
        {
            out[i].tex[3] = 17;
            out[i].pos[2] = ((order[i] & 1u) != 0u) == (b.pos[0] > a.pos[0]) ? 1.0f : -1.0f;
        }
    }
    return 6;
}

static uint32 hd_ui_emit(VID_VERTEX2D *out, const HD_UI_PRIMITIVE *captured)
{
    uint32 count = hd_ui_emit_at(out, captured, 0.0f);
    if (count && captured->hud_motion)
    {
        VID_VERTEX2D previous[6];
        if (hd_ui_emit_at(previous, captured, 1.0f) == count)
            for (uint32 i = 0; i < count; ++i)
            {
                out[i].pos[2] = previous[i].pos[0] - out[i].pos[0];
                out[i].pos[3] = previous[i].pos[1] - out[i].pos[1];
                if (captured->hud_tape_y >= 0.0f)
                {
                    out[i].tex[3] = 14;
                    out[i].alpha = captured->hud_tape_y;
                }
                else
                    out[i].tex[3] = 13;
            }
    }
    return count;
}

static void hd_effect_view(float phase, MATRIXF *view);

static sint32 hd_ui_history_ready(uint32 page)
{
    if (hd_ui_black_bands & hd_ui_page_bands[page])
        return 1;
    if (page == HD_UI_TALL_PAGE)
        return hd_ui_strip_valid || hd_ui_pages[page].valid || hd_ui_pages[0].valid || hd_ui_pages[1].valid;
    return hd_ui_pages[page].valid || (hd_ui_tall_owns & (1u << page));
}

static void hd_ui_publish_bands(uint32 page)
{
    hd_ui_black_bands &= ~hd_ui_page_bands[page];
    if (page == HD_UI_TALL_PAGE)
        hd_ui_strip_valid = 0;
}

static sint32 hd_ui_queue_history(uint32 page, VID_RECT viewport, sint32 stencil)
{
    const uint32 bands = hd_ui_page_bands[page];
    vid_viewport(viewport);
    if (!(bands & hd_ui_black_bands))
    {
        if (page == HD_UI_TALL_PAGE && hd_ui_tall_owns == 3 && !hd_ui_strip_valid)
            return vid_blit_target(hd_ui_pages[page].image, stencil);
        if (page < HD_UI_TALL_PAGE && !(hd_ui_tall_owns & (1u << page)))
            return !hd_ui_pages[page].valid || vid_blit_target(hd_ui_pages[page].image, stencil);
    }
    const sint32 edges[] = {0, 240, 256, 480, 496};
    const uint32 owners[] = {hd_ui_tall_owns & 1u ? HD_UI_TALL_PAGE : 0, HD_UI_TALL_PAGE, hd_ui_tall_owns & 2u ? HD_UI_TALL_PAGE : 1, 1};
    const PSX_RECT *destination = &hd_ui_page_rects[page];
    for (uint32 i = 0; i < 4; ++i)
    {
        uint32 band = 1u << i;
        if (!(bands & band))
            continue;
        sint32 top = (edges[i] - destination->y) * viewport.h / destination->h;
        sint32 end = (edges[i + 1] - destination->y) * viewport.h / destination->h;
        if (end <= top)
            continue;
        vid_viewport((VID_RECT){viewport.x, viewport.y + top, viewport.w, end - top});
        if (band & hd_ui_black_bands)
        {
            if (!vid_clear_viewport(0, 0, 0, stencil))
                return 0;
        }
        else if (band == HD_UI_STRIP && hd_ui_strip_valid)
        {
            if (!vid_blit_target(hd_ui_strip_image, stencil))
                return 0;
        }
        else
        {
            uint32 source = owners[i];
            if (!hd_ui_pages[source].valid)
                continue;
            const PSX_RECT *from = &hd_ui_page_rects[source];
            sint32 from_top = (edges[i] - from->y) * hd_ui_pages[source].h / from->h;
            sint32 from_end = (edges[i + 1] - from->y) * hd_ui_pages[source].h / from->h;
            if (from_end > from_top && !vid_blit_target_region(hd_ui_pages[source].image, (VID_RECT){0, from_top, hd_ui_pages[source].w, from_end - from_top}, stencil))
                return 0;
        }
    }
    vid_viewport(viewport);
    return 1;
}

static void hd_sky_project_point(const VECTORF *point, const MATRIXF *view, float focal, float screen[2])
{
    VECTORF eye;
    ApplyMatrixf(view, point, &eye);
    float scale = focal / fmaxf(eye.vz, focal * 0.5f);
    screen[0] = fmaxf(-1024.0f, fminf(1023.0f, eye.vx * scale));
    screen[1] = fmaxf(-1024.0f, fminf(1023.0f, eye.vy * scale));
}

static sint32 hd_ui_prepare(sint32 mask_batches)
{
    if (!hd_ui_frame->dirty && hd_ui_frame->mask_batches == mask_batches)
        return 1;
    const uint64 needed = (uint64)hd_ui_frame->count * 6u;
    if (needed > UINT32_MAX / sizeof(VID_VERTEX2D))
        return 0;
    if (hd_ui_frame->count > hd_ui_frame->batch_capacity)
    {
        HD_UI_BATCH *batches = realloc(hd_ui_frame->batch, (size_t)hd_ui_frame->count * sizeof(*batches));
        if (!batches)
            return 0;
        hd_ui_frame->batch = batches;
        hd_ui_frame->batch_capacity = hd_ui_frame->count;
    }
    if (needed > hd_ui_frame->geometry_capacity)
    {
        VID_GEOMETRY *geometry = vid_mesh_create_2d((uint32)needed);
        if (!geometry)
            return 0;
        vid_mesh_free(hd_ui_frame->geometry);
        hd_ui_frame->geometry = geometry;
        hd_ui_frame->geometry_capacity = (uint32)needed;
    }
    VID_VERTEX2D *vertices = vid_mesh_data_2d(hd_ui_frame->geometry);
    MATRIXF panorama_view[2];
    float panorama_height = 0.0f;
    const sint32 panorama_motion = hd_ui_frame == &hd_sky_frame && hd_mission.sky_panorama && hd_mission.horizon.focal;
    if (panorama_motion)
    {
        hd_effect_view(0.0f, &panorama_view[0]);
        hd_effect_view(1.0f, &panorama_view[1]);
        panorama_height = (float)(sint32)(hd_mission.camera[1].position[1] - hd_mission.camera[0].position[1]) / 16384.0f;
    }
    uint32 written = 0;
    hd_ui_frame->batches = 0;
    for (uint32 i = 0; i < hd_ui_frame->count; ++i)
    {
        const HD_UI_PRIMITIVE *captured = &hd_ui_frame->primitive[i];
        if (captured->sky_part >= HD_SKY_NOISE_SOURCE)
        {
            const uint8 source = (uint8)(captured->sky_part - HD_SKY_NOISE_SOURCE + 1u);
            hd_ui_frame->batch[hd_ui_frame->batches++] = (HD_UI_BATCH){.sky_source = source, .mask = 1};
            continue;
        }
        if (captured->tunnel)
        {
            hd_ui_frame->batch[hd_ui_frame->batches++] = (HD_UI_BATCH){.tunnel = 1};
            continue;
        }
        if (captured->copy_page)
        {
            hd_ui_frame->batch[hd_ui_frame->batches++] = (HD_UI_BATCH){.copy_page = captured->copy_page};
            continue;
        }
        const GpuDrawPrimitive *primitive = &captured->draw;
        if (hd_ui_frame == &hd_sky_frame && hd_mission.panorama.active && primitive->count == 3 &&
            captured->sky_part >= HD_SKY_PACKET_PART && captured->sky_part < HD_SKY_NOISE_SOURCE &&
            hd_mission.sky_geometry[(captured->sky_part - HD_SKY_PACKET_PART) / 2u].kind == HD_SKY_PANORAMA)
            continue;
        uint32 count = hd_ui_emit(vertices + written, captured);
        if (!count)
            continue;
        if (captured->sky_part && primitive->count == 3)
        {
            const sint32 explicit_packet = captured->sky_part >= HD_SKY_PACKET_PART;
            uint32 part = captured->sky_part - (explicit_packet ? HD_SKY_PACKET_PART : 1u);
            uint32 index = part / 2u;
            for (uint32 i = 0; i < 3; ++i)
            {
                uint32 corner = (part & 1u) + i;
                VID_VERTEX2D *vertex = &vertices[written + i];
                if (explicit_packet)
                {
                    const HD_SKY_PACKET *source = &hd_mission.sky_geometry[index];
                    if (source->kind == HD_SKY_HORIZON)
                    {
                        vertex->tex[2] |= HD_DRAW_LEGACY_HORIZON;
                        uint8 endpoint = source->source.row_endpoint[corner];
                        if (endpoint)
                        {
                            vertex->rect[0] = endpoint - 1u;
                            vertex->tex[3] = 10;
                        }
                        continue;
                    }
                    const SVECTOR *point = &source->source.corners[corner];
                    if (source->kind == HD_SKY_PANORAMA)
                    {
                        if (panorama_motion)
                        {
                            VECTORF local = {(float)point->vx, (float)point->vy, (float)point->vz};
                            float before[2], now[2];
                            float focal = (float)hd_mission.horizon.focal;
                            hd_sky_project_point(&local, &panorama_view[1], focal, now);
                            local.vy += panorama_height;
                            hd_sky_project_point(&local, &panorama_view[0], focal, before);
                            vertex->pos[0] = hd_ui_frame->source.w * 0.5f + now[0];
                            vertex->pos[1] = hd_ui_frame->source.h * 0.5f + now[1];
                            vertex->pos[2] = before[0] - now[0];
                            vertex->pos[3] = before[1] - now[1];
                            vertex->tex[3] = 11;
                        }
                        continue;
                    }
                    vertex->pos[2] = (float)point->vx;
                    vertex->pos[3] = (float)point->vy;
                    vertex->alpha = (float)point->vz;
                }
                else
                {
                    uint32 radial = hd_mission.sky_tunnel.quads[index].radial[corner & 1u];
                    vertex->pos[2] = (float)(sint16)radial;
                    vertex->pos[3] = (float)(sint16)(radial >> 16);
                    vertex->alpha = (float)(hd_mission.sky_tunnel.quads[index].distance + (corner < 2 ? HD_SKY_TUNNEL_SPACING : 0));
                }
                vertex->tex[3] = 1;
            }
        }
        if (hd_ui_frame == &hd_sky_frame && primitive->count == 4 &&
            !(primitive->flags & (GPU_DRAW_TEXTURE | GPU_DRAW_BLEND)))
        {
            const PSX_RECT *source = &hd_ui_frame->source;
            const GpuDrawVertex *v = primitive->vertex;
            if (v[0].x <= source->x && v[0].y <= source->y &&
                v[3].x >= source->x + source->w && v[3].y >= source->y + source->h)
                for (uint32 j = 0; j < count; ++j)
                {
                    vertices[written + j].tex[3] = 15;
                    vertices[written + j].tex[2] |= HD_DRAW_LEGACY_HORIZON;
                }
        }
        uint16 region[2];
        uint16 sampling = hd_ui_frame == &hd_sky_frame ? hd_surface_sampling(primitive, region, HD_SAMPLE_SKY) : 0;
        if (sampling)
        {
            for (uint32 j = 0; j < count; ++j)
            {
                VID_VERTEX2D *vertex = &vertices[written + j];
                vertex->tex[2] |= sampling;
                vertex->rect[0] = region[0];
                vertex->rect[1] = region[1];
            }
        }
        const PSX_RECT *area = &hd_ui_frame->source;
        HD_UI_BATCH current = {0};
        current.first = written;
        current.count = count;
        current.window = primitive->texture_window;
        current.clip[0] = primitive->clip[0] > area->x ? primitive->clip[0] - area->x : 0;
        current.clip[1] = primitive->clip[1] > area->y ? primitive->clip[1] - area->y : 0;
        current.clip[2] = primitive->clip[2] < area->x + area->w ? primitive->clip[2] - area->x : area->w;
        current.clip[3] = primitive->clip[3] < area->y + area->h ? primitive->clip[3] - area->y : area->h;
        current.blend = (primitive->flags & GPU_DRAW_BLEND) ? (uint8)(((primitive->page >> 5) & 3u) + 1u) : 0;
        current.textured = (primitive->flags & GPU_DRAW_TEXTURE) != 0;
        current.feedback = (primitive->flags & HD_DRAW_FEEDBACK) != 0;
        current.mask = primitive->mask;
        current.anchor = captured->anchor;
        current.wide_clip = captured->wide_clip;
        HD_UI_BATCH *last = hd_ui_frame->batches ? &hd_ui_frame->batch[hd_ui_frame->batches - 1] : NULL;
        if (!current.blend && last && !last->copy_page && !last->tunnel && !last->sky_source && !last->blend && last->feedback == current.feedback && (!mask_batches || (last->mask == current.mask && ((current.mask & 1u) || (!current.textured && !last->textured)))) && last->window == current.window && last->anchor == current.anchor && last->wide_clip == current.wide_clip && !memcmp(last->clip, current.clip, sizeof(current.clip)))
            last->count += count;
        else
            hd_ui_frame->batch[hd_ui_frame->batches++] = current;
        written += count;
    }
    if (written)
        vid_mesh_commit_range(hd_ui_frame->geometry, 0, written);
    hd_ui_frame->dirty = 0;
    hd_ui_frame->mask_batches = mask_batches;
    return 1;
}

static sint32 hd_ui_submit(VID_GEOMETRY *geometry, const HD_UI_BATCH *batch, float data[HD_DRAW_VECTORS][4], uint32 blend, sint32 stencil)
{
    static const uint8 material[5] = {0, 1, 2, 3, 2};
    HD_RENDERER *renderer = hd_mission.renderer;
    data[5][2] = (float)blend;
    if (batch->feedback)
    {
        if (hd_feedback.source == HD_FEEDBACK_SLOTS || !stencil)
            return 1;
        data[5][3] = 4.0f;
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        vid_pass(hd_feedback.material[hd_feedback.source][material[blend]]);
        return vid_submit(geometry, NULL, batch->first, batch->count);
    }
    if (!hd_ui_frame->mask_batches)
    {
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        vid_pass(renderer->ui_material[0][material[blend]]);
        return vid_submit(geometry, NULL, batch->first, batch->count);
    }

    uint32 force = batch->mask & 1u;
    uint32 first = force || (batch->textured && blend);
    uint32 last = force || (batch->textured && (!batch->blend || blend));
    for (uint32 mask = first; mask <= last; ++mask)
    {
        /* masked pixels use depth 0; unmasked pixels write depth 0.5 */
        uint32 comparison = !(batch->mask & 2u) ? 1u : mask ? 3u : 2u;
        data[5][3] = (float)(1u + mask + force * 2u);
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        vid_pass(stencil ? renderer->ui_mask[(batch->mask & 2u) | mask][material[blend]] : renderer->ui_material[comparison][material[blend]]);
        if (!vid_submit(geometry, NULL, batch->first, batch->count))
            return 0;
    }
    return 1;
}

static void hd_horizon_project_row(const VECTORF points[2], const MATRIXF *view, float focal, float screen[2][2])
{
    static const float bounds[2] = {160.0f, 120.0f};
    float projected[2][2];
    for (uint32 i = 0; i < 2; ++i)
        hd_sky_project_point(&points[i], view, focal, projected[i]);

    float first = 0.0f, last = 1.0f, direction[2];
    for (uint32 axis = 0; axis < 2; ++axis)
    {
        float head = projected[0][axis], bound = bounds[axis];
        direction[axis] = projected[1][axis] - head;
        if (fabsf(direction[axis]) > 0.0001f)
        {
            float a = (-bound - head) / direction[axis];
            float b = (bound - head) / direction[axis];
            first = fmaxf(first, fminf(a, b));
            last = fminf(last, fmaxf(a, b));
        }
        else if (fabsf(head) > bound)
            last = -1.0f;
    }
    for (uint32 i = 0; i < 2; ++i)
        for (uint32 axis = 0; axis < 2; ++axis)
        {
            float value = first <= last ? projected[0][axis] + direction[axis] * (i ? last : first) : projected[i][axis];
            screen[i][axis] = fmaxf(-bounds[axis], fminf(bounds[axis], value));
        }
}

static void hd_horizon_motion(float phase, float data[HD_DRAW_VECTORS][4])
{
    const uint32 rows = hd_mission.horizon.seen;
    if (!rows || !hd_mission.horizon.focal)
        return;
    QUATF rotation = hd_mission.horizon.rotation[1];
    MATRIXF view;
    if (hd_mission.horizon.previous)
        SlerpQuatf(&hd_mission.horizon.rotation[0], &hd_mission.horizon.rotation[1], phase, &rotation);
    QuatMatrixf(&rotation, &view);
    for (uint32 row = 0; row < HD_SKY_HORIZON_ROWS; ++row)
    {
        if (!(rows & (1u << row)))
            continue;
        const uint32 before = (hd_mission.horizon.previous & (1u << row)) ? 0 : 1;
        VECTORF blended[2];
        for (uint32 endpoint = 0; endpoint < 2; ++endpoint)
        {
            const SVECTOR *a = &hd_mission.horizon.rows[before][row][endpoint];
            const SVECTOR *b = &hd_mission.horizon.rows[1][row][endpoint];
            blended[endpoint] = (VECTORF){a->vx + phase * (b->vx - a->vx), a->vy + phase * (b->vy - a->vy), a->vz + phase * (b->vz - a->vz)};
        }
        float target[2][2];
        hd_horizon_project_row(blended, &view, (float)hd_mission.horizon.focal, target);
        for (uint32 endpoint = 0; endpoint < 2; ++endpoint)
            for (uint32 axis = 0; axis < 2; ++axis)
                data[6 + row][2 * endpoint + axis] = target[endpoint][axis];
    }
}

typedef struct
{
    float x, y;
} HD_HORIZON_POINT;

static float hd_horizon_side(const VECTORF *line, HD_HORIZON_POINT p)
{
    return line->vx * p.x + line->vy * p.y + line->vz;
}

static uint32 hd_horizon_clip(HD_HORIZON_POINT out[6], const HD_HORIZON_POINT *in, uint32 count, const VECTORF *line, float sign)
{
    uint32 size = 0;
    for (uint32 i = 0; i < count; ++i)
    {
        const HD_HORIZON_POINT a = in[i], b = in[(i + 1u) % count];
        const float da = sign * hd_horizon_side(line, a), db = sign * hd_horizon_side(line, b);
        if (da >= 0.0f)
            out[size++] = a;
        if ((da < 0.0f && db > 0.0f) || (da > 0.0f && db < 0.0f))
        {
            const float t = da / (da - db);
            out[size++] = (HD_HORIZON_POINT){a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)};
        }
    }
    return size;
}

static sint32 hd_draw_horizon(float half_width, float half_height, float phase, sint32 stencil)
{
    const uint32 rows = hd_mission.horizon.row_count;
    if (!rows || !hd_mission.horizon.focal)
        return 0;
    enum { CAPACITY = (HD_SKY_HORIZON_ROWS + 1) * 12 };
    if (!hd_mission.horizon.geometry)
        hd_mission.horizon.geometry = vid_mesh_create_2d(CAPACITY);
    VID_GEOMETRY *geometry = hd_mission.horizon.geometry;
    if (!geometry)
        return -1;
    QUATF rotation = hd_mission.horizon.rotation[1];
    if (hd_mission.horizon.previous)
        SlerpQuatf(&hd_mission.horizon.rotation[0], &hd_mission.horizon.rotation[1], phase, &rotation);
    MATRIXF view;
    QuatMatrixf(&rotation, &view);
    VECTORF lines[HD_SKY_HORIZON_ROWS];
    for (uint32 row = 0; row < rows; ++row)
    {
        const uint32 before = (hd_mission.horizon.previous & (1u << row)) ? 0 : 1;
        VECTORF eye[2];
        for (uint32 j = 0; j < 2; ++j)
        {
            const SVECTOR *a = &hd_mission.horizon.rows[before][row][j], *b = &hd_mission.horizon.rows[1][row][j];
            const VECTORF point = {a->vx + phase * (b->vx - a->vx), a->vy + phase * (b->vy - a->vy),
                                   a->vz + phase * (b->vz - a->vz)};
            ApplyMatrixf(&view, &point, &eye[j]);
        }
        const VECTORF a = eye[0], b = eye[1];
        VECTORF normal = {a.vy * b.vz - a.vz * b.vy, a.vz * b.vx - a.vx * b.vz, a.vx * b.vy - a.vy * b.vx};
        const float scale = 1.0f / fmaxf(sqrtf(normal.vx * normal.vx + normal.vy * normal.vy), 1.0f);
        lines[row] = (VECTORF){normal.vx * scale, normal.vy * scale, normal.vz * scale * hd_mission.horizon.focal};
    }

    const HD_HORIZON_POINT rectangle[4] = {{-half_width, -half_height}, {half_width, -half_height},
                                         {half_width, half_height}, {-half_width, half_height}};
    VID_VERTEX2D *vertices = vid_mesh_data_2d(geometry);
    uint32 count = 0;
    for (uint32 band = 0; band <= rows; ++band)
    {
        if (!(hd_mission.horizon.bands & (1u << band)))
            continue;
        HD_HORIZON_POINT first[6], second[6];
        uint32 size = 4;
        const HD_HORIZON_POINT *polygon = rectangle;
        if (band)
        {
            size = hd_horizon_clip(first, polygon, size, &lines[band - 1u], 1.0f);
            polygon = first;
        }
        if (band < rows)
        {
            size = hd_horizon_clip(second, polygon, size, &lines[band], -1.0f);
            polygon = second;
        }
        for (uint32 i = 1; i + 1u < size; ++i)
        {
            const HD_HORIZON_POINT points[3] = {polygon[0], polygon[i], polygon[i + 1u]};
            for (uint32 j = 0; j < 3; ++j)
            {
                VID_VERTEX2D vertex = {.pos = {points[j].x, points[j].y}, .color = {0, 0, 0, 255}};
                uint32 color = hd_mission.horizon.colors[band], previous = color;
                float t = 1.0f;
                if (band && band < rows && (hd_mission.horizon.gradients & (1u << band)))
                {
                    previous = hd_mission.horizon.colors[band - 1u];
                    const float a = hd_horizon_side(&lines[band - 1u], points[j]);
                    const float b = -hd_horizon_side(&lines[band], points[j]);
                    t = fmaxf(0.0f, fminf(1.0f, a / fmaxf(a + b, 0.0001f)));
                }
                for (uint32 c = 0; c < 3; ++c)
                {
                    const float a = (previous >> (c * 8u)) & 255u, b = (color >> (c * 8u)) & 255u;
                    vertex.color[c] = (uint8)(a + t * (b - a) + 0.5f);
                }
                vertices[count++] = vertex;
            }
        }
    }
    if (!count)
        return 0;
    vid_mesh_commit_range(geometry, 0, count);
    float data[HD_DRAW_VECTORS][4] = {{-half_width, -half_height, half_width, half_height}, {1.0f / half_width, -1.0f / half_height}};
    HD_RENDERER *renderer = hd_mission.renderer;
    data[5][3] = stencil ? 4.0f : 0.0f;
    vid_pass(stencil ? renderer->ui_mask[1][0] : renderer->ui_material[0][0]);
    vid_uniforms(data[0], HD_DRAW_VECTORS);
    return vid_submit(geometry, NULL, 0, count) ? 1 : -1;
}

static sint32 hd_draw_foreground_flare(VID_RECT viewport, float phase);

static sint32 hd_draw_native_sky_noise(const HD_UI_BATCH *source_batch, const float draw[HD_DRAW_VECTORS][4], float phase, float margin, sint32 stencil)
{
    const HD_SKY_NOISE_FRAME *latest = &hd_mission.sky_noise.frame[hd_mission.sky_noise.bank];
    const HD_SKY_NOISE_FRAME *prior = &hd_mission.sky_noise.frame[hd_mission.sky_noise.bank ^ 1u];
    if (!latest->point_count)
        return 1;
    if (!hd_mission.sky_noise.geometry)
        hd_mission.sky_noise.geometry = vid_mesh_create_2d(HD_SKY_NOISE_POINTS * 6u);
    VID_GEOMETRY *geometry = hd_mission.sky_noise.geometry;
    if (!geometry)
        return 0;

    MATRIXF view;
    hd_effect_view(phase, &view);
    float fraction[3];
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        const float a = (float)(hd_mission.camera[0].position[axis] & 4095u);
        const float b = (float)(hd_mission.camera[1].position[axis] & 4095u);
        fraction[axis] = (a + phase * (b - a)) / 4096.0f;
    }
    const float attenuation = hd_mission.sky_noise.interpolate && prior->point_count ?
        prior->attenuation + phase * (latest->attenuation - prior->attenuation) : latest->attenuation;
    const float focal = hd_mission.projection.distance;
    const float center_x = hd_sky_frame.source.w * 0.5f, center_y = hd_sky_frame.source.h * 0.5f;
    const float far_color[3] = {6.0f, 7.0f, 8.0f};
    const float base_color[3] = {96.0f, 112.0f, 128.0f};
    float color[3];
    for (uint32 channel = 0; channel < 3; ++channel)
        color[channel] = base_color[channel] + attenuation * (far_color[channel] - base_color[channel]);
    VID_VERTEX2D *vertices = vid_mesh_data_2d(geometry);
    uint32 written = 0;
    for (uint32 i = 0; i < latest->point_count; ++i)
    {
        const SVECTOR *b = &latest->points[i];
        const SVECTOR *a = hd_mission.sky_noise.interpolate && i < prior->point_count ? &prior->points[i] : b;
        if (b->vx - a->vx != latest->base[0] - prior->base[0] ||
            b->vy - a->vy != latest->base[1] - prior->base[1] ||
            b->vz - a->vz != latest->base[2] - prior->base[2])
            a = b;
        VECTORF point = {
            a->vx + phase * (b->vx - a->vx) - fraction[0],
            a->vy + phase * (b->vy - a->vy) - fraction[1],
            a->vz + phase * (b->vz - a->vz) - fraction[2],
        };
        ApplyMatrixf(&view, &point, &point);
        const float distance = fabsf(point.vz);
        if (distance > 4096.0f)
            continue;
        const float scale = focal / (point.vz + 8192.0f);
        VID_VERTEX2D vertex = {.color = {0, 0, 0, 255}, .tex = {0, 0, GPU_DRAW_BLEND}};
        for (uint32 channel = 0; channel < 3; ++channel)
            vertex.color[channel] = (uint8)(color[channel] + distance * (far_color[channel] - color[channel]) / 4096.0f);
        if (!(i & 15u))
            vertex.color[0] = (uint8)color[1];
        const float x = center_x + point.vx * scale, y = center_y + point.vy * scale;
        static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
        for (uint32 corner = 0; corner < 6; ++corner)
        {
            vertex.pos[0] = x + (float)(order[corner] & 1u);
            vertex.pos[1] = y + (float)(order[corner] >> 1u);
            vertices[written++] = vertex;
        }
    }
    if (!written)
        return 1;
    vid_mesh_commit_range(geometry, 0, written);
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, draw, sizeof(data));
    data[0][0] = -margin;
    data[0][1] = 0.0f;
    data[0][2] = hd_sky_frame.source.w + margin;
    data[0][3] = (float)hd_sky_frame.source.h;
    data[1][2] = -1.0f / data[18][2];
    HD_UI_BATCH batch = *source_batch;
    batch.count = written;
    batch.blend = 2;
    return hd_ui_submit(geometry, &batch, data, batch.blend, stencil);
}

enum { HD_SKY_RING_VERTICES = HD_SKY_TUNNEL_ROWS * HD_SKY_TUNNEL_POINTS * 6 };

static VID_GEOMETRY *hd_create_sky_rings(void)
{
    VID_GEOMETRY *geometry = vid_mesh_create_2d(HD_SKY_RING_VERTICES);
    if (!geometry)
        return NULL;
    VECTORF ring[HD_SKY_TUNNEL_POINTS];
    for (uint32 i = 0; i < HD_SKY_TUNNEL_POINTS; ++i)
    {
        const float angle = (float)i * 204.0f * RAD12;
        ring[i] = (VECTORF){cosf(angle) * 2048.0f, sinf(angle) * 2048.0f, 0.0f};
    }
    const GpuDrawPrimitive material = {
        .vertex = {{0, 0, 0, 128}, {0, 0, 63, 128}, {0, 0, 0, 191}, {0, 0, 63, 191}},
        .page = 0x19u, .clut = 0x4ed6u, .count = 4, .flags = GPU_DRAW_TEXTURE,
    };
    uint16 region[2];
    const uint16 sampling = hd_surface_sampling(&material, region, HD_SAMPLE_SKY);
    static const uint8 corners[6] = {0, 1, 2, 2, 1, 3};
    VID_VERTEX2D *vertices = vid_mesh_data_2d(geometry);
    for (uint32 row = 0, write = 0; row < HD_SKY_TUNNEL_ROWS; ++row)
    {
        for (uint32 side = 0; side < HD_SKY_TUNNEL_POINTS; ++side)
        {
            for (uint32 j = 0; j < 6; ++j)
            {
                const uint32 corner = corners[j];
                const VECTORF point = ring[(side + (corner & 1u)) % HD_SKY_TUNNEL_POINTS];
                const float depth = -(float)((row + (corner >> 1u)) * HD_SKY_TUNNEL_SPACING);
                VID_VERTEX2D vertex = {.pos = {0, 0, point.vx, point.vy}, .alpha = depth, .color = {135, 135, 135, 255},
                    .tex = {material.page, material.clut, GPU_DRAW_TEXTURE | sampling, 16}};
                vertex.uv[0] = (float)material.vertex[corner].u;
                vertex.uv[1] = (float)material.vertex[corner].v;
                if (sampling)
                    memcpy(vertex.rect, region, sizeof(region));
                vertices[write++] = vertex;
            }
        }
    }
    vid_mesh_commit(geometry);
    vid_mesh_static(geometry);
    return geometry;
}

static sint32 hd_draw_sky_mode_four_rings(const HD_UI_BATCH *source, float data[HD_DRAW_VECTORS][4], const MATRIXF *view, float phase, sint32 stencil)
{
    if (!hd_mission.sky_mode_four.rings)
        hd_mission.sky_mode_four.rings = hd_create_sky_rings();
    VID_GEOMETRY *geometry = hd_mission.sky_mode_four.rings;
    if (!geometry)
        return 0;
    const uint32 ticks = hd_mission.sky_tunnel.ticks;
    const float time = (float)(ticks & 127u) - (1.0f - phase) * hd_mission.sky_tunnel.rewind / 128.0f;
    const float focal = 128.0f + (1.0f + cosf(time * 32.0f * RAD12)) * 64.0f;
    const float end = 12288.0f - (float)((ticks << 7u) & 1023u) + (1.0f - phase) * hd_mission.sky_tunnel.rewind;
    const float view_focal = (float)hd_mission.projection.distance;
    data[3][0] = focal;
    data[3][1] = focal * 0.5f;
    data[3][2] = end;
    for (uint32 i = 0; i < 3; ++i)
        memcpy(data[6 + i], view->m[i], sizeof(view->m[i]));
    data[4][2] = -20000.0f / (view_focal * 65536.0f);
    data[4][3] = 2.0f;
    data[5][0] = focal * 65536.0f;
    HD_UI_BATCH batch = *source;
    batch.count = HD_SKY_RING_VERTICES;
    batch.textured = 1;
    return hd_ui_submit(geometry, &batch, data, 0, stencil);
}

static void hd_emit_sky_slice(VID_VERTEX2D *vertices, uint32 *count, VECTORF a, VECTORF b, float focal, const float center[2])
{
    const float near = focal * 0.5f;
    if (a.vz < near && b.vz < near)
        return;
    if (a.vz < near || b.vz < near)
    {
        VECTORF *from = a.vz < near ? &a : &b;
        const VECTORF to = from == &a ? b : a;
        const float phase = (near - from->vz) / (to.vz - from->vz);
        from->vx += (to.vx - from->vx) * phase;
        from->vy += (to.vy - from->vy) * phase;
        from->vz = near;
    }
    const float x[2] = {center[0] + focal * a.vx / a.vz, center[0] + focal * b.vx / b.vz};
    const float y[2] = {center[1] + focal * a.vy / a.vz, center[1] + focal * b.vy / b.vz};
    const float dx = x[1] - x[0], dy = y[1] - y[0];
    const float length = sqrtf(dx * dx + dy * dy);
    if (length < 0.001f)
        return;
    const float brightness[2] = {
        fminf(1.0f, fmaxf(0.0f, (20000.0f / a.vz - 1.0f) / 9.0f)),
        fminf(1.0f, fmaxf(0.0f, (20000.0f / b.vz - 1.0f) / 9.0f)),
    };
    if (brightness[0] == 0.0f && brightness[1] == 0.0f)
        return;
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    for (uint32 i = 0; i < 6; ++i)
    {
        const uint32 end = order[i] & 1u;
        const float side = (order[i] & 2u ? 0.5f : -0.5f) / length;
        const float light = brightness[end];
        vertices[(*count)++] = (VID_VERTEX2D){.pos = {x[end] - dy * side, y[end] + dx * side},
            .color = {(uint8)(32.0f * light), (uint8)(80.0f * light), (uint8)(192.0f * light), 255},
            .tex = {0, 0, GPU_DRAW_BLEND}};
    }
}

static sint32 hd_draw_sky_mode_four_slices(const HD_UI_BATCH *source, float data[HD_DRAW_VECTORS][4], const MATRIXF *view, float phase, sint32 stencil)
{
    enum { CAPACITY = HD_SKY_SLICE_GROUPS * HD_SKY_SLICE_WINDOW * HD_SKY_SLICE_POINTS * 12 };
    if (!hd_mission.sky_mode_four.slices)
        hd_mission.sky_mode_four.slices = vid_mesh_create_2d(CAPACITY);
    VID_GEOMETRY *geometry = hd_mission.sky_mode_four.slices;
    if (!geometry)
        return 0;
    const float focal = (float)hd_mission.sky_slices.focal;
    if (focal <= 0.0f)
        return 1;
    const float period[3] = {1024.0f, 2048.0f, 1024.0f};
    float origin[3];
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        const uint32 first = hd_mission.camera[0].position[axis], last = hd_mission.camera[1].position[axis];
        const float position = -((float)(sint32)first + phase * (float)(sint32)(last - first)) / 2048.0f;
        origin[axis] = position - floorf(position / period[axis]) * period[axis];
    }
    origin[1] -= 5324.0f;
    const sint32 first = (sint32)fmaxf(0.0f, 4.0f - floorf(view->m[2][2] * 4.0f));
    const sint32 last = (sint32)fminf(HD_SKY_SLICE_STEPS, first + HD_SKY_SLICE_WINDOW);
    const float center[2] = {data[18][0], data[18][1]};
    uint32 count = 0;
    VID_VERTEX2D *vertices = vid_mesh_data_2d(geometry);
    for (uint32 group = 0; group < HD_SKY_SLICE_GROUPS; ++group)
    {
        VECTORF points[HD_SKY_SLICE_WINDOW][HD_SKY_SLICE_POINTS];
        for (sint32 slice = first; slice < last; ++slice)
        {
            const float z = origin[2] + 8192.0f - slice * 1024.0f;
            const float factor = 1.0f - fabsf(z) * (15.0f / 131072.0f);
            for (uint32 column = 0; column < HD_SKY_SLICE_POINTS; ++column)
            {
                const VECTORF p = {(origin[0] - 8192.0f + column * 1024.0f) * factor, (origin[1] + group * 2048.0f) * factor, z};
                ApplyMatrixf(view, &p, &points[slice - first][column]);
            }
        }
        for (sint32 slice = 0; slice < last - first; ++slice)
            for (uint32 column = 0; column < HD_SKY_SLICE_POINTS; ++column)
            {
                const VECTORF p = points[slice][column];
                if (column + 1u < HD_SKY_SLICE_POINTS)
                    hd_emit_sky_slice(vertices, &count, p, points[slice][column + 1u], focal, center);
                if (slice + 1 < last - first)
                    hd_emit_sky_slice(vertices, &count, p, points[slice + 1][column], focal, center);
            }
    }
    if (!count)
        return 1;
    vid_mesh_commit_range(geometry, 0, count);
    HD_UI_BATCH batch = *source;
    batch.count = count;
    batch.blend = 2;
    return hd_ui_submit(geometry, &batch, data, batch.blend, stencil);
}

static sint32 hd_draw_sky_mode_four(const HD_UI_BATCH *source, const float draw[HD_DRAW_VECTORS][4], float phase, float margin, sint32 stencil)
{
    MATRIXF view;
    hd_effect_view(phase, &view);
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, draw, sizeof(data));
    data[0][0] = -margin;
    data[0][1] = 0.0f;
    data[0][2] = hd_sky_frame.source.w + margin;
    data[0][3] = (float)hd_sky_frame.source.h;
    data[1][2] = -1.0f / data[18][2];
    return hd_draw_sky_mode_four_rings(source, data, &view, phase, stencil) &&
        hd_draw_sky_mode_four_slices(source, data, &view, phase, stencil);
}

static sint32 hd_draw_native_sky_dome(const HD_UI_BATCH *source, const float draw[HD_DRAW_VECTORS][4], float phase, sint32 stencil)
{
    if (!hd_mission.dome_count)
        return 1;
    if (!hd_mission.dome_geometry)
        hd_mission.dome_geometry = vid_mesh_create_2d((HD_SKY_DOME_LEVELS + 2) * HD_SKY_DOME_SEGMENTS * 6u);
    VID_GEOMETRY *geometry = hd_mission.dome_geometry;
    if (!geometry)
        return 0;
    static const uint8 order[] = {0, 1, 2, 2, 1, 3};
    VID_VERTEX2D *vertices = vid_mesh_data_2d(geometry);
    uint32 written = 0;
    for (uint32 i = 0; i < hd_mission.dome_count; ++i)
    {
        const HD_SKY_DOME_FACE *face = &hd_mission.dome_faces[i];
        const sint32 textured = face->page != 0;
        GpuDrawPrimitive material = {.page = face->page, .clut = face->clut,
            .count = face->count, .flags = textured ? GPU_DRAW_TEXTURE : 0};
        for (uint32 j = 0; textured && j < face->count; ++j)
        {
            material.vertex[j].u = face->uv[j] & 255u;
            material.vertex[j].v = face->uv[j] >> 8u;
        }
        uint16 region[2] = {0};
        const uint16 sampling = textured ? hd_surface_sampling(&material, region, HD_SAMPLE_SKY) : 0;
        const uint32 count = face->count == 3 ? 3 : 6;
        for (uint32 j = 0; j < count; ++j)
        {
            const uint32 corner = order[j], color = face->colors[corner];
            const SVECTOR *p = &face->points[corner];
            vertices[written++] = (VID_VERTEX2D){.pos = {0, 0, p->vx, p->vy}, .alpha = p->vz,
                .uv = {(float)material.vertex[corner].u, (float)material.vertex[corner].v},
                .color = {(uint8)color, (uint8)(color >> 8u), (uint8)(color >> 16u), 255},
                .rect = {region[0], region[1]},
                .tex = {face->page, face->clut, (uint16)(material.flags | sampling | (face->blend ? GPU_DRAW_BLEND : 0)), 16}};
        }
    }
    vid_mesh_commit_range(geometry, 0, written);
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, draw, sizeof(data));
    MATRIXF view;
    hd_effect_view(phase, &view);
    MulMatrixf(&view, &hd_mission.sky_dome_basis);
    for (uint32 i = 0; i < 3; ++i)
        memcpy(data[6 + i], view.m[i], sizeof(view.m[i]));
    data[1][2] = -1.0f / data[18][2];
    data[3][0] = (float)hd_mission.sky_dome_focal;
    data[3][1] = data[3][0] * 0.5f;
    data[3][2] = 0.0f;
    HD_UI_BATCH batch = *source;
    for (uint32 i = 0; i < hd_mission.dome_count;)
    {
        const HD_SKY_DOME_FACE *face = &hd_mission.dome_faces[i];
        batch.blend = face->blend;
        batch.textured = face->page != 0;
        batch.count = 0;
        do
        {
            batch.count += hd_mission.dome_faces[i].count == 3 ? 3 : 6;
            ++i;
        } while (i < hd_mission.dome_count && hd_mission.dome_faces[i].blend == batch.blend &&
            (hd_mission.dome_faces[i].page != 0) == batch.textured);
        if (!hd_ui_submit(geometry, &batch, data, batch.blend, stencil))
            return 0;
        batch.first += batch.count;
    }
    return 1;
}

static sint32 hd_ui_draw_frame(VID_RECT viewport, sint32 original_aspect, float phase)
{
    if (hd_ui_frame->capturing || !hd_ui_frame->valid)
        return -1;
    const sint32 flare = hd_ui_frame->hud ? hd_draw_foreground_flare(viewport, phase) : 0;
    const sint32 sky = hd_ui_frame == &hd_sky_frame;
    if (flare < 0 || (!hd_ui_frame->count && !sky))
        return flare;
    sint32 stencil = vid_mask_available();
    if (viewport.w <= 0 || viewport.h <= 0 || !hd_ui_prepare(stencil || hd_ui_frame->mask_check))
        return -1;
    float data[HD_DRAW_VECTORS][4] = {0};
    if (hd_ui_frame->hud && hd_mission.view_continuous && !(game_runtime.flags & 0x20000000))
        data[13][3] = 1.0f - phase;
    data[18][0] = hd_ui_frame->source.w * 0.5f;
    data[18][1] = hd_ui_frame->source.h * 0.5f;
    if (hd_ui_frame == &hd_sky_frame && hd_mission.horizon.seen)
    {
        hd_horizon_motion(phase, data);
        data[3][3] = hd_mission.horizon.previous ? 1.0f - phase : 0.0f;
    }
    if (hd_ui_frame == &hd_sky_frame && !hd_mission.horizon.seen && (hd_mission.sky_tunnel.count || hd_mission.sky_geometry_count))
    {
        MATRIXF view;
        hd_effect_view(phase, &view);
        if (hd_mission.sky_dome_focal)
        {
            MulMatrixf(&view, &hd_mission.sky_dome_basis);
        }
        for (uint32 row = 0; row < 3; ++row)
        {
            memcpy(data[6 + row], view.m[row], sizeof(view.m[row]));
            float origin = (float)hd_mission.sky_slices.origin[row];
            data[6 + row][3] = origin + (1.0f - phase) * (float)hd_mission.sky_slices.rewind[row];
        }
        float focal = (float)hd_mission.sky_dome_focal;
        float previous = focal;
        if (!hd_mission.sky_dome_focal)
        {
            focal = (float)hd_mission.sky_tunnel.focal;
            previous = (float)hd_mission.sky_tunnel.previous_focal;
            data[3][2] = (1.0f - phase) * (float)hd_mission.sky_tunnel.rewind;
        }
        data[3][0] = previous + phase * (focal - previous);
        data[12][0] = (float)hd_mission.sky_slices.focal;
    }
    float scale = (float)viewport.h / hd_ui_frame->source.h;
    if (!sky)
        scale = fminf((float)viewport.w / hd_ui_frame->source.w, scale);
    float x_scale = original_aspect ? 1.0f / hd_ui_frame->source.w : scale / (float)viewport.w;
    float y_scale = original_aspect ? 1.0f / hd_ui_frame->source.h : scale / (float)viewport.h;
    data[1][0] = 2.0f * x_scale;
    data[1][1] = -2.0f * y_scale;
    float half_width = hd_ui_frame->source.w * x_scale;
    data[1][3] = hd_ui_frame->source.h * y_scale;
    data[2][0] = x_scale;
    data[2][1] = y_scale;
    data[2][2] = 0.5f * (1.0f - half_width);
    data[2][3] = 0.5f * (1.0f - data[1][3]);
    HD_RENDERER *renderer = hd_mission.renderer;
    hd_sync_vram(renderer);
    vid_viewport(viewport);
    if (!stencil && hd_ui_frame->mask_check && !vid_clear_depth())
        return -1;
    const float sky_margin = sky ? (1.0f / x_scale - hd_ui_frame->source.w) * 0.5f : 0.0f;
    const sint32 horizon = sky ? hd_draw_horizon(0.5f / x_scale, 0.5f / y_scale, phase, stencil) : 0;
    if (horizon < 0)
        return -1;
    data[18][2] = 1.0f / half_width;
    data[18][3] = (float)horizon;
    for (uint32 i = 0; i < hd_ui_frame->batches; ++i)
    {
        const HD_UI_BATCH *batch = &hd_ui_frame->batch[i];
        if (batch->sky_source)
        {
            const sint32 ok = batch->sky_source == 1 ? hd_draw_native_sky_noise(batch, data, phase, sky_margin, stencil)
                : batch->sky_source == 2 ? hd_draw_sky_mode_four(batch, data, phase, sky_margin, stencil)
                : hd_draw_native_sky_dome(batch, data, phase, stencil);
            if (!ok)
                return -1;
            continue;
        }
        if (batch->tunnel)
        {
            const HD_UI_FRAME *frame = hd_ui_frame;
            const float near_plane = 125.0f, far_plane = 65535.0f;
            const float scroll = frame->tunnel_scroll[0] + phase * (frame->tunnel_scroll[1] - frame->tunnel_scroll[0]);
            const float first = frame->tunnel_visible[0][0] + phase * (frame->tunnel_visible[1][0] - frame->tunnel_visible[0][0]);
            const float last = frame->tunnel_visible[0][1] + phase * (frame->tunnel_visible[1][1] - frame->tunnel_visible[0][1]);
            const float tunnel[4][4] = {
                {data[1][0], data[1][1], 160.0f * data[1][0] - half_width, 240.0f * data[1][1] + data[1][3]},
                {(far_plane + near_plane) / (far_plane - near_plane), -2.0f * near_plane * far_plane / (far_plane - near_plane), first, last},
                {frame->tunnel_fog[0] / 255.0f, frame->tunnel_fog[1] / 255.0f, frame->tunnel_fog[2] / 255.0f, scroll},
                {phase, 250.0f, -11184.0f, 22368256.0f},
            };
            if (!vid_clear_depth())
                return -1;
            vid_pass(frame->tunnel_material);
            vid_uniforms(tunnel[0], 4);
            if (!vid_submit(hd_menu_tunnel.geometry, NULL, frame->tunnel_first, frame->tunnel_count - frame->tunnel_first) || !vid_clear_depth())
                return -1;
            continue;
        }
        if (batch->copy_page)
        {
            if (batch->copy_page & HD_UI_COPY_OUT)
            {
                if (hd_ui_copy_target && !vid_capture_target(hd_ui_copy_target))
                    return -1;
            }
            else
            {
                uint32 page = batch->copy_page - 1u;
                if (!hd_ui_queue_history(page, viewport, stencil))
                    return -1;
            }
            continue;
        }
        for (uint32 edge = 0; edge < 4; ++edge)
            data[0][edge] = (float)batch->clip[edge];
        const float wide_margin = batch->wide_clip ? (1.0f / x_scale - hd_ui_frame->source.w) * 0.5f : sky_margin;
        if (wide_margin > 0.0f)
        {
            if (batch->clip[0] == 0)
                data[0][0] -= wide_margin;
            if (batch->clip[2] == hd_ui_frame->source.w)
                data[0][2] += wide_margin;
        }
        const float anchor = batch->anchor == HD_HUD_ANCHOR_BRIDGE ? 0.0f : (float)batch->anchor;
        data[1][2] = -half_width + anchor * (1.0f - half_width);
        data[4][0] = (float)batch->window;
        if ((!batch->blend || batch->textured) && !hd_ui_submit(hd_ui_frame->geometry, batch, data, 0, stencil))
            return -1;
        if (batch->blend && !hd_ui_submit(hd_ui_frame->geometry, batch, data, batch->blend, stencil))
            return -1;
    }
    return (sint32)hd_ui_frame->batches + flare + horizon;
}

sint32 hd_ui_draw(VID_RECT viewport)
{
    return hd_ui_draw_frame(viewport, 0, (hd_ui_frame->tunnel_submitted || hd_ui_frame->hud) ? hd_ui_phase : 1.0f);
}

void hd_ui_invalidate(void)
{
    hd_ui_capture_end();
    hd_ui_display_valid = 0;
    hd_ui_frames[0].valid = hd_ui_frames[1].valid = 0;
    for (uint32 page = 0; page < HD_UI_PAGE_COUNT; ++page)
        hd_ui_pages[page].valid = 0;
    hd_ui_tall_owns = 0;
    hd_ui_black_bands = 0;
    hd_ui_strip_valid = 0;
}

sint32 hd_ui_clear_display(PSX_RECT *area, uint8 level)
{
    sint32 result = ClearImage(area, level, level, level);
    if (result < 0 || level >= 8 || area->x)
        return result;
    /* 24-bit movie clears also cover the full 320-word frontend banks */
    if (area->h == 240 && (area->w == 320 || area->w == 480))
    {
        if (area->y == 0)
            hd_ui_black_bands |= hd_ui_page_bands[0];
        else if (area->y == 256)
            hd_ui_black_bands |= hd_ui_page_bands[1];
    }
    else if (area->w != 320)
        return result;
    else if (!area->y && (area->h == 480 || area->h == 496))
    {
        hd_ui_black_bands |= hd_ui_page_bands[HD_UI_TALL_PAGE];
        if (area->h == 496)
            hd_ui_black_bands |= HD_UI_TAIL;
        hd_ui_strip_valid = 0;
    }
    else if (area->y == 240 && area->h == 16)
    {
        hd_ui_black_bands |= HD_UI_STRIP;
        hd_ui_strip_valid = 0;
    }
    return result;
}

static sint32 hd_ui_prepare_display_strip(void)
{
    if (!hd_ui_start())
        return 0;
    if (!hd_ui_strip_image)
        hd_ui_strip_image = vid_target_create_masked();
    if (!hd_ui_strip_geometry)
    {
        hd_ui_strip_geometry = vid_mesh_create_2d(12);
        if (!hd_ui_strip_geometry)
            return 0;
        static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
        VID_VERTEX2D *vertices = vid_mesh_data_2d(hd_ui_strip_geometry);
        for (uint32 part = 0; part < 2; ++part)
            for (uint32 i = 0; i < 6; ++i)
            {
                VID_VERTEX2D *vertex = &vertices[part * 6 + i];
                float u = (order[i] & 1u) ? (part ? 64.0f : 256.0f) : 0.0f;
                float y = (order[i] & 2u) ? 16.0f : 0.0f;
                *vertex = (VID_VERTEX2D){0};
                vertex->pos[0] = part * 256.0f + u;
                vertex->pos[1] = y;
                vertex->uv[0] = u;
                vertex->uv[1] = 240.0f + y;
                vertex->tex[0] = (uint16)(0x100u | part * 4u);
                vertex->tex[2] = GPU_DRAW_TEXTURE | GPU_DRAW_RAW;
            }
        vid_mesh_commit(hd_ui_strip_geometry);
        vid_mesh_static(hd_ui_strip_geometry);
    }
    return hd_ui_strip_image != NULL;
}

sint32 hd_ui_restore_display_strip(PSX_RECT *area, uint32 *pixels)
{
    sint32 result = LoadImagePSX(area, pixels);
    if (result < 0 || area->x || area->y != 240 || area->w != 320 || area->h != 16)
        return result;
    hd_ui_black_bands |= HD_UI_STRIP;
    hd_ui_strip_valid = 0;
    if (!hd_ui_prepare_display_strip() || !vid_begin(0, 0, 0))
        return result;
    if (!vid_target_select_offscreen_size(hd_ui_strip_image, 320, 16))
    {
        vid_cancel();
        return result;
    }
    HD_RENDERER *renderer = hd_mission.renderer;
    hd_sync_vram(renderer);
    vid_viewport((VID_RECT){0, 0, 320, 16});
    float data[HD_DRAW_VECTORS][4] = {{0, 0, 320, 16}, {2.0f / 320.0f, -2.0f / 16.0f, -1.0f, 1.0f}};
    for (uint32 mask = 0; mask < 2; ++mask)
    {
        data[5][3] = (float)(1 + mask);
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        vid_pass(renderer->ui_mask[mask][0]);
        if (!vid_submit(hd_ui_strip_geometry, NULL, 0, 12))
        {
            vid_cancel();
            return result;
        }
    }
    if (vid_end())
    {
        hd_ui_strip_valid = 1;
        hd_ui_black_bands &= ~HD_UI_STRIP;
    }
    return result;
}

void hd_ui_record_display(void)
{
    hd_ui_display_valid = gpu_get_display_env(&hd_ui_display);
}

void hd_present_clear(void)
{
    if (vid_begin(0.0f, 0.0f, 0.0f))
        vid_end();
}

sint32 hd_ui_blit_page(const PSX_RECT *rect, VID_RECT viewport)
{
    sint32 page = hd_ui_page_index(rect);
    if (page < 0 || !hd_ui_history_ready(page))
        return 0;
    return hd_ui_queue_history(page, viewport, vid_mask_available());
}

static sint32 hd_ui_present_frame(HD_UI_FRAME *frame, VID_RECT viewport, float phase)
{
    if (!vid_begin(frame->clear[0] / 255.0f, frame->clear[1] / 255.0f, frame->clear[2] / 255.0f))
        return 0;
    HD_UI_FRAME *prior = hd_ui_frame;
    hd_ui_frame = frame;
    sint32 ready = !frame->tunnel_submitted || vid_target_select(hd_mission.target);
    if (ready && frame->tunnel_has_background)
    {
        vid_viewport(viewport);
        ready = vid_blit_target(frame->tunnel_background, 1);
    }
    sint32 submitted = ready ? hd_ui_draw_frame(viewport, 1, phase) : -1;
    hd_ui_frame = prior;
    if (submitted >= 0)
        return vid_end();
    vid_cancel();
    return 0;
}

sint32 hd_ui_present(void)
{
    if (!hd_ui_display_valid || hd_ui_display.isrgb24)
        return 0;
    const PSX_RECT *display = &hd_ui_display.disp;
    sint32 width, height;
    vid_resize(&width, &height);
    VID_RECT viewport = vid_best_fit(width, height);
    if (viewport.w <= 0 || viewport.h <= 0)
        return 0;
    const uint32 latest = (uint32)(hd_ui_frame - hd_ui_frames);
    HD_UI_FRAME *matching = NULL;
    for (uint32 offset = 0; offset < 2; ++offset)
    {
        HD_UI_FRAME *frame = &hd_ui_frames[latest ^ offset];
        const PSX_RECT *draw = &frame->source;
        if (frame->valid && !frame->hud && draw->x == display->x && draw->y == display->y && draw->w == display->w && draw->h == display->h)
        {
            matching = frame;
            break;
        }
    }
    if (matching && matching->tunnel_submitted && !matching->copy_destination)
        return hd_ui_present_frame(matching, viewport, hd_menu_tunnel.reseeded ? 1.0f : hd_ui_phase);
    sint32 page = hd_ui_page_index(display);
    if (page >= 0 && hd_ui_history_ready(page))
    {
        if (!vid_begin(0, 0, 0))
            return 0;
        if (hd_ui_blit_page(display, viewport))
            return vid_end();
        vid_cancel();
        return 0;
    }
    return matching && hd_ui_present_frame(matching, viewport, 1.0f);
}

void hd_mission_forget(uint32 slot)
{
    if (slot < HD_MISSION_OBJECT_CAPACITY)
    {
        hd_mission.objects[slot].continuous = 0;
        for (uint32 i = 0; i < HD_MESH_EFFECTS_PER_OBJECT; ++i)
            hd_mission.mesh_effects[slot][i].seen = 0;
    }
    if (slot < MISSION_ACTOR_COUNT)
    {
        hd_mission.aircraft[slot].continuous = 0;
        if (hd_mission.halo.slot == slot)
            hd_mission.halo.continuous = 0;
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
                hd_mission.engines[slot][emitter][j].continuous = 0;
        }
    }
}

void hd_mission_begin_step(void)
{
    hd_menu_tunnel.pending = 0;
    hd_software_clear_expected = 0;
    hd_mission.depth_palette.requested = 0;
    hd_mission.depth_palette.force_mask = 0;
    hd_mission.depth_palette.count = 0;
    if (!hd_mission.capture_enabled)
        return;
    hd_mission.terrain_fog.copying = 0;
    hd_mission.terrain_fog.ready = 0;
    hd_mission.shadow_ready = 0;
    ++hd_mission.renderer->mip_epoch;
    hd_mission.renderer->unfogged_palette = NULL;
    if (hd_mission.terrain_fog.available)
    {
        memcpy(hd_mission.terrain_fog.current, hd_mission.terrain_fog.base, sizeof(hd_mission.terrain_fog.base));
        memset(hd_mission.terrain_fog.animated, 0, sizeof(hd_mission.terrain_fog.animated));
    }
    hd_mission.renderer->depth_palette_ready = 0;
    hd_mission.renderer->depth_mask = 0;
    for (uint32 i = 0; i < HD_MISSION_OBJECT_CAPACITY; ++i)
        hd_mission.objects[i].seen = 0;
    for (uint32 i = 0; i < MISSION_ACTOR_COUNT; ++i)
        hd_mission.aircraft[i].seen = 0;
    hd_mission.terrain_count = 0;
    hd_mission.object_count = hd_mission.sprite_count = 0;
    hd_mission.mesh_effect_count = hd_mission.mesh_billboard_count = 0;
    hd_mission.mesh_effect_bytes = 0;
    hd_mission.mesh_effect_observed = 0;
    ++hd_mission.mesh_effect_step;
    hd_mission.aircraft_count = 0;
    hd_mission.far_terrain_seen = 0;
    hd_mission.particle_count = 0;
    hd_mission.particle_bytes = 0;
    hd_mission.trail_count = 0;
    hd_mission.trail_bytes = 0;
    hd_mission.engine_count = 0;
    hd_mission.heat_count = 0;
    for (uint32 slot = 0; slot < MISSION_ACTOR_COUNT; ++slot)
    {
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 i = 0; i < HD_HEAT_SEGMENTS; ++i)
                hd_mission.heat[slot][emitter][i].seen = 0;
        }
    }
    hd_mission.halo.bytes = 0;
    hd_mission.drift_count = hd_mission.drift_primitives = 0;
    hd_mission.drift_bytes = 0;
    for (uint32 i = 0; i < HD_DRIFT_SLOTS; ++i)
        hd_mission.drift[i].packet = NULL;
    hd_mission.radial_count = hd_mission.radial_sectors = 0;
    hd_mission.render_bytes = 0;
    hd_mission.render_mesh_count = 0;
    hd_mission.segment_count = 0;
    hd_mission.cockpit_effect.bytes = hd_mission.scene_halo.bytes = 0;
    hd_mission.cockpit_effect.count = 0;
    hd_mission.cockpit_effect.previous_mask = hd_mission.cockpit_effect.pose_mask;
    hd_mission.cockpit_effect.pose_mask = 0;
    hd_mission.scene_halo.color = 0;
    hd_mission.flare.flags = 0;
    hd_mission.flare_bytes = 0;
    hd_mission.local_quad_count = hd_mission.local_source_count = 0;
    hd_mission.local_quad_bytes = 0;
    for (uint32 i = 0; i < HD_LOCAL_QUAD_CAPACITY; ++i)
        hd_mission.local_quads[i].halves = 0;
    hd_mission.detail_line_count = 0;
    hd_mission.detail_line_packets = NULL;
    hd_mission.detail_tint_packet = NULL;
    for (uint32 i = 0; i < HD_DETAIL_LINE_CAPACITY; ++i)
        hd_mission.detail_lines[i].observed = 0;
    for (uint32 i = 0; i < EFFECT_RENDER_CAPACITY; ++i)
    {
        hd_mission.radial[i].packet = NULL;
        hd_mission.render_mesh[i].seen = 0;
    }
    for (uint32 i = 0; i < EFFECT_SEGMENT_CAPACITY; ++i)
        for (uint32 layer = 0; layer < HD_SEGMENT_LAYERS; ++layer)
            hd_mission.segments[i].layer[layer].seen = 0;
    for (uint32 i = 0; i < MISSION_ACTOR_COUNT; ++i)
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
            {
                HD_ENGINE_FACE *face = &hd_mission.engines[i][emitter][j];
                face->packet = NULL;
                face->surface.observed = 0;
                face->seen = 0;
            }
        }
    for (uint32 i = 0; i < PARTICLE_CAPACITY; ++i)
    {
        hd_mission.particles[i].seen = 0;
    }
    hd_mission.hud_first = NULL;
    hd_mission.shake_bar_bytes = 0;
    hd_mission.sky_packets = NULL;
    hd_mission.sky_bytes = 0;
    hd_mission.feedback_packets = NULL;
    hd_mission.feedback_bytes = 0;
    hd_mission.screen_feedback_packets = NULL;
    hd_mission.screen_feedback_bytes = 0;
    hd_mission.screen_feedback_active = 0;
    hd_mission.screen_packet_count = 0;
    hd_mission.sky_tunnel.count = 0;
    hd_mission.sky_geometry_count = 0;
    hd_mission.sky_panorama = 0;
    hd_mission.panorama.active = 0;
    hd_mission.horizon.previous = hd_mission.horizon.published;
    hd_mission.horizon.seen = hd_mission.horizon.row_count = 0;
    hd_mission.sky_noise.bank ^= 1;
    hd_mission.sky_noise.interpolate = hd_mission.sky_noise.continuous;
    hd_mission.sky_noise.count = 0;
    hd_mission.sky_noise.anchor = NULL;
    hd_mission.sky_mode_four.first = NULL;
    hd_mission.sky_mode_four.bytes = 0;
    hd_mission.sky_mode_four.seen = 0;
    hd_mission.dome_count = 0;
    hd_mission.sky_noise.frame[hd_mission.sky_noise.bank].point_count = 0;
    hd_mission.sky_dome_focal = hd_mission.sky_slices.focal = 0;
    hd_sky_frame.valid = 0;
    hd_mission.view_seen = 0;
    hd_hud.bank ^= 1u;
    hd_hud.used = 0;
    hd_hud.anchor_count = 0;
    memset(hd_hud.points[hd_hud.bank], 0, sizeof(hd_hud.points[0]));
    hd_mission.step_open = 1;
}

void hd_mission_begin_sky_tunnel(uint32 ticks, uint32 focal)
{
    if (!hd_mission.step_open)
        return;
    uint32 elapsed = ticks - hd_mission.sky_tunnel.ticks;
    sint32 continuous = hd_mission.sky_tunnel.continuous && elapsed <= 1;
    hd_mission.sky_tunnel.previous_focal = continuous ? hd_mission.sky_tunnel.focal : focal;
    /* the repeating lattice advances across the row wrap */
    hd_mission.sky_tunnel.rewind = continuous ? elapsed * 128u : 0;
    hd_mission.sky_tunnel.ticks = ticks;
    hd_mission.sky_tunnel.focal = focal;
}

void hd_mission_capture_sky_ring(uint32 packet, uint32 radial_a, uint32 radial_b, sint16 distance)
{
    uint32 index = hd_mission.sky_tunnel.count;
    if (!hd_mission.step_open || index >= HD_SKY_TUNNEL_ROWS * HD_SKY_TUNNEL_POINTS)
        return;
    if (!index)
    {
        hd_mission.sky_tunnel.first = mission_native_packet_span(packet, sizeof(POLY_GT4));
        if (!hd_mission.sky_tunnel.first)
            return;
    }
    hd_mission.sky_tunnel.quads[index].radial[0] = radial_a;
    hd_mission.sky_tunnel.quads[index].radial[1] = radial_b;
    hd_mission.sky_tunnel.quads[index].distance = distance;
    hd_mission.sky_tunnel.count = index + 1;
}

void hd_mission_capture_sky_mode_four(uint32 first, uint32 end)
{
    if (!hd_mission.step_open || end <= first)
        return;
    hd_mission.sky_mode_four.first = mission_native_packet_span(first, end - first);
    hd_mission.sky_mode_four.bytes = hd_mission.sky_mode_four.first ? end - first : 0;
    hd_mission.sky_mode_four.seen = 0;
    hd_mission.sky_mode_four.part = HD_SKY_MODE_FOUR_SOURCE;
}

void hd_mission_set_sky_dome_range(uint32 first, uint32 end)
{
    hd_mission_capture_sky_mode_four(first, end);
    hd_mission.sky_mode_four.part = HD_SKY_DOME_SOURCE;
}

void hd_mission_capture_sky_dome_face(const SVECTOR *points, const uint32 *colors, const uint16 *uv, uint32 count, uint16 page, uint16 clut, uint8 blend)
{
    if (!hd_mission.step_open || hd_mission.dome_count >= sizeof(hd_mission.dome_faces) / sizeof(hd_mission.dome_faces[0]))
        return;
    HD_SKY_DOME_FACE *face = &hd_mission.dome_faces[hd_mission.dome_count++];
    memcpy(face->points, points, count * sizeof(*points));
    memcpy(face->colors, colors, count * sizeof(*colors));
    if (uv)
        memcpy(face->uv, uv, count * sizeof(*uv));
    face->count = (uint8)count;
    face->page = page;
    face->clut = clut;
    face->blend = blend;
}
static HD_SKY_PACKET *hd_sky_capture_packet(uint32 packet, uint32 kind)
{
    if (!hd_mission.step_open || hd_mission.sky_geometry_count >= HD_SKY_PACKET_CAPACITY)
        return NULL;
    const void *source = mission_native_packet_span(packet, sizeof(P_TAG));
    if (!source)
        return NULL;
    HD_SKY_PACKET *capture = &hd_mission.sky_geometry[hd_mission.sky_geometry_count++];
    capture->packet = source;
    capture->kind = kind;
    return capture;
}

void hd_mission_begin_horizon(const uint16 angles[3], uint16 focal, uint32 mode)
{
    if (!hd_mission.step_open)
        return;
    MATRIXF view;
    IdentityMatrixf(&view);
    RotMatrixXf(-(float)(angles[0] & 0x3FFFu) * (RAD12 / 4.0f), &view);
    RotMatrixZf(-(float)(angles[2] & 0x3FFFu) * (RAD12 / 4.0f), &view);
    if (hd_mission.horizon.mode != mode || hd_mission.horizon.focal != focal)
        hd_mission.horizon.previous = 0;
    hd_mission.horizon.rotation[0] = hd_mission.horizon.rotation[1];
    MatrixQuatf(&view, &hd_mission.horizon.rotation[1]);
    hd_mission.horizon.mode = mode;
    hd_mission.horizon.focal = focal;
}

void hd_mission_capture_horizon_bands(uint32 rows, uint32 bands, uint32 gradients, const uint32 *colors)
{
    if (!hd_mission.step_open || rows > HD_SKY_HORIZON_ROWS)
        return;
    hd_mission.horizon.row_count = rows;
    hd_mission.horizon.bands = bands;
    hd_mission.horizon.gradients = gradients;
    memcpy(hd_mission.horizon.colors, colors, (rows + 1u) * sizeof(*colors));
}

void hd_mission_capture_horizon_row(uint32 row, const SVECTOR ends[2])
{
    if (!hd_mission.step_open || row >= HD_SKY_HORIZON_ROWS)
        return;
    SVECTOR *latest = hd_mission.horizon.rows[1][row];
    memcpy(hd_mission.horizon.rows[0][row], latest, sizeof(hd_mission.horizon.rows[0][row]));
    memcpy(latest, ends, sizeof(hd_mission.horizon.rows[1][row]));
    hd_mission.horizon.seen |= 1u << row;
}

void hd_mission_capture_horizon_packet(uint32 packet, const uint8 endpoints[4])
{
    HD_SKY_PACKET *capture = hd_sky_capture_packet(packet, HD_SKY_HORIZON);
    if (capture)
        memcpy(capture->source.row_endpoint, endpoints, sizeof(capture->source.row_endpoint));
}

void hd_mission_capture_panorama_source(sint32 height, uint32 color, sint32 wide)
{
    if (!hd_mission.step_open)
        return;
    hd_mission.panorama.active = 1;
    hd_mission.panorama.height = height;
    hd_mission.panorama.wide = wide;
    hd_mission.panorama.color = color;
}

void hd_mission_capture_sky_panorama(uint32 packet, const SVECTOR corners[4])
{
    HD_SKY_PACKET *capture = hd_sky_capture_packet(packet, HD_SKY_PANORAMA);
    if (capture)
    {
        memcpy(capture->source.corners, corners, sizeof(capture->source.corners));
        hd_mission.sky_panorama = 1;
    }
}

void hd_mission_begin_sky_noise(uint32 packet, sint32 x, sint32 y, sint32 z, float attenuation)
{
    if (!hd_mission.step_open)
        return;
    hd_mission.sky_noise.anchor = mission_native_packet_span(packet, sizeof(uint32));
    hd_mission.sky_noise.anchor_seen = 0;
    HD_SKY_NOISE_FRAME *frame = &hd_mission.sky_noise.frame[hd_mission.sky_noise.bank];
    frame->base[0] = x;
    frame->base[1] = y;
    frame->base[2] = z;
    frame->attenuation = fminf(1.0f, fmaxf(0.0f, attenuation));
}

void hd_mission_capture_sky_noise_point(uint32 index, const SVECTOR *point)
{
    if (!hd_mission.sky_noise.anchor || index >= HD_SKY_NOISE_POINTS)
        return;
    HD_SKY_NOISE_FRAME *frame = &hd_mission.sky_noise.frame[hd_mission.sky_noise.bank];
    frame->points[index] = *point;
    frame->point_count = index + 1u;
}

void hd_mission_exclude_sky_noise_command(uint32 command)
{
    uint32 count = hd_mission.sky_noise.count;
    if (!hd_mission.sky_noise.anchor || count >= HD_SKY_NOISE_POINTS)
        return;
    const void *address = mission_native_packet_span(command, 2 * sizeof(uint32));
    if (!address)
        return;
    hd_mission.sky_noise.commands[count] = address;
    hd_mission.sky_noise.count = count + 1u;
}

void hd_mission_begin_sky_dome(const MATRIX *basis, uint16 focal)
{
    if (!hd_mission.step_open)
        return;
    for (uint32 row = 0; row < 3; ++row)
        for (uint32 column = 0; column < 3; ++column)
            hd_mission.sky_dome_basis.m[row][column] = basis->m[row][column] / 4096.0f;
    hd_mission.sky_dome_focal = focal;
}

void hd_mission_capture_sky_dome(uint32 packet, const SVECTOR corners[4])
{
    HD_SKY_PACKET *capture = hd_sky_capture_packet(packet, HD_SKY_DOME);
    if (capture)
        memcpy(capture->source.corners, corners, sizeof(capture->source.corners));
}

void hd_mission_begin_sky_slices(const uint32 origin[3], uint16 focal)
{
    if (!hd_mission.step_open)
        return;
    const uint32 period[3] = {1024, 2048, 1024};
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        uint32 half = period[axis] / 2;
        uint32 wrapped = ((uint32)hd_mission.sky_slices.origin[axis] - origin[axis] + half) & (period[axis] - 1);
        /* follow the nearest copy of the repeating lattice across the origin wrap */
        hd_mission.sky_slices.rewind[axis] = hd_mission.sky_slices.continuous ? (sint32)wrapped - (sint32)half : 0;
        hd_mission.sky_slices.origin[axis] = (sint32)origin[axis];
    }
    hd_mission.sky_slices.focal = focal;
}

void hd_mission_capture_sky_slice(uint32 packet, uint16 first, uint16 second, uint16 third)
{
    HD_SKY_PACKET *capture = hd_sky_capture_packet(packet, HD_SKY_SLICE);
    if (capture)
    {
        capture->source.grid[0] = first;
        capture->source.grid[1] = second;
        capture->source.grid[2] = third;
    }
}

void hd_mission_set_sky_packets(uint32 first, uint32 end)
{
    if (!hd_mission.step_open || end <= first)
        return;
    size_t bytes = end - first;
    hd_mission.sky_packets = mission_native_packet_span(first, bytes);
    hd_mission.sky_bytes = hd_mission.sky_packets ? bytes : 0;
}

void hd_mission_set_feedback_packets(uint32 first, uint32 end)
{
    if (!hd_mission.step_open || end <= first)
        return;
    hd_mission.feedback_packets = mission_native_packet_span(first, end - first);
    hd_mission.feedback_bytes = hd_mission.feedback_packets ? end - first : 0;
}

void hd_mission_set_screen_feedback(uint32 first, uint32 end)
{
    if (!hd_mission.view_seen)
        return;
    /* retain the previous page before the overlay can be enabled */
    hd_mission.screen_feedback_active = 1;
    if (end > first)
    {
        hd_mission.screen_feedback_packets = mission_native_packet_span(first, end - first);
        hd_mission.screen_feedback_bytes = hd_mission.screen_feedback_packets ? end - first : 0;
    }
}

void hd_mission_add_screen_packets(uint32 first, uint32 end)
{
    if (!hd_mission.view_seen || end <= first || hd_mission.screen_packet_count >= 2)
        return;
    size_t bytes = end - first;
    const void *source = mission_native_packet_span(first, bytes);
    if (!source)
        return;
    uint32 index = hd_mission.screen_packet_count++;
    hd_mission.screen_packets[index].first = source;
    hd_mission.screen_packets[index].bytes = bytes;
}

void hd_mission_capture_shake(uint32 first, uint32 end, sint16 x, sint16 y)
{
    if (!hd_mission.view_seen)
        return;
    hd_mission.shake_bars = end > first ? mission_native_packet_span(first, end - first) : NULL;
    hd_mission.shake_bar_bytes = hd_mission.shake_bars ? end - first : 0;
    const float current[2] = {(float)x, (float)y};
    for (uint32 axis = 0; axis < 2; ++axis)
    {
        hd_mission.shake[0][axis] = hd_mission.shake[1][axis];
        hd_mission.shake[1][axis] = current[axis];
    }
}

uint16 hd_mission_candidate_width(uint16 width, uint16 height)
{
    if (!xport_hd || !hd_mission.view_seen)
        return width;
    sint32 w, h;
    vid_resize(&w, &h);
    if (w <= 0 || h <= 0)
        return width;
    return (uint16)fminf(640.0f, fmaxf(width, ceilf((float)height * (float)w / (float)h)));
}

void hd_mission_set_hud_section(const uint32 *first)
{
    if (hd_mission.step_open)
        hd_mission.hud_first = first;
}

void hd_mission_use_depth_palette(sint32 force_mask)
{
    if (hd_mission.view_seen)
    {
        hd_mission.depth_palette.requested = 1;
        hd_mission.depth_palette.force_mask |= force_mask != 0;
    }
}

void hd_mission_set_fog_palette(const uint8 *words)
{
    hd_mission.terrain_fog.available = words != NULL;
    hd_mission.terrain_fog.ready = 0;
    if (!words)
        return;
    memcpy(hd_mission.terrain_fog.base, words, sizeof(hd_mission.terrain_fog.base));
    memcpy(hd_mission.terrain_fog.current, words, sizeof(hd_mission.terrain_fog.current));
    memset(hd_mission.terrain_fog.animated, 0, sizeof(hd_mission.terrain_fog.animated));
}

void hd_mission_animate_fog_palette(uint32 x, uint32 y, uint32 rgb, uint32 flag)
{
    if (!hd_mission.view_seen || !hd_mission.terrain_fog.available || x - HD_DEPTH_PALETTE_X >= HD_DEPTH_PALETTE_W || y - HD_DEPTH_PALETTE_Y >= HD_DEPTH_PALETTE_H)
        return;
    uint32 index = (y - HD_DEPTH_PALETTE_Y) * HD_DEPTH_PALETTE_W + x - HD_DEPTH_PALETTE_X;
    hd_mission.terrain_fog.current[index] = (uint16)(((rgb >> 3u) & 31u) | ((rgb >> 6u) & 0x03E0u) | ((rgb >> 9u) & 0x7C00u) | (flag & 0x8000u));
    hd_mission.terrain_fog.animated[index] = 1;
}

void hd_mission_copy_fog_palette(void)
{
    if (hd_mission.view_seen)
        hd_mission.terrain_fog.copying = 1;
}

static void hd_publish_fog_palette(void)
{
    if (!hd_mission.terrain_fog.available || !hd_mission.depth_palette.requested)
        return;
    if (hd_mission.terrain_fog.copying)
    {
        /* the native move copies palette rows 24 through 47 onto rows 0 through 23 */
        uint32 span = 24u * HD_DEPTH_PALETTE_W;
        memcpy(hd_mission.terrain_fog.current, hd_mission.terrain_fog.current + span, span * sizeof(uint16));
        memcpy(hd_mission.terrain_fog.animated, hd_mission.terrain_fog.animated + span, span);
    }
    VID_TEXTURE *texture = hd_mission.renderer->depth_palettes;
    uint16 *base = (uint16 *)vid_tex_data(texture) + HD_FOG_BASE_BAND * HD_PALETTE_WORDS;
    uint16 *animation = base + HD_PALETTE_WORDS;
    sint32 dirty = 0;
    for (uint32 i = 0; i < HD_PALETTE_WORDS; ++i)
    {
        uint16 word = hd_vram_word(hd_mission.terrain_fog.current[i]);
        uint16 flag = hd_vram_word(hd_mission.terrain_fog.animated[i]);
        dirty |= word != base[i] || flag != animation[i];
        base[i] = word;
        animation[i] = flag;
    }
    if (dirty)
        vid_tex_commit(texture);
    hd_mission.terrain_fog.ready = 1;
    hd_mission.renderer->unfogged_palette = hd_mission.terrain_fog.current;
}

sint32 hd_mission_capture_hud(const DRAWENV *environment, uint32 bank)
{
    if (!hd_mission.step_open || !hd_mission.hud_first || !hd_mission.renderer->ui_shader)
        return 0;
    hd_ui_capture_begin(environment, bank);
    hd_ui_frame->hud = 1;
    hd_mission.renderer->depth_mask = hd_mission.depth_palette.force_mask;
    if (hd_mission.depth_palette.requested && bank < 2u)
    {
        const GAME_MISSION_ORDERING_VIEW *ot = &game_runtime.mission_control.banks[bank].ot_view;
        if (ot->entries && ot->word_count >= HD_DEPTH_BUCKETS)
        {
            hd_mission.depth_palette.ordering = ot->entries;
            hd_mission.depth_palette.bucket = -1;
            hd_mission.depth_palette.next_band = HD_DEPTH_BANDS;
            memcpy(hd_mission.depth_palette.boundary, game_runtime.mission_depth_buckets, sizeof(hd_mission.depth_palette.boundary));
            uint32 band = 0;
            for (uint32 depth = 0; depth < HD_DEPTH_BUCKETS; ++depth)
            {
                while (band < HD_DEPTH_BANDS && depth > hd_mission.depth_palette.boundary[band])
                    ++band;
                hd_mission.renderer->depth_band[depth] = (uint8)band;
            }
        }
    }
    hd_mission.screen_effect_center = (XY){.x = environment->clip.x + environment->clip.w / 2, .y = environment->clip.y + environment->clip.h / 2};
    gpu_set_draw_observer_section(hd_mission.hud_first, NULL);
    if (hd_mission.sky_bytes)
    {
        hd_sky_frame.source = environment->clip;
        hd_sky_frame.count = 0;
        hd_sky_frame.mask_check = 0;
        hd_sky_frame.feedback = 0;
        hd_sky_frame.valid = hd_ui_frame->valid;
        hd_sky_frame.dirty = 1;
        gpu_set_draw_observer_packet_range(hd_mission.sky_packets, hd_mission.sky_bytes);
    }
    if (hd_mission.depth_palette.ordering || hd_mission.sky_noise.anchor || hd_mission.sky_mode_four.first)
        gpu_set_linked_tag_observer(hd_observe_mission_tag, NULL);
    gpu_add_draw_observer_packet_range(hd_mission.particle_packets, hd_mission.particle_bytes);
    gpu_add_draw_observer_packet_range(hd_mission.trail_packets, hd_mission.trail_bytes);
    hd_mission.engine_bytes = 0;
    hd_mission.engine_first = NULL;
    for (uint32 i = 0; i < hd_mission.engine_count; ++i)
    {
        const void *packet = hd_mission.engine_draws[i].faces[0].packet;
        if (!packet)
            continue;
        if (!hd_mission.engine_first)
            hd_mission.engine_first = packet;
        hd_mission.engine_bytes = (uintptr_t)packet - (uintptr_t)hd_mission.engine_first + HD_ENGINE_QUADS * sizeof(POLY_G4);
    }
    if (hd_mission.engine_bytes)
    {
        gpu_add_draw_observer_packet_range(hd_mission.engine_first, hd_mission.engine_bytes);
    }
    gpu_add_draw_observer_packet_range(hd_mission.halo.first, hd_mission.halo.bytes);
    const uint8 *effect_first = hd_mission.drift_first;
    size_t effect_bytes = hd_mission.drift_bytes;
    if (hd_mission.render_bytes)
    {
        /* drift and radial callbacks emit consecutively in the scene effects pass */
        if (!effect_bytes)
            effect_first = hd_mission.render_first;
        effect_bytes = (size_t)((uintptr_t)hd_mission.render_first + hd_mission.render_bytes - (uintptr_t)effect_first);
    }
    gpu_add_draw_observer_packet_range(effect_first, effect_bytes);
    gpu_add_draw_observer_packet_range(hd_mission.scene_halo.first, hd_mission.scene_halo.bytes);
    gpu_add_draw_observer_packet_range(hd_mission.flare_packets, hd_mission.flare_bytes);
    gpu_add_draw_observer_packet_range(hd_mission.local_quad_packets, hd_mission.local_quad_bytes);
    gpu_add_draw_observer_packet_range(hd_mission.mesh_effect_first, hd_mission.mesh_effect_bytes);
    for (uint32 i = 0; i < hd_mission.screen_packet_count; ++i)
        gpu_add_draw_observer_packet_range(hd_mission.screen_packets[i].first, hd_mission.screen_packets[i].bytes);
    return 1;
}

void hd_mission_capture_view(const NATIVE_POSE *camera, const GAME_CAMERA_PROJ *projection, uint32 mode, uint32 view_actor, uint32 shot_phase)
{
    hd_mission_capture_world_view(camera, hd_world_pose(camera), projection, mode, view_actor, shot_phase);
}

void hd_mission_capture_world_view(const NATIVE_POSE *source, HD_WORLD_POSE pose, const GAME_CAMERA_PROJ *projection, uint32 mode, uint32 view_actor, uint32 shot_serial)
{
    if (!hd_mission.step_open)
        return;
    sint32 same_view = hd_mission.view_valid && hd_mission.view_continuous && hd_mission.mode == mode && hd_mission.view_actor == view_actor && hd_mission.shot_phase == shot_serial && hd_mission.projection.distance == projection->distance;
    if (!same_view)
        hd_mission_reseed();
    hd_mission.camera[0] = same_view ? hd_mission.camera[1] : pose;
    hd_mission.camera[1] = pose;
    hd_mission.source_camera = *source;
    for (uint32 axis = 0; axis < 3; ++axis)
        hd_mission.terrain_anchor[axis] = source->position[axis] & ~0xFFFu;
    hd_mission.projection = *projection;
    const sint16 *direction = game_runtime.mission_lighting.directions.m[0];
    hd_mission.mission_sun = (VECTORF){0};
    if (direction[0] || direction[1] || direction[2])
        NormalizeVectorf(&effect_light.sun_direction, &hd_mission.mission_sun);
    for (uint32 channel = 0; channel < 3; ++channel)
        hd_mission.mission_sun_color[channel] = game_runtime.mission_lighting.colors.m[channel][0] / 4096.0f;
    hd_mission.terrain_fog.color = game_runtime.render_settings.palette_primary;
    hd_mission.terrain_fog.near_plane = game_runtime.render_settings.near_plane;
    hd_mission.terrain_fog.far_plane = game_runtime.render_settings.far_plane;
    hd_mission.mode = mode;
    hd_mission.view_actor = view_actor;
    hd_mission.shot_phase = shot_serial;
    hd_mission.view_seen = hd_mission.view_continuous = 1;
}

static void hd_publish_object(HD_MISSION_OBJECT *object, const NATIVE_POSE *source, uint32 slot, uint32 level)
{
    HD_WORLD_POSE pose = hd_world_pose(source);
    object->pose[0] = object->continuous ? object->pose[1] : pose;
    object->pose[1] = pose;
    object->level = level;
    object->seen = object->continuous = 1;
    uint32 index = hd_mission.object_count;
    if (object->sprite)
    {
        index = hd_mission.sprite_count++;
        memmove(hd_mission.object_order + index + 1u, hd_mission.object_order + index, hd_mission.object_count - index);
    }
    hd_mission.object_order[index] = (uint8)slot;
    ++hd_mission.object_count;
}

void hd_mission_capture_mesh(const SCENE_GEOMETRY_MESH *input)
{
    if (!hd_mission.view_seen || input->render_slot >= HD_MISSION_OBJECT_CAPACITY)
        return;
    HD_MISSION_OBJECT *object = &hd_mission.objects[input->render_slot];
    if (object->seen)
        return;
    uint32 texture_revision = scene_texture_region_revision();
    const sint32 aircraft = input->hd_aircraft;
    RESOURCE_ASSET_SOURCE target = {0};
    SCENE_GEOMETRY_MESH quality;
    scene_geometry_hd_mesh(input, &quality, &target);
    const void *identity = input->lod_model_headers ? (const void *)input->lod_model_headers : quality.model_data;
    const sint32 model_changed = !object->mesh || object->sprite || identity != object->model;
    const sint32 vertices_changed = model_changed || quality.model_data != object->geometry_model || quality.vertex_source.data != object->vertices;
    if (vertices_changed || object->mesh->texture_revision != texture_revision)
    {
        hd_release_object_mesh(object->mesh);
        if (model_changed)
            *object = (HD_MISSION_OBJECT){0};
        object->mesh = aircraft ? hd_aircraft_model(quality.model_data, &quality.vertex_source, &quality.model_source, HD_COLOR_SOURCE)
                                : hd_create_mesh(&quality);
        if (!object->mesh)
            return;
        object->model = identity;
        object->geometry_model = quality.model_data;
        object->vertices = quality.vertex_source.data;
    }
    object->morph_row = hd_morph_target(hd_mission.renderer, &target, object->mesh->point_count);
    const float weight = (input->parameter & 4095u) / 4096.0f;
    object->morph[0] = object->continuous && !vertices_changed ? object->morph[1] : weight;
    object->morph[1] = weight;
    hd_publish_object(object, &input->world_pose, input->render_slot, quality.level);
    object->aircraft = aircraft;
    object->palette_source_matches = quality.model_data == input->model_data;
    object->palette.count = 0;
}

static void hd_capture_palette_face(HD_BUCKET_LIST *list, uint32 first, uint32 count, uint32 bucket)
{
    uint32 index = hd_mission.depth_palette.count;
    if (list->count)
    {
        if (list->first + list->count != index)
            return;
        HD_BUCKET_FACE *previous = &hd_mission.depth_palette.faces[index - 1u];
        if (previous->first + previous->count == first && previous->bucket == bucket)
        {
            previous->count += count;
            return;
        }
        if (previous->first + previous->count > first)
            return;
    }
    if (index == hd_mission.depth_palette.capacity)
    {
        uint64 capacity = 2u * (uint64)index + 64u;
        if (capacity > UINT32_MAX / sizeof(HD_BUCKET_FACE))
            return;
        HD_BUCKET_FACE *faces = realloc(hd_mission.depth_palette.faces, (size_t)capacity * sizeof(*faces));
        if (!faces)
            return;
        hd_mission.depth_palette.faces = faces;
        hd_mission.depth_palette.capacity = (uint32)capacity;
    }
    if (!list->count)
        list->first = index;
    hd_mission.depth_palette.faces[index] = (HD_BUCKET_FACE){first, count, bucket};
    ++hd_mission.depth_palette.count;
    ++list->count;
}

static void hd_capture_face_bucket(const HD_MESH *mesh, HD_BUCKET_LIST *list, sint32 second_group, uint32 count, uint32 face, uint32 bucket, const uint32 uv[3])
{
    if (!mesh || bucket >= HD_DEPTH_BUCKETS || !hd_uses_bucket_palette(uv[1] >> 16, uv[0] >> 16))
        return;
    uint32 base = second_group ? mesh->second_group_first : 0u;
    uint32 end = second_group ? mesh->count : mesh->second_group_first;
    if (face >= (end - base) / count)
        return;
    hd_capture_palette_face(list, base + face * count, count, bucket);
}

void hd_mission_capture_mesh_bucket(uint32 slot, uint32 corners, uint32 face, uint32 bucket, const uint32 uv[3])
{
    if (!hd_mission.step_open || slot >= HD_MISSION_OBJECT_CAPACITY)
        return;
    HD_MISSION_OBJECT *object = &hd_mission.objects[slot];
    if (object->seen && !object->sprite && object->palette_source_matches)
        hd_capture_face_bucket(object->mesh, &object->palette, corners == 4u, corners == 4u ? 6u : 3u, face, bucket, uv);
}

void hd_mission_capture_subdiv_bucket(const SCENE_SUBDIV_INPUT *input, sint32 flat, uint32 face, uint32 bucket, const uint32 uv[3])
{
    if (!hd_mission.step_open || !input || !input->palette_owner)
        return;
    uint32 index = input->palette_owner - 1u;
    if (input->palette_pass)
    {
        if (input->palette_pass > hd_mission.terrain_count)
            return;
        HD_TERRAIN_PASS *pass = &hd_mission.terrain[input->palette_pass - 1u];
        if (index < pass->count)
        {
            HD_TERRAIN_TILE *tile = &pass->tiles[index];
            hd_capture_face_bucket(tile->mesh, &tile->palette, flat, 6, face, bucket, uv);
        }
    }
    else if (index < HD_MISSION_OBJECT_CAPACITY)
    {
        HD_MISSION_OBJECT *object = &hd_mission.objects[index];
        if (object->seen && object->sprite)
            hd_capture_face_bucket(object->mesh, &object->palette, flat, 6, face, bucket, uv);
    }
}

void hd_mission_capture_sprite(const SCENE_GEOMETRY_SPRITE *input, const RESOURCE_ASSET_SOURCE *target)
{
    const uint32 slot = input->render_slot;
    if (!hd_mission.view_seen || !input->model_data || slot >= HD_MISSION_OBJECT_CAPACITY)
        return;
    HD_MISSION_OBJECT *object = &hd_mission.objects[slot];
    if (object->seen)
        return;
    hd_mission.sprite_depth_cue[0] = (float)(sint16)xport_gte_read_control(27) / 16777216.0f;
    hd_mission.sprite_depth_cue[1] = (float)(sint32)xport_gte_read_control(28) / 16777216.0f;
    const SCENE_SPRITE_MODEL_HEADER *model = input->model_data;
    const void *identity = input->lod_model_headers ? (const void *)input->lod_model_headers : model;
    const RESOURCE_ASSET_SOURCE vertices = scene_sprite_vertex_input(input, model->vertices);
    const sint32 model_changed = !object->mesh || !object->sprite || object->model != identity;
    const sint32 vertices_changed = model_changed || object->geometry_model != model || object->vertices != vertices.data;
    if (vertices_changed || object->mesh->texture_revision != scene_texture_region_revision())
    {
        hd_release_object_mesh(object->mesh);
        if (model_changed)
            *object = (HD_MISSION_OBJECT){0};
        const RESOURCE_ASSET_SOURCE *source = &input->model_source;
        SCENE_FACE_GROUP gouraud = scene_model_face_group(source, model->gouraud_quads, sizeof(SCENE_GOURAUD_QUAD_FACE));
        SCENE_FACE_GROUP flat = scene_model_face_group(source, model->flat_quads, sizeof(SCENE_FLAT_QUAD_FACE));
        object->mesh = hd_create_quad_mesh(vertices, gouraud, flat, 0);
        if (!object->mesh)
            return;
        object->sprite = 1;
        object->model = identity;
        object->geometry_model = model;
        object->vertices = vertices.data;
    }
    object->morph_row = target ? hd_morph_target(hd_mission.renderer, target, object->mesh->point_count) : 0;
    const float weight = (input->parameter & 4095u) / 4096.0f;
    object->morph[0] = object->continuous && !vertices_changed ? object->morph[1] : weight;
    object->morph[1] = weight;
    hd_publish_object(object, &input->world_pose, slot, 0);
    object->palette.count = 0;
}

static HD_MESH_EFFECT_QUAD *hd_capture_mesh_effect_quad(uint32 slot, uint32 index, uint32 packet, size_t bytes, uint32 bucket, uint32 command_word)
{
    if (!hd_mission.view_seen || slot >= HD_MISSION_OBJECT_CAPACITY || !hd_mission.objects[slot].seen || index >= HD_MESH_EFFECTS_PER_OBJECT || hd_mission.mesh_effect_count >= HD_MESH_EFFECT_CAPACITY)
        return NULL;
    const uint8 *source = mission_native_packet_span(packet, bytes);
    if (!source)
        return NULL;
    HD_MESH_EFFECT_QUAD *quad = &hd_mission.mesh_effects[slot][index];
    if (quad->seen && quad->step == hd_mission.mesh_effect_step)
        return NULL;
    quad->continuous = quad->seen && quad->step + 1u == hd_mission.mesh_effect_step;
    quad->seen = 1;
    quad->step = hd_mission.mesh_effect_step;
    quad->packet = source;
    quad->slot = slot;
    quad->bucket = bucket;
    quad->halves = 0;
    quad->native = 0;
    quad->command_word = command_word;
    hd_mission.mesh_effect_order[hd_mission.mesh_effect_count++] = quad;
    if (!hd_mission.mesh_effect_bytes)
        hd_mission.mesh_effect_first = source;
    hd_mission.mesh_effect_bytes = (uintptr_t)source - (uintptr_t)hd_mission.mesh_effect_first + bytes;
    return quad;
}

void hd_mission_capture_mesh_billboard(uint32 slot, uint32 packet, uint32 bucket)
{
    if (slot < HD_MISSION_OBJECT_CAPACITY)
    {
        const HD_MESH_EFFECT_QUAD *source = &hd_mission.mesh_effects[slot][0];
        if (source->native && source->step == hd_mission.mesh_effect_step)
        {
            const uint8 *address = mission_native_packet_span(packet, sizeof(POLY_FT4));
            if (address)
            {
                if (!hd_mission.mesh_effect_bytes)
                    hd_mission.mesh_effect_first = address;
                hd_mission.mesh_effect_bytes = (uintptr_t)address - (uintptr_t)hd_mission.mesh_effect_first + sizeof(POLY_FT4);
            }
            return;
        }
    }
    HD_MESH_EFFECT_QUAD *quad = hd_capture_mesh_effect_quad(slot, 0, packet, sizeof(POLY_FT4), bucket, 1);
    if (quad)
        quad->form = HD_MESH_EFFECT_BILLBOARD;
}

void hd_mission_capture_mesh_billboard_source(uint32 slot)
{
    if (!hd_mission.view_seen || slot >= HD_MISSION_OBJECT_CAPACITY || !hd_mission.objects[slot].seen ||
        hd_mission.mesh_billboard_count >= HD_MISSION_OBJECT_CAPACITY)
        return;
    HD_MESH_EFFECT_QUAD *quad = &hd_mission.mesh_effects[slot][0];
    if (quad->seen && quad->step == hd_mission.mesh_effect_step)
        return;
    quad->slot = slot;
    quad->form = HD_MESH_EFFECT_BILLBOARD;
    quad->step = hd_mission.mesh_effect_step;
    quad->native = quad->seen = 1;
    quad->halves = 3;
    static const uint8 corners[2][3] = {{0, 1, 2}, {1, 2, 3}};
    for (uint32 half = 0; half < 2; ++half)
    {
        GpuDrawPrimitive draw = {.clip = {-32768, -32768, 32767, 32767},
            .count = 3, .page = 0x37, .clut = 0x4656, .flags = GPU_DRAW_TEXTURE | GPU_DRAW_BLEND};
        for (uint32 i = 0; i < 3; ++i)
        {
            const uint8 corner = corners[half][i];
            draw.vertex[i] = (GpuDrawVertex){0, 0, (corner & 1u) ? 63 : 32, (corner & 2u) ? 63 : 32, 0x838383};
        }
        quad->draw[half] = draw;
    }
    hd_mission.mesh_billboard_order[hd_mission.mesh_billboard_count++] = quad;
}

void hd_mission_capture_mesh_glow(uint32 slot, uint32 packet, uint32 bucket, XY center, uint32 width)
{
    if (!width)
        return;
    for (uint32 pair = 0; pair < 3; ++pair)
    {
        for (uint32 part = 0; part < 2; ++part)
        {
            uint32 command_word = part ? (uint32)offsetof(SCENE_GLOW_PAIR_PACKET, second) / sizeof(uint32) : 1u;
            HD_MESH_EFFECT_QUAD *quad = hd_capture_mesh_effect_quad(slot, pair * 2u + part, packet, sizeof(SCENE_GLOW_PAIR_PACKET), bucket, command_word);
            if (!quad)
                return;
            quad->form = HD_MESH_EFFECT_GLOW;
            const SCENE_GLOW_PAIR_PACKET *source = quad->packet;
            for (uint32 vertex = 0; vertex < 4; ++vertex)
            {
                const XY *point = part ? &source->second[vertex].xy : &source->first.p[vertex].xy;
                quad->source.offsets[vertex][0] = (float)(point->x - center.x) / width;
                quad->source.offsets[vertex][1] = (float)(point->y - center.y) / width;
            }
        }
        packet += sizeof(SCENE_GLOW_PAIR_PACKET);
    }
}

void hd_mission_capture_mesh_ring(uint32 slot, uint32 index, uint32 packet, uint32 bucket, uint32 radius, const VECTORF corners[4])
{
    HD_MESH_EFFECT_QUAD *quad = hd_capture_mesh_effect_quad(slot, index, packet, sizeof(POLY_G4), bucket, 1);
    if (!quad)
        return;
    uint8 variant = (uint8)(radius | hd_mission.objects[slot].level << 6);
    sint32 continuous = quad->continuous && quad->form == HD_MESH_EFFECT_RING && quad->variant == variant;
    memcpy(quad->source.corners[0], continuous ? quad->source.corners[1] : corners, sizeof(quad->source.corners[0]));
    memcpy(quad->source.corners[1], corners, sizeof(quad->source.corners[1]));
    quad->form = HD_MESH_EFFECT_RING;
    quad->variant = variant;
}

static HD_POSE hd_capture_relative_pose(const SCENE_GEOMETRY_COMPOSITE *input)
{
    MATRIXF matrix;
    HD_POSE pose = {.translation = input->relative_offset, .scale = 1.0f};
    RotMatrixYXZf(&input->relative_angles, &matrix);
    TransposeMatrixf(&matrix, &matrix);
    MatrixQuatf(&matrix, &pose.rotation);
    return pose;
}

static void hd_capture_aircraft_light(HD_AIRCRAFT *aircraft, const SCENE_GEOMETRY_COMPOSITE *input, uint16 ticks)
{
    uint32 matrix[5];
    for (uint32 i = 0; i < 5; ++i)
        matrix[i] = xport_gte_read_control(16u + i);
    for (uint32 i = 0; i < 9; ++i)
    {
        aircraft->lighting[i / 3u][i % 3u] = (sint16)input->light_rotation.component[i] / 4096.0f;
        aircraft->lighting[3u + i / 3u][i % 3u] = (sint16)(matrix[i / 2u] >> ((i & 1u) * 16u)) / 4096.0f;
    }
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        sint32 ambient = (sint32)xport_gte_read_control(13u + axis);
        aircraft->lighting[3u + axis][3] = (float)ambient;
        aircraft->lighting[6][axis] = (float)(ambient >> 2);
    }
    aircraft->lighting[6][3] = (sint32)scene_geometry_prelit_factor(input->effect, ticks) / 4096.0f;
}

void hd_mission_capture_aircraft(const SCENE_GEOMETRY_COMPOSITE *input, uint16 ticks)
{
    if (!hd_mission.view_seen || input->level > 2 || input->render_slot >= MISSION_ACTOR_COUNT)
        return;
    uint32 slot = input->render_slot;
    HD_AIRCRAFT *aircraft = &hd_mission.aircraft[slot];
    if (aircraft->seen)
        return;
    uint32 texture_revision = scene_texture_region_revision();
    sint32 continuous = aircraft->continuous && aircraft->view_relative == input->view_relative;
    RESOURCE_ASSET_SOURCE targets[10] = {0};
    RESOURCE_ASSET_SOURCE vertices_for_hd[HD_AIRCRAFT_PARTS];
    aircraft->mesh_level = scene_geometry_hd_aircraft_vertices(input, vertices_for_hd, targets) ? 2u : input->level;
    for (uint32 part = 0; part < HD_AIRCRAFT_PARTS; ++part)
    {
        HD_AIRCRAFT_PART *target = &aircraft->parts[part];
        const RESOURCE_ASSET_SOURCE *vertices = &vertices_for_hd[part];
        const SCENE_MESH_MODEL_HEADER *model = input->models_data[part];
        if (target->model != model)
            continuous = 0;
        if (target->mesh && target->model == model && target->vertices == vertices->data && target->mesh->texture_revision == texture_revision)
            continue;
        target->model = model;
        target->vertices = vertices->data;
        target->mesh = hd_aircraft_model(model, vertices, &input->model_source, part == 0 ? HD_COLOR_PRELIT : HD_COLOR_NORMAL);
    }
    for (uint32 row = 0; row < 10; ++row)
    {
        uint32 part = row < 5 ? 2u : row < 7 ? 3u : 4u;
        const HD_MESH *mesh = aircraft->parts[part].mesh;
        aircraft->morph_rows[row] = mesh ? hd_morph_target(hd_mission.renderer, &targets[row], mesh->point_count) : 0;
    }
    const FLIGHT_CONTROL *effect = input->effect;
    for (uint32 i = 0; i < 4; ++i)
    {
        const float value = !effect ? 0.0f : (sint16)(i == 3 ? effect->brake : effect->axis[i]) / 4096.0f;
        aircraft->controls[0][i] = continuous ? aircraft->controls[1][i] : value;
        aircraft->controls[1][i] = value;
    }
    aircraft->level = input->view_relative ? 0u : input->level;
    aircraft->view_relative = input->view_relative;
    aircraft->palette_bucket = input->depth - 31u < 0x77D9u ? input->depth >> 3u : HD_DEPTH_BUCKETS;
    if (aircraft->view_relative)
    {
        HD_POSE pose = hd_capture_relative_pose(input);
        aircraft->relative_pose[0] = continuous ? aircraft->relative_pose[1] : pose;
        aircraft->relative_pose[1] = pose;
    }
    else
    {
        HD_WORLD_POSE pose = hd_world_pose(&input->world_pose);
        aircraft->pose[0] = continuous ? aircraft->pose[1] : pose;
        aircraft->pose[1] = pose;
    }
    if (!continuous)
    {
        HD_HALO *halo = &hd_mission.halo;
        if (halo->bytes && halo->slot == slot)
            memcpy(halo->points[0], halo->points[1], sizeof(halo->points[0]));
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
            {
                HD_ENGINE_FACE *face = &hd_mission.engines[slot][emitter][j];
                memcpy(face->corners[0], face->corners[1], sizeof(face->corners[0]));
            }
            for (uint32 j = 0; j < HD_HEAT_SEGMENTS; ++j)
            {
                HD_HEAT_SEGMENT *segment = &hd_mission.heat[slot][emitter][j];
                segment->position[0] = segment->position[1];
                segment->pattern_row[0] = segment->pattern_row[1];
            }
        }
    }
    hd_capture_aircraft_light(aircraft, input, ticks);
    aircraft->seen = aircraft->continuous = 1;
    hd_mission.aircraft_order[hd_mission.aircraft_count++] = (uint8)slot;
}

static void hd_add_terrain_tiles(HD_TERRAIN_PASS *pass, const TERRAIN_MODEL_TABLE *models, const SCENE_TERRAIN_TILE *tiles, uint32 count, const uint32 origin[3])
{
    uint32 base[3];
    for (uint32 axis = 0; axis < 3; ++axis)
        base[axis] = hd_mission.terrain_anchor[axis] + (origin[axis] << 12);
    /* a tile grid step is 2048 world units, independent of the view-local origin */
    uint64 rows[64] = {0};
    for (uint32 i = 0; i < pass->count; ++i)
    {
        const uint32 x = (pass->tiles[i].position[0] >> 23) & 63u;
        const uint32 z = (pass->tiles[i].position[2] >> 23) & 63u;
        rows[z] |= UINT64_C(1) << x;
    }
    for (uint32 i = 0; i < count; ++i)
    {
        if (tiles[i].flags & 0x200000)
            break;
        const uint32 world_x = base[0] + ((uint32)(sint16)tiles[i].x << 12);
        const uint32 world_z = base[2] + ((uint32)(sint16)tiles[i].z << 12);
        const uint32 z = (world_z >> 23) & 63u;
        const uint64 bit = UINT64_C(1) << ((world_x >> 23) & 63u);
        if (rows[z] & bit)
            continue;
        rows[z] |= bit;
        uint32 id = tiles[i].flags & 0x1FFu;
        if (!hd_mission.terrain_loaded[id])
        {
            hd_mission.terrain_models[id] = hd_create_terrain_mesh(models, id);
            hd_mission.terrain_loaded[id] = 1;
        }
        HD_TERRAIN_TILE *tile = &pass->tiles[pass->count++];
        tile->mesh = hd_mission.terrain_models[id];
        tile->palette.count = 0;
        tile->position[0] = world_x;
        tile->position[1] = base[1] + ((uint32)(sint16)tiles[i].y << 12);
        tile->position[2] = world_z;
    }
}

uint32 hd_mission_capture_terrain(const TERRAIN_MODEL_TABLE *models, const SCENE_TERRAIN_TILE *tiles, uint32 count, const uint32 origin[3], sint32 dqa, sint32 dqb)
{
    if (!hd_mission.view_seen || hd_mission.terrain_count >= HD_TERRAIN_PASSES || count > SCENE_TERRAIN_TILE_CAPACITY)
        return 0;
    uint32 texture_revision = scene_texture_region_revision();
    if (!hd_mission.terrain_count && hd_mission.terrain_texture_revision != texture_revision)
    {
        for (uint32 i = 0; i < HD_TERRAIN_MODELS; ++i)
            hd_free_mesh(hd_mission.terrain_models[i]);
        memset(hd_mission.terrain_models, 0, sizeof(hd_mission.terrain_models));
        memset(hd_mission.terrain_loaded, 0, sizeof(hd_mission.terrain_loaded));
        hd_mission.terrain_texture_revision = texture_revision;
    }
    HD_TERRAIN_PASS *pass = &hd_mission.terrain[hd_mission.terrain_count++];
    pass->count = 0;
    pass->depth_cue[0] = (float)dqa / 16777216.0f;
    pass->depth_cue[1] = (float)dqb / 16777216.0f;
    hd_add_terrain_tiles(pass, models, tiles, count, origin);
    return hd_mission.terrain_count;
}

static uint32 hd_terrain_map_index(sint32 coordinate)
{
    if (coordinate < 0)
        return (uint32)coordinate & 7u;
    if (coordinate >= 256)
        return ((uint32)coordinate & 7u) | 0xF8u;
    return (uint32)coordinate;
}

void hd_mission_extend_terrain(uint32 pass_index, const TERRAIN_MODEL_TABLE *models, const uint16 *tiles, const uint32 origin[3])
{
    if (!pass_index || pass_index > hd_mission.terrain_count)
        return;
    HD_TERRAIN_PASS *pass = &hd_mission.terrain[pass_index - 1u];
    uint64 rows[64] = {0};
    for (uint32 i = 0; i < pass->count; ++i)
    {
        const uint32 *position = pass->tiles[i].position;
        rows[(position[2] >> 23) & 63u] |= UINT64_C(1) << ((position[0] >> 23) & 63u);
    }
    const sint32 base_x = ((sint32)origin[0] >> 11) + 128;
    const sint32 base_z = ((sint32)origin[2] >> 11) + 128;
    const uint32 world_y = hd_mission.terrain_anchor[1] + ((uint32)(game_runtime.mission_matrices.view.t[1] - (sint32)origin[1]) << 12);
    /* the grid encloses the pitched and rolled frustum before projection */
    for (sint32 row = base_z - HD_TERRAIN_GRID / 2; row <= base_z + HD_TERRAIN_GRID / 2; ++row)
    {
        const uint32 world_z = hd_mission.terrain_anchor[2] + (((uint32)(row - 128) * 2048u + 1024u - origin[2]) << 12);
        const uint32 map_z = hd_terrain_map_index(row) * 256u;
        for (sint32 column = base_x - HD_TERRAIN_GRID / 2; column <= base_x + HD_TERRAIN_GRID / 2; ++column)
        {
            uint32 id = tiles[map_z + hd_terrain_map_index(column)] & 0x1FFu;
            if (!id)
                continue;
            const uint32 world_x = hd_mission.terrain_anchor[0] + (((uint32)(column - 128) * 2048u + 1024u - origin[0]) << 12);
            if (rows[(world_z >> 23) & 63u] & (UINT64_C(1) << ((world_x >> 23) & 63u)))
                continue;
            if (!hd_mission.terrain_loaded[id])
            {
                hd_mission.terrain_models[id] = hd_create_terrain_mesh(models, id);
                hd_mission.terrain_loaded[id] = 1;
            }
            pass->tiles[pass->count++] = (HD_TERRAIN_TILE){
                .mesh = hd_mission.terrain_models[id], .position = {world_x, world_y, world_z},
            };
        }
    }
}

void hd_mission_set_far_terrain_cue(sint32 dqa, sint32 dqb, const uint32 color[3])
{
    if (hd_mission.view_seen)
    {
        hd_mission.far_terrain_cue[0] = (float)dqa / 16777216.0f;
        hd_mission.far_terrain_cue[1] = (float)dqb / 16777216.0f;
        for (uint32 axis = 0; axis < 3; ++axis)
            hd_mission.far_terrain_color[axis] = color[axis] / 16.0f;
    }
}

void hd_mission_forget_particle(uint32 slot)
{
    if (slot < PARTICLE_CAPACITY)
        hd_mission.particles[slot].continuous = 0;
}

void hd_mission_set_particle_packets(uint32 first, uint32 end, XY center)
{
    if (!hd_mission.view_seen)
        return;
    hd_mission.particle_center = center;
    if (end <= first)
        return;
    hd_mission.particle_packets = mission_native_packet_span(first, end - first);
    hd_mission.particle_bytes = hd_mission.particle_packets ? end - first : 0;
}

void hd_mission_capture_particle(uint32 slot, uint32 variant)
{
    static const uint8 shape[] = {HD_PARTICLE_LINE, HD_PARTICLE_RIBBON, HD_PARTICLE_RIBBON, HD_PARTICLE_SPRITE, HD_PARTICLE_LINE, HD_PARTICLE_RIBBON};
    static const uint8 radius[] = {0, 2, 3, 10, 0, 6};
    if (!hd_mission.view_seen || slot >= PARTICLE_CAPACITY || variant >= sizeof(shape) || variant == 4u ||
        !particles.slot[slot].lifetime)
        return;
    HD_MISSION_PARTICLE *particle = &hd_mission.particles[slot];
    if (particle->seen)
        return;
    particle->seen = 1;
    memcpy(particle->position[0], particle->position[1], sizeof(particle->position[0]));
    memcpy(particle->position[1][0], particles.slot[slot].position, sizeof(particle->position[1][0]));
    memcpy(particle->position[1][1], particles.slot[slot].endpoint, sizeof(particle->position[1][1]));
    const sint32 continuous = particle->continuous && particle->variant == variant;
    if (!continuous)
        memcpy(particle->position[0], particle->position[1], sizeof(particle->position[0]));
    particle->lifetime[0] = continuous ? particle->lifetime[1] : particles.slot[slot].lifetime;
    particle->lifetime[1] = particles.slot[slot].lifetime;
    particle->shape = shape[variant];
    particle->radius = radius[variant];
    particle->variant = variant;
    hd_mission.particle_order[hd_mission.particle_count++] = (uint8)slot;
}

void hd_mission_clear_trails(void)
{
    memset(hd_mission.trail_sections, 0, sizeof(hd_mission.trail_sections));
}

void hd_mission_forget_trail(uint32 family, uint32 group)
{
    if (family < HD_TRAIL_FAMILIES && group < HD_TRAIL_GROUPS)
        memset(hd_mission.trail_sections[family][group], 0, sizeof(hd_mission.trail_sections[family][group]));
}

void hd_mission_capture_trail_section(uint32 family, uint32 group, uint32 sequence, const uint32 points[][3], sint32 tip)
{
    if (!hd_mission.view_seen || family >= HD_TRAIL_FAMILIES || group >= HD_TRAIL_GROUPS)
        return;
    HD_TRAIL_SECTION *section = &hd_mission.trail_sections[family][group][sequence & (HD_TRAIL_SECTIONS - 1)];
    uint32 count = family == HD_TRAIL_QUAD ? 4 : 2;
    for (uint32 i = 0; i < count; ++i)
    {
        memcpy(section->position[0][i], section->position[1][i], sizeof(section->position[0][i]));
        memcpy(section->position[1][i], points[tip ? 0 : i], sizeof(section->position[1][i]));
        if (!section->published || section->sequence != sequence)
            memcpy(section->position[0][i], section->position[1][i], sizeof(section->position[0][i]));
    }
    section->sequence = sequence;
    section->seen = 1;
}

void hd_mission_capture_trail_face(uint32 family, uint32 group, const uint32 sections[2], uint32 packet, sint16 first, sint16 second, sint32 line)
{
    if (!hd_mission.view_seen || hd_mission.trail_count >= HD_TRAIL_DRAWS || family >= HD_TRAIL_FAMILIES || group >= HD_TRAIL_GROUPS)
        return;
    const void *source = mission_native_packet_span(packet, line ? sizeof(LINE_G2) : sizeof(POLY_G4));
    if (!source)
        return;
    const HD_TRAIL_SECTION *ends[2];
    for (uint32 i = 0; i < 2; ++i)
    {
        ends[i] = &hd_mission.trail_sections[family][group][sections[i] & (HD_TRAIL_SECTIONS - 1)];
        if (!ends[i]->seen || ends[i]->sequence != sections[i])
            return;
    }
    HD_TRAIL_DRAW *draw = &hd_mission.trail_draws[hd_mission.trail_count++];
    *draw = (HD_TRAIL_DRAW){.packet = source, .ends = {ends[0], ends[1]}, .side = {first, second}, .family = (uint8)family, .line = line != 0};
}

void hd_mission_set_trail_packets(uint32 first, uint32 end, XY center)
{
    if (!hd_mission.view_seen || end <= first)
        return;
    hd_mission.trail_packets = mission_native_packet_span(first, end - first);
    hd_mission.trail_bytes = hd_mission.trail_packets ? end - first : 0;
    hd_mission.trail_center = center;
}

void hd_mission_capture_engine(uint32 slot, uint32 emitter, uint32 packet, const VECTORF glow[2][4], uint32 color)
{
    if (!hd_mission.view_seen || slot >= MISSION_ACTOR_COUNT || emitter >= HD_ENGINE_EMITTERS || hd_mission.engine_count >= HD_ENGINE_DRAWS / HD_ENGINE_QUADS)
        return;
    const uint32 *source = packet ? mission_native_packet_span(packet, HD_ENGINE_QUADS * sizeof(POLY_G4)) : NULL;
    HD_ENGINE_FACE *faces = hd_mission.engines[slot][emitter];
    if ((packet && !source) || faces[0].seen)
        return;
    for (uint32 i = 0; i < HD_ENGINE_QUADS; ++i)
    {
        HD_ENGINE_FACE *face = &faces[i];
        face->packet = source ? source + i * (sizeof(POLY_G4) / sizeof(*source)) : NULL;
        memcpy(face->corners[0], face->continuous ? face->corners[1] : glow[i], sizeof(face->corners[0]));
        memcpy(face->corners[1], glow[i], sizeof(face->corners[1]));
        const uint32 rgb = ((color & 255) << 16) | (color & 0xFF00) | ((color >> 16) & 255);
        face->surface.color[0] = face->surface.color[3] = 0x030303;
        face->surface.color[1] = 0x010101;
        face->surface.color[2] = rgb;
        if (face->packet)
        {
            const POLY_G4 *quad = (const POLY_G4 *)face->packet;
            for (uint32 corner = 0; corner < 4; ++corner)
            {
                const RGBC shade = quad->p[corner].rgbc;
                face->surface.color[corner] = ((uint32)shade.r << 16) | ((uint32)shade.g << 8) | shade.b;
            }
        }
        face->surface.clip[0] = face->surface.clip[1] = -32768;
        face->surface.clip[2] = face->surface.clip[3] = 32767;
        face->surface.blend = 1;
        face->surface.mask = 0;
        face->surface.palette_bucket = HD_DEPTH_BUCKETS;
        face->seen = 1;
    }
    hd_mission.engine_draws[hd_mission.engine_count++] = (HD_ENGINE_DRAW){faces, slot};
    hd_mission.engine_center = game_runtime.mission_view.center;
}

void hd_mission_capture_heat(uint32 slot, uint32 emitter, uint32 index, const VECTORF *point, uint32 pattern_row)
{
    if (!hd_mission.view_seen || slot >= MISSION_ACTOR_COUNT || emitter >= HD_ENGINE_EMITTERS || index >= HD_HEAT_SEGMENTS)
        return;
    HD_HEAT_SEGMENT *segment = &hd_mission.heat[slot][emitter][index];
    if (segment->seen || hd_mission.heat_count >= HD_HEAT_CAPACITY)
        return;
    segment->position[0] = segment->continuous ? segment->position[1] : *point;
    segment->position[1] = *point;
    segment->pattern_row[0] = segment->continuous ? segment->pattern_row[1] : (float)pattern_row;
    segment->pattern_row[1] = (float)pattern_row;
    segment->seen = 1;
    ++hd_mission.heat_count;
}

void hd_mission_capture_halo(uint32 slot, const SVECTOR *center, const SVECTOR rim[HD_HALO_SECTORS], uint32 first, const uint32 packets[HD_HALO_SECTORS], uint32 end)
{
    HD_HALO *halo = &hd_mission.halo;
    if (!hd_mission.view_seen || slot >= MISSION_ACTOR_COUNT || end <= first || halo->bytes)
        return;
    const uint8 *source = mission_native_packet_span(first, end - first);
    if (!source)
        return;
    sint32 continuous = halo->continuous && halo->slot == slot;
    memcpy(halo->points[0], halo->points[1], sizeof(halo->points[0]));
    memcpy(halo->points[1], rim, HD_HALO_SECTORS * sizeof(*rim));
    halo->points[1][HD_HALO_SECTORS] = *center;
    if (!continuous)
        memcpy(halo->points[0], halo->points[1], sizeof(halo->points[0]));
    for (uint32 i = 0; i < HD_HALO_SECTORS; ++i)
    {
        halo->sectors[i].packet = packets[i] ? source + (packets[i] - first) : NULL;
        halo->sectors[i].surface.observed = 0;
    }
    halo->center = game_runtime.mission_view.center;
    halo->first = source;
    halo->bytes = end - first;
    halo->slot = slot;
}

void hd_mission_forget_drift(uint32 slot)
{
    hd_mission.drift[slot].continuous = 0;
}

static HD_DRIFT *hd_capture_drift(uint32 slot, const uint32 position[3], const MATRIX *matrix, uint32 shift, uint32 first, uint32 end)
{
    if (!hd_mission.view_seen)
        return NULL;
    HD_DRIFT *drift = &hd_mission.drift[slot];
    const uint8 *source = mission_native_packet_span(first, end - first);
    if (!source || drift->packet)
        return NULL;
    memcpy(drift->position[0], drift->continuous ? drift->position[1] : position, sizeof(drift->position[0]));
    memcpy(drift->position[1], position, sizeof(drift->position[1]));
    if (matrix)
    {
        drift->transform[0] = drift->transform[1];
        float scale = 1.0f / (float)(4096u << shift);
        for (uint32 row = 0; row < 3; ++row)
            for (uint32 column = 0; column < 3; ++column)
                drift->transform[1].m[row][column] = matrix->m[row][column] * scale;
        if (!drift->continuous || !drift->has_basis)
            drift->transform[0] = drift->transform[1];
    }
    drift->has_basis = matrix != NULL;
    drift->surface.observed = 0;
    drift->packet = source;
    if (!hd_mission.drift_count)
        hd_mission.drift_first = source;
    hd_mission.drift_bytes = (size_t)((uintptr_t)source + (end - first) - (uintptr_t)hd_mission.drift_first);
    hd_mission.drift_order[hd_mission.drift_count++] = (uint16)slot;
    hd_mission.drift_center = game_runtime.mission_view.center;
    return drift;
}

void hd_mission_capture_drift(uint32 slot, const uint32 position[3], const MATRIX *matrix, uint32 shift, const SVECTOR *points, const RGBC *colors, uint32 count, uint32 first, uint32 end)
{
    HD_DRIFT *drift = count ? hd_capture_drift(slot, position, matrix, shift, first, end) : NULL;
    if (!drift)
        return;
    memcpy(drift->points, points, count * sizeof(*points));
    for (uint32 i = 0; i < count; ++i)
        drift->colors[i] = (uint32)colors[i].r << 16 | (uint32)colors[i].g << 8 | colors[i].b;
    drift->count = (uint8)count;
    drift->form = HD_DRIFT_DOTS;
    hd_mission.drift_primitives += count;
}

void hd_mission_capture_drift_sprite(uint32 slot, const uint32 position[3], const MATRIX *matrix, uint32 shift, const SVECTOR *points, uint32 first, uint32 end)
{
    HD_DRIFT *drift = hd_capture_drift(slot, position, matrix, shift, first, end);
    if (!drift)
        return;
    if (points)
        memcpy(drift->points, points, 3 * sizeof(*points));
    drift->form = HD_DRIFT_SPRITE;
    ++hd_mission.drift_primitives;
}

void hd_mission_capture_drift_billboard(uint32 slot, const uint32 position[3], uint32 size, XY offset, uint32 angle, float units_per_pixel, uint32 first, uint32 end)
{
    HD_DRIFT *drift = hd_capture_drift(EFFECT_DRIFT_SECONDARY_SLOTS + slot, position, NULL, 0, first, end);
    if (!drift)
        return;
    memcpy(drift->corners[0], drift->corners[1], sizeof(drift->corners[0]));
    const float cosine = rcos(angle) / 4096.0f, sine = rsin(angle) / 4096.0f;
    const sint32 width = (sint16)size, height = (sint16)(size >> 16u);
    const float half_x = (float)(width >> 1);
    const float top = (float)(height >> 1), bottom = (float)((height + (angle != 0)) >> 1);
    const float x[4] = {-half_x, half_x, -half_x, half_x};
    const float y[4] = {-top, -bottom, bottom, top};
    for (uint32 i = 0; i < 4; ++i)
    {
        float px = x[i] + offset.x, py = y[i] + offset.y;
        drift->corners[1][i][0] = (px * cosine - py * sine) * units_per_pixel;
        drift->corners[1][i][1] = (px * sine + py * cosine) * units_per_pixel;
    }
    if (!drift->continuous || drift->form != HD_DRIFT_BILLBOARD)
        memcpy(drift->corners[0], drift->corners[1], sizeof(drift->corners[0]));
    drift->form = HD_DRIFT_BILLBOARD;
    ++hd_mission.drift_primitives;
}

void hd_mission_forget_render_effect(uint32 slot)
{
    hd_mission.radial[slot].continuous = 0;
    hd_mission.render_mesh[slot].continuous = 0;
}

static void hd_include_render_packets(const uint8 *source, size_t bytes)
{
    if (!hd_mission.render_bytes)
        hd_mission.render_first = source;
    hd_mission.render_bytes = (size_t)((uintptr_t)source + bytes - (uintptr_t)hd_mission.render_first);
    hd_mission.render_center = game_runtime.mission_view.center;
}

static void hd_mission_capture_screen_effect(HD_SCREEN_EFFECT *effect, uint32 first, uint32 end)
{
    if (!hd_mission.view_seen || end <= first)
        return;
    size_t bytes = end - first;
    const uint8 *source = mission_native_packet_span(first, bytes);
    if (!source)
        return;
    effect->first = source;
    effect->bytes = bytes;
}

void hd_mission_capture_cockpit_effect(uint32 first, uint32 end)
{
    HD_SCREEN_EFFECT *effect = &hd_mission.cockpit_effect;
    hd_mission_capture_screen_effect(effect, first, end);
    if (effect->bytes)
        hd_include_render_packets(effect->first, effect->bytes);
}

void hd_mission_capture_cockpit_quad(uint32 packet, uint32 slot, uint32 kind, uint32 flip, const POINT_T points[4])
{
    if (!hd_mission.view_seen || slot >= HD_COCKPIT_QUADS)
        return;
    const void *address = mission_native_packet_span(packet, sizeof(POLY_FT4));
    if (!address)
        return;
    HD_SCREEN_EFFECT *effect = &hd_mission.cockpit_effect;
    const uint32 bit = 1u << slot;
    if (effect->pose_mask & bit)
        return;
    const sint32 continuous = (effect->previous_mask & bit) && effect->pose[slot].kind == kind;
    for (uint32 i = 0; i < 4; ++i)
    {
        const XY previous = continuous ? effect->pose[slot].points[i] : points[i].xy;
        effect->pose[slot].rewind[i][0] = (float)(previous.x - points[i].xy.x);
        effect->pose[slot].rewind[i][1] = (float)(previous.y - points[i].xy.y);
        effect->pose[slot].points[i] = points[i].xy;
    }
    effect->pose[slot].packet = address;
    effect->pose[slot].kind = kind;
    effect->pose[slot].flip = flip & 1u;
    effect->pose_mask |= bit;
}

void hd_mission_capture_scene_halo(const VECTORF *direction, uint32 color)
{
    if (!hd_mission.view_seen)
        return;
    hd_mission.scene_halo.direction = *direction;
    hd_mission.scene_halo.color = color;
    hd_mission.scene_halo.tick = game_runtime.frame_counter;
}

void hd_mission_exclude_scene_halo_packets(uint32 first, uint32 end)
{
    if (!hd_mission.view_seen || end <= first)
        return;
    hd_mission.scene_halo.first = mission_native_packet_span(first, end - first);
    hd_mission.scene_halo.bytes = hd_mission.scene_halo.first ? end - first : 0;
}

void hd_mission_capture_flare(const VECTORF *direction, const VECTORF disk[4], uint32 flags, sint32 ground)
{
    if (!hd_mission.view_seen)
        return;
    hd_mission.flare.direction = *direction;
    memcpy(hd_mission.flare.disk, disk, sizeof(hd_mission.flare.disk));
    hd_mission.flare.flags = flags;
    hd_mission.flare.ground = ((float)ground - 3670016.0f) / 4096.0f;
}

void hd_mission_exclude_flare_packets(uint32 first, uint32 end)
{
    if (!hd_mission.view_seen || end <= first)
        return;
    size_t bytes = end - first;
    const uint8 *source = mission_native_packet_span(first, bytes);
    if (!source)
        return;
    /* the foreground packets immediately follow any background sprites */
    if (!hd_mission.flare_bytes)
        hd_mission.flare_packets = source;
    hd_mission.flare_bytes += bytes;
}

static void hd_capture_local_quad_pose(HD_LOCAL_QUAD *quad, uint8 form, uint16 size, const SVECTOR corners[4])
{
    const SVECTOR *previous = &quad->corners[1][0];
    sint32 wrap = form == HD_LOCAL_WEATHER ? 0x4000 : 0x2000;
    /* restart history when the native noise grid wraps */
    sint32 continuous = quad->continuous && quad->form == form && abs(corners[0].vx - previous->vx) < wrap && abs(corners[0].vy - previous->vy) < wrap && abs(corners[0].vz - previous->vz) < wrap;
    memcpy(quad->corners[0], continuous ? quad->corners[1] : corners, sizeof(quad->corners[0]));
    memcpy(quad->corners[1], corners, sizeof(quad->corners[1]));
    quad->size[0] = continuous ? quad->size[1] : size;
    quad->size[1] = size;
    quad->form = form;
}

static void hd_mission_capture_local_quad(uint32 slot, uint32 bucket, uint32 packet, uint8 form, uint16 size, const SVECTOR corners[4])
{
    if (!hd_mission.view_seen || hd_mission.local_quad_count >= HD_LOCAL_QUAD_CAPACITY)
        return;
    const void *source = mission_native_packet_span(packet, sizeof(POLY_FT4));
    if (!source)
        return;
    HD_LOCAL_QUAD *quad = &hd_mission.local_quads[slot];
    hd_capture_local_quad_pose(quad, form, size, corners);
    quad->bucket = (uint16)bucket;
    quad->packet = source;
    hd_mission.local_quad_order[hd_mission.local_quad_count++] = quad;
}

void hd_mission_capture_weather(uint32 layer, uint32 sample, uint32 variant, uint16 page, uint32 color, const SVECTOR corners[4])
{
    if (!hd_mission.view_seen || layer >= HD_WEATHER_LAYERS || sample >= HD_WEATHER_SAMPLES ||
        hd_mission.local_source_count >= HD_LOCAL_QUAD_CAPACITY)
        return;
    HD_LOCAL_QUAD *quad = &hd_mission.local_quads[layer * HD_WEATHER_SAMPLES + sample];
    if (quad->halves)
        return;
    hd_capture_local_quad_pose(quad, HD_LOCAL_WEATHER, 0, corners);
    quad->source_color = color;
    quad->weather_page = page;
    quad->weather_variant = (uint8)variant;
    quad->weather_layer = (uint8)layer;
    quad->halves = 3;
    hd_mission.local_quad_center = game_runtime.mission_view.center;
    hd_mission.local_source_order[hd_mission.local_source_count++] = quad;
}

void hd_mission_capture_detail_strip(uint32 slot, uint32 packet, uint16 focal, const SVECTOR points[3])
{
    if (slot < HD_DETAIL_STRIPS)
    {
        const SVECTOR corners[4] = {points[0], points[1], points[2], {0}};
        hd_mission_capture_local_quad(HD_WEATHER_CAPACITY + slot, 28, packet, HD_LOCAL_STRIP, focal, corners);
    }
}

void hd_mission_capture_detail_billboard(uint32 slot, uint32 color, const SVECTOR *center)
{
    if (!hd_mission.view_seen || slot >= UINT8_MAX || hd_mission.local_source_count >= HD_LOCAL_QUAD_CAPACITY)
        return;
    HD_LOCAL_QUAD *quad = &hd_mission.local_quads[HD_DETAIL_SPRITE_START + slot];
    if (quad->halves)
        return;
    const SVECTOR corners[4] = {*center, *center, *center, *center};
    hd_capture_local_quad_pose(quad, HD_LOCAL_BILLBOARD, 0, corners);
    quad->source_color = color;
    quad->bucket = 28;
    quad->halves = 3;
    hd_mission.local_quad_center = game_runtime.mission_view.center;
    hd_mission.local_source_order[hd_mission.local_source_count++] = quad;
}

void hd_mission_capture_detail_plane(uint32 slot, uint32 packet, uint32 bucket, const SVECTOR corners[4])
{
    if (slot < UINT8_MAX)
        hd_mission_capture_local_quad(HD_DETAIL_SPRITE_START + slot, bucket, packet, HD_LOCAL_PLANE, 0, corners);
}

void hd_mission_add_local_quad_packets(uint32 first, uint32 end)
{
    if (!hd_mission.view_seen || end <= first)
        return;
    size_t bytes = end - first;
    const void *source = mission_native_packet_span(first, bytes);
    if (!source)
        return;
    /* weather and detail strips emit consecutively */
    if (!hd_mission.local_quad_bytes)
        hd_mission.local_quad_packets = source;
    hd_mission.local_quad_bytes += bytes;
    hd_mission.local_quad_center = game_runtime.mission_view.center;
}

void hd_mission_capture_detail_line_start(uint32 slot, const VECTOR *position)
{
    if (!hd_mission.view_seen || slot >= HD_DETAIL_LINE_CAPACITY)
        return;
    HD_DETAIL_LINE *line = &hd_mission.detail_lines[slot];
    memcpy(line->endpoints[0], line->endpoints[1], sizeof(line->endpoints[0]));
    line->endpoints[1][0] = (VECTORF){(float)position->vx, (float)position->vy, (float)position->vz};
}

void hd_mission_capture_detail_line_ends(uint32 first_slot, const SVECTOR points[3], const MATRIX *view)
{
    if (!hd_mission.view_seen || first_slot > HD_DETAIL_LINE_CAPACITY - HD_DETAIL_LINES_PER_GROUP)
        return;
    for (uint32 i = 0; i < HD_DETAIL_LINES_PER_GROUP; ++i)
    {
        const SVECTOR *point = &points[i];
        float position[3];
        for (uint32 axis = 0; axis < 3; ++axis)
            position[axis] = view->t[axis] + (view->m[axis][0] * point->vx + view->m[axis][1] * point->vy + view->m[axis][2] * point->vz) / 4096.0f;
        HD_DETAIL_LINE *line = &hd_mission.detail_lines[first_slot + i];
        line->endpoints[1][1] = (VECTORF){position[0], position[1], position[2]};
        const VECTORF *a = &line->endpoints[0][0], *b = &line->endpoints[1][0];
        /* a wrapped noise point starts a new streak */
        if (!line->continuous || fabsf(a->vx - b->vx) >= 4096.0f || fabsf(a->vy - b->vy) >= 4096.0f || fabsf(a->vz - b->vz) >= 4096.0f)
            memcpy(line->endpoints[0], line->endpoints[1], sizeof(line->endpoints[0]));
    }
    hd_mission.detail_line_count = first_slot + HD_DETAIL_LINES_PER_GROUP;
}

void hd_mission_set_detail_line_packets(uint32 first, uint32 line_start, uint32 end, uint32 bucket)
{
    if (!hd_mission.view_seen || end <= line_start || line_start < first)
        return;
    hd_mission.detail_line_packets = mission_native_packet_span(line_start, end - line_start);
    hd_mission.detail_tint_packet = first < line_start ? mission_native_packet_span(first, sizeof(TILE)) : NULL;
    hd_mission_add_local_quad_packets(first, end);
    if (hd_mission.detail_line_bucket != bucket)
        for (uint32 i = 0; i < hd_mission.detail_line_count; ++i)
        {
            HD_DETAIL_LINE *line = &hd_mission.detail_lines[i];
            memcpy(line->endpoints[0], line->endpoints[1], sizeof(line->endpoints[0]));
        }
    hd_mission.detail_line_bucket = bucket;
}

void hd_mission_capture_radial(uint32 slot, const uint32 position[3], float outer, float inner, uint32 sectors, uint32 bucket, uint32 first, uint32 end)
{
    if (!hd_mission.view_seen)
        return;
    const uint8 *source = mission_native_packet_span(first, end - first);
    HD_RADIAL *radial = &hd_mission.radial[slot];
    if (!source || radial->packet)
        return;
    memcpy(radial->position[0], radial->continuous ? radial->position[1] : position, sizeof(radial->position[0]));
    memcpy(radial->position[1], position, sizeof(radial->position[1]));
    radial->radius[0][0] = radial->continuous ? radial->radius[1][0] : outer;
    radial->radius[0][1] = radial->continuous ? radial->radius[1][1] : inner;
    radial->radius[1][0] = outer;
    radial->radius[1][1] = inner;
    radial->bucket = (uint16)bucket;
    radial->sectors = (uint8)sectors;
    radial->annulus = inner > 0;
    radial->packet = source;
    radial->surface.observed = 0;
    hd_include_render_packets(source, end - first);
    hd_mission.radial_order[hd_mission.radial_count++] = (uint8)slot;
    hd_mission.radial_sectors += sectors ? sectors : 1;
}

void hd_mission_capture_render_mesh(uint32 slot, const uint32 position[3], const MATRIX *rotation, sint32 scale, uint32 color, const HD_RENDER_MESH_SECTOR sectors[HD_RENDER_MESH_SECTORS], uint32 end)
{
    HD_RENDER_MESH_POSE *pose = &hd_mission.render_mesh[slot];
    if (!hd_mission.view_seen || pose->seen)
        return;
    uint32 first = 0;
    for (uint32 i = 0; i < HD_RENDER_MESH_SECTORS && !first; ++i)
        first = sectors[i].packet;
    if (!first)
        return;
    const uint8 *source = mission_native_packet_span(first, end - first);
    if (!source)
        return;
    memcpy(pose->position[0], pose->continuous ? pose->position[1] : position, sizeof(pose->position[0]));
    memcpy(pose->position[1], position, sizeof(pose->position[1]));
    MATRIXF matrix;
    for (uint32 row = 0; row < 3; ++row)
        for (uint32 col = 0; col < 3; ++col)
            matrix.m[row][col] = rotation->m[row][col] / 4096.0f;
    QUATF current;
    MatrixQuatf(&matrix, &current);
    pose->rotation[0] = pose->continuous ? pose->rotation[1] : current;
    pose->rotation[1] = current;
    pose->scale[0] = pose->continuous ? pose->scale[1] : (float)scale;
    pose->scale[1] = (float)scale;
    pose->seen = 1;
    hd_include_render_packets(source, end - first);
    for (uint32 i = 0; i < HD_RENDER_MESH_SECTORS; ++i)
    {
        if (!sectors[i].packet)
            continue;
        HD_RENDER_MESH_DRAW *draw = &hd_mission.render_mesh_draws[hd_mission.render_mesh_count++];
        draw->surface.observed = 0;
        draw->surface.color[0] = draw->surface.color[2] = 0;
        draw->surface.color[1] = draw->surface.color[3] = color;
        draw->packet = source + (sectors[i].packet - first);
        draw->bucket = (uint16)sectors[i].bucket;
        draw->slot = (uint8)slot;
        draw->sector = (uint8)i;
    }
}

void hd_mission_forget_segment(uint32 slot)
{
    hd_mission.segments[slot].continuous = 0;
}

void hd_mission_capture_segment(uint32 slot, const VECTOR points[2], const XY centers[2], float scale, uint32 bucket, const HD_SEGMENT_SOURCE layers[HD_SEGMENT_LAYERS], uint32 end)
{
    if (!hd_mission.view_seen)
        return;
    uint32 starts[HD_SEGMENT_LAYERS] = {0}, lasts[HD_SEGMENT_LAYERS] = {0};
    uint32 first = 0;
    for (uint32 layer = 0; layer < HD_SEGMENT_LAYERS; ++layer)
        for (uint32 i = 0; i < HD_SEGMENT_QUADS; ++i)
        {
            uint32 packet = layers[layer].packet[i];
            if (!packet)
                continue;
            if (!first)
                first = packet;
            if (!starts[layer])
                starts[layer] = packet;
            lasts[layer] = packet;
        }
    const uint8 *source = first ? mission_native_packet_span(first, end - first) : NULL;
    if (!source)
        return;
    HD_SEGMENT *segment = &hd_mission.segments[slot];
    const HD_WORLD_POSE camera = hd_world_pose(&hd_mission.source_camera);
    MATRIXF rotation;
    QuatMatrixf(&camera.rotation, &rotation);
    memcpy(segment->position[0], segment->position[1], sizeof(segment->position[0]));
    for (uint32 i = 0; i < 2; ++i)
    {
        VECTORF eye = {points[i].vx * scale, points[i].vy * scale, points[i].vz * scale}, world;
        ApplyMatrixf(&rotation, &eye, &world);
        const float position[3] = {world.vx, world.vy, world.vz};
        for (uint32 axis = 0; axis < 3; ++axis)
        {
            double offset = position[axis] * 4096.0;
            sint32 rounded = (sint32)(offset + (offset < 0.0 ? -0.5 : 0.5));
            segment->position[1][i][axis] = camera.position[axis] + (uint32)rounded;
        }
    }
    if (!segment->continuous)
        memcpy(segment->position[0], segment->position[1], sizeof(segment->position[0]));
    segment->bucket = (uint16)bucket;
    hd_include_render_packets(source, end - first);
    const float focal = hd_mission.projection.distance;
    for (uint32 layer = 0; layer < HD_SEGMENT_LAYERS; ++layer)
    {
        HD_SEGMENT_LAYER *target = &segment->layer[layer];
        uint32 circle = layers[layer].circle;
        for (uint32 i = 0; i < HD_SEGMENT_QUADS; ++i)
        {
            uint32 packet = layers[layer].packet[i];
            if (!packet)
                continue;
            const POLY_G4 *quad = (const POLY_G4 *)(source + (packet - first));
            HD_SEGMENT_DRAW *draw = &target->draws[i];
            uint32 bit = 1u << i;
            uint32 second = circle ? (circle == 2 ? 15u : 0u) : (i < 3 ? 0u : i < 6 ? 15u : 10u);
            memcpy(draw->offset[0], draw->offset[1], sizeof(draw->offset[0]));
            for (uint32 j = 0; j < 4; ++j)
            {
                uint32 anchor = (second >> j) & 1u;
                float units = points[anchor].vz * scale / focal;
                draw->offset[1][j][0] = (quad->p[j].xy.x - centers[anchor].x) * units;
                draw->offset[1][j][1] = (quad->p[j].xy.y - centers[anchor].y) * units;
            }
            if (!segment->continuous || !(target->previous & bit) || target->circle != circle)
                memcpy(draw->offset[0], draw->offset[1], sizeof(draw->offset[0]));
            draw->surface.observed = 0;
            draw->slot = (uint8)slot;
            draw->second = (uint8)second;
            draw->packet = quad;
            draw->order = source + (starts[layer] - first) + (lasts[layer] - packet);
            target->seen |= (uint8)bit;
            hd_mission.segment_draws[hd_mission.segment_count++] = draw;
        }
        target->circle = (uint8)circle;
    }
}

sint32 hd_mission_begin_far_terrain(void)
{
    if (!hd_mission.view_seen)
        return 0;
    hd_mission.far_terrain_seen = 1;
    const uint32 revision = scene_texture_region_revision();
    HD_MESH *mesh = &hd_mission.far_terrain;
    if (mesh->count && hd_mission.far_terrain_revision == revision)
        return 0;
    hd_mission.far_terrain_revision = revision;
    vid_mesh_free(mesh->geometry);
    mesh->geometry = NULL;
    mesh->count = mesh->mip_count = 0;
    return 1;
}

void hd_mission_end_far_terrain(void)
{
    HD_MESH *mesh = &hd_mission.far_terrain;
    if (mesh->geometry)
    {
        vid_mesh_commit(mesh->geometry);
        vid_mesh_static(mesh->geometry);
    }
}

void hd_mission_capture_far_terrain(const VECTORF corners[4], const uint32 colors[4], const uint32 uv[3], const float edge[4])
{
    HD_MESH *mesh = &hd_mission.far_terrain;
    if (!hd_mission.view_seen || mesh->count >= HD_FAR_TERRAIN_VERTICES || (colors[0] & 0x02000000u))
        return;
    if (!mesh->geometry)
        mesh->geometry = vid_mesh_create_16(HD_FAR_TERRAIN_VERTICES);
    if (!mesh->geometry)
        return;
    VID_VERTEX16 *vertices = vid_mesh_data_16(mesh->geometry) + mesh->count;
    memset(vertices, 0, 6 * sizeof(*vertices));
    const SVECTOR origin[4] = {0};
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    hd_write_face(mesh, vertices, origin, colors, uv, 4);
    for (uint32 i = 0; i < 6; ++i)
    {
        const VECTORF *point = &corners[order[i]];
        vertices[i].extra[0] = point->vx;
        vertices[i].extra[1] = point->vy;
        vertices[i].extra[2] = point->vz;
        vertices[i].extra[3] = edge ? edge[order[i]] : 1.0f;
        vertices[i].tex[2] |= HD_DRAW_FAR_TERRAIN;
    }
    hd_static_mip_span(mesh, vertices, mesh->count, 6u);
    mesh->count += 6;
}

void hd_mission_end_step(void)
{
    if (!hd_mission.step_open)
        return;
    hd_mission.step_open = 0;
    hd_publish_fog_palette();
    hd_mission.sky_tunnel.continuous = hd_mission.sky_tunnel.count != 0 ||
        (hd_mission.sky_mode_four.seen && hd_mission.sky_mode_four.part == HD_SKY_MODE_FOUR_SOURCE);
    hd_mission.sky_slices.continuous = hd_mission.sky_slices.focal && hd_mission.sky_geometry_count;
    hd_mission.horizon.published = hd_mission.horizon.seen;
    hd_mission.sky_noise.continuous = hd_mission.sky_noise.frame[hd_mission.sky_noise.bank].point_count != 0;
    hd_mission.sky_noise.anchor = NULL;
    hd_mission.hud_first = NULL;
    hd_mission.shake_bar_bytes = 0;
    hd_mission.sky_packets = NULL;
    hd_mission.sky_bytes = 0;
    hd_mission.feedback_packets = NULL;
    hd_mission.feedback_bytes = 0;
    hd_mission.screen_feedback_packets = NULL;
    hd_mission.screen_feedback_bytes = 0;
    hd_mission.screen_packet_count = 0;
    hd_mission.particle_bytes = 0;
    hd_mission.trail_bytes = 0;
    hd_mission.local_quad_bytes = 0;
    for (uint32 i = 0; i < HD_LOCAL_QUAD_CAPACITY; ++i)
        hd_mission.local_quads[i].continuous = hd_mission.local_quads[i].halves != 0;
    for (uint32 i = 0; i < HD_DETAIL_LINE_CAPACITY; ++i)
        hd_mission.detail_lines[i].continuous = hd_mission.detail_lines[i].observed;
    for (uint32 family = 0; family < HD_TRAIL_FAMILIES; ++family)
        for (uint32 group = 0; group < HD_TRAIL_GROUPS; ++group)
            for (uint32 i = 0; i < HD_TRAIL_SECTIONS; ++i)
            {
                HD_TRAIL_SECTION *section = &hd_mission.trail_sections[family][group][i];
                section->published = section->seen;
                section->seen = 0;
            }
    for (uint32 i = 0; i < PARTICLE_CAPACITY; ++i)
    {
        HD_MISSION_PARTICLE *particle = &hd_mission.particles[i];
        particle->continuous = particle->seen;
    }
    hd_mission.view_valid = hd_mission.view_seen;
    hd_mission.view_seen = 0;
    hd_mission.halo.continuous = hd_mission.halo.bytes != 0;
    for (uint32 i = 0; i < HD_DRIFT_SLOTS; ++i)
        hd_mission.drift[i].continuous = hd_mission.drift[i].packet != NULL;
    for (uint32 i = 0; i < EFFECT_RENDER_CAPACITY; ++i)
    {
        hd_mission.radial[i].continuous = hd_mission.radial[i].packet != NULL;
        hd_mission.render_mesh[i].continuous = hd_mission.render_mesh[i].seen;
    }
    for (uint32 i = 0; i < EFFECT_SEGMENT_CAPACITY; ++i)
    {
        HD_SEGMENT *segment = &hd_mission.segments[i];
        segment->continuous = 0;
        for (uint32 layer = 0; layer < HD_SEGMENT_LAYERS; ++layer)
        {
            segment->layer[layer].previous = segment->layer[layer].seen;
            segment->continuous |= segment->layer[layer].seen != 0;
        }
    }
    for (uint32 i = 0; i < HD_MISSION_OBJECT_CAPACITY; ++i)
    {
        HD_MISSION_OBJECT *object = &hd_mission.objects[i];
        if (!object->seen && object->mesh)
        {
            hd_release_object_mesh(object->mesh);
            *object = (HD_MISSION_OBJECT){0};
        }
    }
    for (uint32 i = 0; i < MISSION_ACTOR_COUNT; ++i)
    {
        if (!hd_mission.aircraft[i].seen && hd_mission.aircraft[i].parts[0].model)
            hd_release_aircraft(&hd_mission.aircraft[i]);
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
                hd_mission.engines[i][emitter][j].continuous = hd_mission.engines[i][emitter][j].seen;
            for (uint32 j = 0; j < HD_HEAT_SEGMENTS; ++j)
                hd_mission.heat[i][emitter][j].continuous = hd_mission.heat[i][emitter][j].seen;
        }
    }
    hd_feedback_capture();
}

static void hd_set_aircraft_sun(const VECTORF *sun, const float color[3], float data[HD_DRAW_VECTORS][4])
{
    data[19][0] = sun->vx;
    data[19][1] = sun->vy;
    data[19][2] = sun->vz;
    data[19][3] = 3.0f;
    for (uint32 channel = 0; channel < 3; ++channel)
        data[20][channel] = color[channel] > 0.0f ? color[channel] : 0.0f;
}

static sint32 hd_mission_draw_meshes(float phase, float data[HD_DRAW_VECTORS][4])
{
    float sprite_data[HD_DRAW_VECTORS][4];
    memcpy(sprite_data, data, sizeof(sprite_data));
    sprite_data[4][2] = hd_mission.sprite_depth_cue[0];
    sprite_data[4][3] = hd_mission.sprite_depth_cue[1];
    sprite_data[5][0] = hd_mission.projection.distance * 65536.0f;
    sprite_data[5][1] = 131.0f;
    sint32 drawn = 0;
    for (uint32 i = 0; i < hd_mission.object_count; ++i)
    {
        const HD_MISSION_OBJECT *object = &hd_mission.objects[hd_mission.object_order[i]];
        HD_POSE pose = hd_view_pose(hd_mission.camera, object->pose, object->level, phase);
        data[19][3] = 0.0f;
        if (object->aircraft)
        {
            QUATF rotation;
            SlerpQuatf(&object->pose[0].rotation, &object->pose[1].rotation, phase, &rotation);
            rotation.x = -rotation.x;
            rotation.y = -rotation.y;
            rotation.z = -rotation.z;
            MATRIXF inverse;
            QuatMatrixf(&rotation, &inverse);
            VECTORF sun;
            ApplyMatrixf(&inverse, &hd_mission.mission_sun, &sun);
            if (NormalizeVectorf(&sun, &sun) >= 0.1f)
                hd_set_aircraft_sun(&sun, hd_mission.mission_sun_color, data);
        }
        float (*object_data)[4] = object->sprite ? sprite_data : data;
        object_data[15][1] = (float)object->morph_row;
        object_data[14][0] = object->morph[0] + phase * (object->morph[1] - object->morph[0]);
        const HD_BUCKET_FACE *faces = object->palette.count ? hd_mission.depth_palette.faces + object->palette.first : NULL;
        if (!hd_submit_geometry(hd_mission.renderer, object->mesh, &pose, object_data, faces, object->palette.count))
            return -1;
        ++drawn;
    }
    data[15][1] = data[14][0] = 0.0f;
    data[19][3] = 0.0f;
    return drawn;
}

static HD_POSE hd_mission_aircraft_pose(const HD_AIRCRAFT *aircraft, float phase)
{
    if (!aircraft->view_relative)
        return hd_view_pose(hd_mission.camera, aircraft->pose, aircraft->level, phase);
    const HD_POSE *previous = &aircraft->relative_pose[0], *current = &aircraft->relative_pose[1];
    const float rest = 1.0f - phase;
    HD_POSE pose = *current;
    SlerpQuatf(&previous->rotation, &current->rotation, phase, &pose.rotation);
    pose.translation.vx = previous->translation.vx * rest + current->translation.vx * phase;
    pose.translation.vy = previous->translation.vy * rest + current->translation.vy * phase;
    pose.translation.vz = previous->translation.vz * rest + current->translation.vz * phase;
    return pose;
}

static float hd_aircraft_sun(const HD_POSE *pose, float phase, VECTORF *sun)
{
    MATRIXF view, model;
    VECTORF view_sun;
    hd_effect_view(phase, &view);
    ApplyMatrixf(&view, &hd_mission.mission_sun, &view_sun);
    QuatMatrixf(&pose->rotation, &model);
    TransposeMatrixf(&model, &model);
    ApplyMatrixf(&model, &view_sun, sun);
    return NormalizeVectorf(sun, sun);
}

typedef struct
{
    uint16 row[2];
    float weight[2];
} HD_MORPH;

static HD_MORPH hd_aircraft_morph(const HD_AIRCRAFT *aircraft, uint32 part, float phase)
{
    HD_MORPH morph = {0};
    if (part < 2)
        return morph;
    float controls[4];
    for (uint32 axis = 0; axis < 4; ++axis)
        controls[axis] = aircraft->controls[0][axis] + phase * (aircraft->controls[1][axis] - aircraft->controls[0][axis]);
    if (part == 2)
    {
        const float first = fabsf(controls[0]), second = fabsf(controls[1]);
        const float major = fmaxf(first, second);
        const float mix = major == 0.0f ? 0.5f : first >= second ? second * 0.5f / major : 1.0f - first * 0.5f / major;
        const float weight = fminf(1.0f, (first + second) * fmaxf(mix, 1.0f - mix));
        morph.row[0] = aircraft->morph_rows[controls[0] < 0.0f ? 2u : 1u];
        morph.row[1] = aircraft->morph_rows[controls[1] < 0.0f ? 4u : 3u];
        morph.weight[0] = (1.0f - mix) * weight;
        morph.weight[1] = mix * weight;
    }
    else
    {
        morph.row[0] = aircraft->morph_rows[part == 3 ? 6u : controls[2] < 0.0f ? 9u : 8u];
        morph.weight[0] = fminf(1.0f, fabsf(controls[part == 3 ? 3u : 2u]));
    }
    return morph;
}

static void hd_morph_uniforms(const HD_MORPH *morph, float data[HD_DRAW_VECTORS][4])
{
    for (uint32 i = 0; i < 2; ++i)
    {
        data[15][1 + i] = (float)morph->row[i];
        data[14][i] = morph->weight[i];
    }
}

static sint32 hd_fit_aircraft_shadow(const HD_AIRCRAFT *aircraft, const VECTORF *sun, float phase, float projection[3][4])
{
    VECTORF right = fabsf(sun->vy) < 0.9f ? (VECTORF){sun->vz, 0.0f, -sun->vx} : (VECTORF){0.0f, -sun->vz, sun->vy};
    NormalizeVectorf(&right, &right);
    const float basis[3][3] = {
        {right.vx, right.vy, right.vz},
        {sun->vy * right.vz - sun->vz * right.vy, sun->vz * right.vx - sun->vx * right.vz, sun->vx * right.vy - sun->vy * right.vx},
        {-sun->vx, -sun->vy, -sun->vz},
    };
    const float (*targets)[4] = (const float (*)[4])vid_tex_data(hd_mission.renderer->morph);
    float low[3] = {INFINITY, INFINITY, INFINITY};
    float high[3] = {-INFINITY, -INFINITY, -INFINITY};
    for (uint32 i = 0; i < HD_AIRCRAFT_PARTS; ++i)
    {
        const HD_MESH *mesh = aircraft->parts[i].mesh;
        if (!mesh)
            continue;
        const HD_MORPH morph = hd_aircraft_morph(aircraft, i, phase);
        for (uint32 j = 0; j < mesh->point_count; ++j)
        {
            const SVECTOR *point = &mesh->points[j];
            if (!point->pad)
                continue;
            float base[3] = {(float)point->vx, (float)point->vy, (float)point->vz};
            float position[3] = {base[0], base[1], base[2]};
            for (uint32 target = 0; target < 2; ++target)
                if (morph.row[0] && morph.row[target])
                    for (uint32 axis = 0; axis < 3; ++axis)
                        position[axis] += (targets[morph.row[target] * HD_MORPH_WIDTH + j][axis] - base[axis]) * morph.weight[target];
            for (uint32 axis = 0; axis < 3; ++axis)
            {
                float value = basis[axis][0] * position[0] + basis[axis][1] * position[1] + basis[axis][2] * position[2];
                low[axis] = fminf(low[axis], value);
                high[axis] = fmaxf(high[axis], value);
            }
        }
    }
    if (low[0] > high[0])
        return 0;
    const float padding = 4.0f;
    const float depth_pad = padding * fmaxf(high[0] - low[0], high[1] - low[1]) / HD_AIRCRAFT_SHADOW_SIZE;
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        const float span = fmaxf(high[axis] - low[axis], 1.0f);
        const float texel = span / (HD_AIRCRAFT_SHADOW_SIZE - 2.0f * padding);
        float center = (low[axis] + high[axis]) * 0.5f;
        if (axis < 2)
            center = floorf(center / texel + 0.5f) * texel;
        const float scale = 2.0f / (span + 2.0f * (axis < 2 ? padding * texel : depth_pad));
        for (uint32 j = 0; j < 3; ++j)
            projection[axis][j] = basis[axis][j] * scale;
        projection[axis][3] = -center * scale;
    }
    return 1;
}

sint32 hd_mission_prepare_aircraft_shadow(float phase, uint32 texture_window)
{
    HD_RENDERER *renderer = hd_mission.renderer;
    const HD_AIRCRAFT *player = &hd_mission.aircraft[0];
    if (!hd_mission.view_valid || !player->seen || !renderer->aircraft_caster)
        return 0;
    phase = phase < 0.0f ? 0.0f : phase > 1.0f ? 1.0f : phase;
    if (hd_mission.shadow_ready && hd_mission.shadow_phase == phase && hd_mission.shadow_window == texture_window)
        return 1;
    hd_mission.shadow_ready = 0;
    VECTORF sun;
    const HD_POSE pose = hd_mission_aircraft_pose(player, phase);
    if (hd_aircraft_sun(&pose, phase, &sun) < 0.1f)
        return 0;
    float projection[3][4];
    if (!hd_fit_aircraft_shadow(player, &sun, phase, projection))
        return 0;
    hd_sync_vram(renderer);
    if (!vid_begin(0, 0, 0))
        return 0;
    if (!vid_target_select_depth_layer(renderer->aircraft_shadow, 0))
        goto failed;
    float data[HD_DRAW_VECTORS][4] = {0};
    memcpy(data + 16, projection, sizeof(projection));
    data[4][0] = (float)(texture_window & 0xFFFFFu);
    data[13][2] = hd_palette_band(renderer, player->palette_bucket);
    data[19][3] = 1.0f;
    vid_viewport((VID_RECT){0, 0, HD_AIRCRAFT_SHADOW_SIZE, HD_AIRCRAFT_SHADOW_SIZE});
    vid_pass(renderer->aircraft_caster);
    for (uint32 i = 0; i < HD_AIRCRAFT_PARTS; ++i)
    {
        const HD_MORPH morph = hd_aircraft_morph(player, i, phase);
        hd_morph_uniforms(&morph, data);
        vid_uniforms(data[0], HD_DRAW_VECTORS);
        const HD_MESH *mesh = player->parts[i].mesh;
        if (mesh && !vid_submit(mesh->geometry, NULL, 0, mesh->count))
            goto failed;
    }
    if (!vid_end())
        return 0;
    memcpy(hd_mission.shadow_projection, projection, sizeof(projection));
    hd_mission.shadow_phase = phase;
    hd_mission.shadow_window = texture_window;
    hd_mission.shadow_ready = 1;
    return 1;

failed:
    vid_cancel();
    return 0;
}

static sint32 hd_mission_draw_aircraft(float phase, float data[HD_DRAW_VECTORS][4])
{
    sint32 drawn = 0;
    for (uint32 i = 0; i < hd_mission.aircraft_count; ++i)
    {
        uint32 slot = hd_mission.aircraft_order[i];
        const HD_AIRCRAFT *aircraft = &hd_mission.aircraft[slot];
        HD_POSE pose = hd_mission_aircraft_pose(aircraft, phase);
        float scale = (float)(1u << aircraft->mesh_level) / (float)(1u << aircraft->level);
        pose.translation.vx *= scale;
        pose.translation.vy *= scale;
        pose.translation.vz *= scale;
        pose.scale /= scale;
        memcpy(data + HD_LIGHT_FIRST, aircraft->lighting, sizeof(aircraft->lighting));
        data[13][2] = hd_palette_band(hd_mission.renderer, aircraft->palette_bucket);
        VECTORF sun;
        sint32 lit = hd_aircraft_sun(&pose, phase, &sun) >= 0.1f;
        data[19][3] = 0.0f;
        if (lit)
        {
            float color[3];
            for (uint32 channel = 0; channel < 3; ++channel)
                color[channel] = aircraft->lighting[3u + channel][0];
            hd_set_aircraft_sun(&sun, color, data);
            if (slot == 0 && hd_mission.shadow_ready && hd_mission.shadow_phase == phase && hd_mission.shadow_window == (uint32)data[4][0])
            {
                memcpy(data + 16, hd_mission.shadow_projection, sizeof(hd_mission.shadow_projection));
                data[19][3] = 2.0f;
                data[20][3] = 1.0f / HD_AIRCRAFT_SHADOW_SIZE;
            }
        }
        for (uint32 part = 0; part < HD_AIRCRAFT_PARTS; ++part)
        {
            const HD_MESH *mesh = aircraft->parts[part].mesh;
            if (!mesh)
                continue;
            const HD_MORPH morph = hd_aircraft_morph(aircraft, part, phase);
            hd_morph_uniforms(&morph, data);
            if (!hd_submit_geometry(hd_mission.renderer, mesh, &pose, data, NULL, 0))
                return -1;
            ++drawn;
        }
    }
    data[15][1] = data[15][2] = data[14][0] = data[14][1] = 0.0f;
    data[13][2] = 0.0f;
    data[19][3] = 0.0f;
    return drawn;
}

static void hd_terrain_translation(const MATRIXF *view, const uint32 world[3], const float motion[3], VECTORF *translation)
{
    const uint32 *camera = hd_mission.camera[1].position;
    const VECTORF relative = {
        ((float)(sint32)(world[0] - camera[0]) + motion[0]) / 4096.0f,
        ((float)(sint32)(world[1] - camera[1]) + motion[1]) / 4096.0f,
        ((float)(sint32)(world[2] - camera[2]) + motion[2]) / 4096.0f,
    };
    ApplyMatrixf(view, &relative, translation);
}

static sint32 hd_mission_draw_terrain(float phase, float data[HD_DRAW_VECTORS][4], uint32 parts)
{
    const HD_WORLD_POSE *camera = hd_mission.camera;
    MATRIXF view;
    HD_POSE pose = {0};
    SlerpQuatf(&camera[0].rotation, &camera[1].rotation, phase, &pose.rotation);
    pose.rotation.x = -pose.rotation.x;
    pose.rotation.y = -pose.rotation.y;
    pose.rotation.z = -pose.rotation.z;
    pose.scale = 1.0f;
    QuatMatrixf(&pose.rotation, &view);
    float motion[3];
    for (uint32 axis = 0; axis < 3; ++axis)
        motion[axis] = (1.0f - phase) * (float)(sint32)(camera[1].position[axis] - camera[0].position[axis]);
    data[5][0] = hd_mission.projection.distance * 65536.0f;
    data[5][1] = 131.0f;
    sint32 drawn = 0;
    uint32 count = (parts & HD_MISSION_TERRAIN) ? hd_mission.terrain_count : 0;
    const float near_plane = hd_mission.terrain_fog.near_plane;
    const float far_plane = fminf(hd_mission_far, hd_mission.terrain_fog.far_plane);
    const sint32 atmospheric_fog = hd_mission.terrain_fog.ready && near_plane >= 0.0f && far_plane > near_plane;
    data[21][0] = atmospheric_fog ? far_plane : hd_mission_far;
    if (count && atmospheric_fog)
    {
        uint32 color = hd_mission.terrain_fog.color;
        for (uint32 channel = 0; channel < 3; ++channel)
            data[14][channel] = (float)((color >> (8u * channel)) & 255u);
        data[14][3] = 1.0f / (far_plane - near_plane);
        data[15][0] = near_plane;
    }
    for (uint32 index = 0; index < count; ++index)
    {
        const HD_TERRAIN_PASS *pass = &hd_mission.terrain[index];
        data[4][2] = pass->depth_cue[0];
        data[4][3] = pass->depth_cue[1];
        for (uint32 i = 0; i < pass->count; ++i)
        {
            const HD_TERRAIN_TILE *tile = &pass->tiles[i];
            if (!tile->mesh)
                continue;
            hd_terrain_translation(&view, tile->position, motion, &pose.translation);
            const float x = pose.translation.vx, y = pose.translation.vy, z = pose.translation.vz;
            const float radius = tile->mesh->radius;
            const float horizontal = fabsf(x * data[3][0] + z * data[13][0]);
            const float vertical = fabsf(-y * data[3][1] + z * data[13][3]);
            if (z + radius < hd_mission_near || z - radius > hd_mission_far ||
                horizontal > z + radius * (1.0f + data[3][0] + fabsf(data[13][0])) ||
                vertical > z + radius * (1.0f + data[3][1] + fabsf(data[13][3])))
                continue;
            const HD_BUCKET_FACE *faces = tile->palette.count ? hd_mission.depth_palette.faces + tile->palette.first : NULL;
            if (!hd_submit_geometry(hd_mission.renderer, tile->mesh, &pose, data, faces, tile->palette.count))
                return -1;
            ++drawn;
        }
    }
    data[14][3] = 0.0f;
    data[21][0] = 0.0f;
    if ((parts & HD_MISSION_FAR_TERRAIN) && hd_mission.far_terrain_seen && hd_mission.far_terrain.count)
    {
        data[21][0] = atmospheric_fog ? far_plane : hd_mission_far;
        const uint32 world_origin[3] = {0};
        hd_terrain_translation(&view, world_origin, motion, &pose.translation);
        data[4][2] = hd_mission.far_terrain_cue[0];
        data[4][3] = hd_mission.far_terrain_cue[1];
        memcpy(data[12], hd_mission.far_terrain_color, sizeof(hd_mission.far_terrain_color));
        if (!hd_submit_geometry(hd_mission.renderer, &hd_mission.far_terrain, &pose, data, NULL, 0))
            return -1;
        ++drawn;
        data[21][0] = 0.0f;
    }
    /* return the shared pass to the ordinary opaque material */
    vid_pass(data[5][3] ? hd_mission.renderer->world_mask[0][0] : hd_mission.renderer->material[0]);
    return drawn;
}

static VECTORF hd_effect_point(const uint32 previous[3], const uint32 current[3], const MATRIXF *view, float phase)
{
    const HD_WORLD_POSE *camera = hd_mission.camera;
    float position[3];
    for (uint32 axis = 0; axis < 3; ++axis)
    {
        sint32 relative = (sint32)(current[axis] - camera[1].position[axis]);
        sint32 motion = (sint32)((current[axis] - previous[axis]) - (camera[1].position[axis] - camera[0].position[axis]));
        position[axis] = ((float)relative - (1.0f - phase) * (float)motion) / 4096.0f;
    }
    VECTORF offset = {position[0], position[1], position[2]}, point;
    ApplyMatrixf(view, &offset, &point);
    return point;
}

static void hd_effect_view(float phase, MATRIXF *view)
{
    QUATF rotation;
    const HD_WORLD_POSE *camera = hd_mission.camera;
    SlerpQuatf(&camera[0].rotation, &camera[1].rotation, phase, &rotation);
    rotation.x = -rotation.x;
    rotation.y = -rotation.y;
    rotation.z = -rotation.z;
    QuatMatrixf(&rotation, view);
}

static void hd_effect_stroke(const VECTORF ends[2], float focal, float world_radius, sint32 line, VECTORF corners[4])
{
    float dx = ends[0].vx / ends[0].vz - ends[1].vx / ends[1].vz;
    float dy = ends[0].vy / ends[0].vz - ends[1].vy / ends[1].vz;
    float length = sqrtf(dx * dx + dy * dy);
    dx = length > 0.0f ? dx / length : 1.0f;
    dy = length > 0.0f ? dy / length : 0.0f;
    const float along[4] = {-1, -1, 1, 1};
    const float side[4] = {1, -1, 1, -1};
    for (uint32 i = 0; i < 4; ++i)
    {
        const VECTORF *point = &ends[1u - i / 2u];
        float radius = fmaxf(world_radius, point->vz / focal);
        if (line)
            radius *= 0.5f;
        corners[i] = (VECTORF){point->vx + radius * (along[i] * dx - side[i] * dy), point->vy + radius * (along[i] * dy + side[i] * dx), point->vz};
    }
}

static void hd_particle_corners(const HD_MISSION_PARTICLE *particle, const VECTORF ends[2], float focal, VECTORF corners[4])
{
    if (particle->shape != HD_PARTICLE_SPRITE)
    {
        hd_effect_stroke(ends, focal, (float)particle->radius, particle->shape == HD_PARTICLE_LINE, corners);
        return;
    }
    float radius = fmaxf(particle->radius, ends[1].vz / focal);
    for (uint32 i = 0; i < 4; ++i)
        corners[i] = (VECTORF){ends[1].vx + (i & 1u ? radius : -radius), ends[1].vy + (i & 2u ? radius : -radius), ends[1].vz};
}

static VID_VERTEX16 hd_effect_vertex(const VECTORF *point, uint32 color)
{
    VID_VERTEX16 result = {0};
    result.color[0] = (uint8)(color >> 16);
    result.color[1] = (uint8)(color >> 8);
    result.color[2] = (uint8)color;
    result.extra[0] = point->vx;
    result.extra[1] = point->vy;
    result.extra[2] = point->vz;
    result.tex[2] = HD_DRAW_VIEW_EFFECT;
    return result;
}

static sint32 hd_effect_truncate(float value)
{
#if defined(_MSC_VER) && defined(_M_IX86)
    return _mm_cvttss_si32(_mm_set_ss(value));
#else
    return (sint32)value;
#endif
}

static uint32 hd_effect_color(uint32 rgb, float intensity)
{
    const uint32 red = (uint32)hd_effect_truncate((rgb & 255u) * intensity);
    const uint32 green = (uint32)hd_effect_truncate(((rgb >> 8u) & 255u) * intensity);
    const uint32 blue = (uint32)hd_effect_truncate(((rgb >> 16u) & 255u) * intensity);
    return (red << 16u) | (green << 8u) | blue;
}

static void hd_particle_vertices(VID_VERTEX16 *out, const HD_MISSION_PARTICLE *particle, const VECTORF corners[4])
{
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    for (uint32 i = 0; i < 6; ++i)
    {
        uint32 corner = order[i];
        uint32 source = particle->shape == HD_PARTICLE_LINE ? 1u - corner / 2u : corner;
        const GpuDrawVertex *vertex = &particle->draw.vertex[source];
        VID_VERTEX16 result = hd_effect_vertex(&corners[corner], vertex->rgb);
        result.uv[0] = (sint16)vertex->u;
        result.uv[1] = (sint16)vertex->v;
        result.tex[0] = particle->draw.page;
        result.tex[1] = particle->draw.clut;
        result.tex[2] |= (uint16)particle->draw.flags;
        out[i] = result;
    }
}

static float hd_world_clip_edge(sint32 value, uint32 edge, XY center, const float projection[4]);

static sint32 hd_particle_submit(const HD_MISSION_PARTICLE *particle, const HD_TRANSLUCENT_FACE *face, float data[HD_DRAW_VECTORS][4], sint32 stencil)
{
    HD_RENDERER *renderer = hd_mission.renderer;
    const HD_MESH *mesh = &hd_mission.particle_mesh;
    sint32 textured = (particle->draw.flags & GPU_DRAW_TEXTURE) != 0;
    uint32 force = particle->draw.mask & 1u;
    uint32 check = particle->draw.mask & 2u;
    data[4][0] = (float)particle->draw.texture_window;
    data[5][2] = 0.0f;
    for (uint32 i = 0; i < 4; ++i)
        data[6][i] = hd_world_clip_edge(particle->draw.clip[i], i, hd_mission.particle_center, data[3]);
    if (textured || !(particle->draw.flags & GPU_DRAW_BLEND))
    {
        for (uint32 bit = stencil ? force : 0u; bit <= (uint32)(stencil && (textured || force)); ++bit)
        {
            data[5][3] = stencil ? (float)(1u + bit + force * 2u) : 0.0f;
            vid_uniforms(data[0], HD_DRAW_VECTORS);
            vid_pass(stencil ? renderer->world_mask[check | bit][0] : renderer->material[0]);
            if (!vid_submit(mesh->geometry, NULL, face->first, face->count))
                return 0;
        }
    }
    uint32 bit = textured || force;
    float mask_pass = stencil ? (float)(1u + bit + force * 2u) : 0.0f;
    sint32 bucket = (sint32)floorf(face->center[2] / 8.0f);
    uint32 pass = hd_blend_pass[face->blend];
    VID_MATERIAL *material = stencil ? renderer->world_mask[check | bit][pass] : renderer->material[pass];
    return !(particle->draw.flags & GPU_DRAW_BLEND) || hd_queue_face(renderer, mesh, face, data, bucket, material, mask_pass);
}

static sint32 hd_mission_draw_particles(float phase, const float projection[HD_DRAW_VECTORS][4])
{
    if (!hd_mission.particle_count)
        return 0;
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    const float focal = hd_mission.projection.distance;
    data[7][0] = focal;
    MATRIXF view;
    hd_effect_view(phase, &view);
    HD_MESH *mesh = &hd_mission.particle_mesh;
    if (!mesh->geometry)
        mesh->geometry = vid_mesh_create_16(PARTICLE_CAPACITY * 6u);
    if (!mesh->geometry)
        return -1;
    VID_VERTEX16 *vertices = vid_mesh_data_16(mesh->geometry);
    mesh->count = 0;
    for (uint32 i = 0; i < hd_mission.particle_count; ++i)
    {
        HD_MISSION_PARTICLE *particle = &hd_mission.particles[hd_mission.particle_order[i]];
        HD_TRANSLUCENT_FACE *face = &hd_mission.particle_faces[i];
        face->count = 0;
        VECTORF ends[2], corners[4];
        for (uint32 j = 0; j < 2; ++j)
            ends[j] = hd_effect_point(particle->position[0][j], particle->position[1][j], &view, phase);
        const sint32 sprite = particle->shape == HD_PARTICLE_SPRITE;
        const float near = fmaxf(hd_mission_near, focal * (sprite ? 0.5f : 0.25f));
        if (ends[1].vz < near && (sprite || ends[0].vz < near))
            continue;
        if (!sprite && (ends[0].vz < near || ends[1].vz < near))
        {
            const uint32 index = ends[0].vz < near ? 0u : 1u;
            VECTORF *from = &ends[index];
            const VECTORF *to = &ends[index ^ 1u];
            const float clip = (near - from->vz) / (to->vz - from->vz);
            from->vx += clip * (to->vx - from->vx);
            from->vy += clip * (to->vy - from->vy);
            from->vz = near;
        }
        const float lifetime = particle->lifetime[0] + phase * ((float)particle->lifetime[1] - particle->lifetime[0]);
        const float life_limit = particle->variant == 5u ? 14.0f : 28.0f;
        const float opacity = fmaxf(0.0f, 1.0f - fmaxf(0.0f, life_limit - lifetime) / (particle->variant == 5u ? 16.0f : 32.0f));
        static const uint16 clut[] = {0, 0x4496, 0x44d6, 0x4516, 0, 0x4556};
        static const uint8 u[] = {0, 0xb0, 0xc0, 0xe0, 0, 0xd0};
        const sint32 line = particle->shape == HD_PARTICLE_LINE;
        GpuDrawPrimitive draw = {.clip = {-32768, -32768, 32767, 32767}, .count = line ? 2 : 4,
            .page = line ? 0x20 : 0x38, .clut = clut[particle->variant],
            .flags = GPU_DRAW_BLEND | (line ? 0 : GPU_DRAW_TEXTURE)};
        for (uint32 j = 0; j < draw.count; ++j)
        {
            const uint32 rgb = line ? (j ? 0x14cfbfu : 0x06433du) : 0x838383u;
            draw.vertex[j].rgb = hd_effect_color(rgb, opacity);
            draw.vertex[j].u = u[particle->variant] + ((j & 1u) ? (sprite ? 31u : 15u) : 0u);
            draw.vertex[j].v = (j & 2u) ? (sprite ? 0x7fu : 0x9fu) : 0x60u;
        }
        particle->draw = draw;
        hd_particle_corners(particle, ends, focal, corners);
        hd_particle_vertices(vertices + mesh->count, particle, corners);
        face->first = mesh->count;
        face->count = 6;
        face->center[2] = particle->shape == HD_PARTICLE_SPRITE ? ends[1].vz : (ends[0].vz + ends[1].vz) * 0.5f;
        face->blend = (particle->draw.page >> 5) & 3u;
        mesh->count += 6;
    }
    if (!mesh->count)
        return 0;
    vid_mesh_commit_range(mesh->geometry, 0, mesh->count);
    sint32 stencil = vid_mask_available();
    for (uint32 i = 0; i < hd_mission.particle_count; ++i)
    {
        const HD_TRANSLUCENT_FACE *face = &hd_mission.particle_faces[i];
        if (face->count && !hd_particle_submit(&hd_mission.particles[hd_mission.particle_order[i]], face, data, stencil))
            return -1;
    }
    vid_pass(stencil ? hd_mission.renderer->world_mask[0][0] : hd_mission.renderer->material[0]);
    return (sint32)(mesh->count / 6u);
}

static sint32 hd_prepare_effect_materials(HD_RENDERER *renderer, VID_MATERIAL *materials[5][4], sint32 depth_test)
{
    for (uint32 stencil = 0; stencil < 5; ++stencil)
        for (uint32 pass = 0; pass < 4; ++pass)
        {
            VID_MATERIAL **handle = &materials[stencil][pass];
            if (*handle)
                continue;
            *handle = vid_mat_create();
            if (!*handle)
                return 0;
            const VID_MATERIAL *original = stencil ? renderer->world_mask[stencil - 1u][pass] : renderer->material[pass];
            VID_MATERIAL_DATA *material = vid_mat_data(*handle);
            *material = *vid_mat_read(original);
            material->cull = 0;
            material->depth_test = depth_test != 0;
            material->depth_write = 0;
            vid_mat_commit(*handle);
        }
    return 1;
}

static VECTORF hd_trail_side(uint32 family, const HD_TRAIL_SECTION *section, sint16 side)
{
    if (family == HD_TRAIL_QUAD)
        return section->view[side];
    const VECTORF *left = &section->view[0], *right = &section->view[1];
    float phase = side / 4096.0f;
    return (VECTORF){left->vx + phase * (right->vx - left->vx), left->vy + phase * (right->vy - left->vy), left->vz + phase * (right->vz - left->vz)};
}

static sint32 hd_trail_vertices(VID_VERTEX16 *out, const HD_TRAIL_DRAW *trail, float focal)
{
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    VECTORF corners[4];
    if (trail->line)
    {
        VECTORF ends[2] = {hd_trail_side(trail->family, trail->ends[0], trail->side[0]), hd_trail_side(trail->family, trail->ends[1], trail->side[1])};
        if (ends[0].vz <= 0.0f && ends[1].vz <= 0.0f)
            return 0;
        /* clip before expanding a line across the near plane */
        for (uint32 i = 0; i < 2; ++i)
            if (ends[i].vz < hd_mission_near && ends[i ^ 1u].vz >= hd_mission_near)
            {
                VECTORF *p = &ends[i], *q = &ends[i ^ 1u];
                float phase = (hd_mission_near - p->vz) / (q->vz - p->vz);
                p->vx += phase * (q->vx - p->vx);
                p->vy += phase * (q->vy - p->vy);
                p->vz = hd_mission_near;
            }
        if (ends[0].vz < hd_mission_near || ends[1].vz < hd_mission_near)
            return 0;
        hd_effect_stroke(ends, focal, 0.0f, 1, corners);
    }
    else
        for (uint32 i = 0; i < 4; ++i)
            corners[i] = hd_trail_side(trail->family, trail->ends[i / 2u], trail->side[i & 1u]);
    for (uint32 i = 0; i < 6; ++i)
    {
        uint32 corner = order[i];
        uint32 color = trail->surface.color[trail->line ? 1u - corner / 2u : corner];
        out[i] = hd_effect_vertex(&corners[corner], color);
        out[i].tex[2] |= GPU_DRAW_BLEND;
    }
    return 1;
}

static float hd_world_clip_edge(sint32 value, uint32 edge, XY center, const float projection[4])
{
    const PSX_RECT *source = &hd_ui_frame->source;
    const sint32 wide = source->w > 0 && projection[0] * 4.0f < projection[1] * 3.0f;
    if (wide && edge == 0 && value <= source->x)
        return -65536.0f;
    if (wide && edge == 2 && value >= source->x + source->w)
        return 65536.0f;
    return (float)(value - ((edge & 1u) ? center.y : center.x));
}

static sint32 hd_queue_effect_bucket(const HD_EFFECT_SURFACE *surface, HD_MESH *mesh, HD_TRANSLUCENT_FACE *face, float data[HD_DRAW_VECTORS][4], XY center, sint32 bucket, sint32 stencil, uint32 count)
{
    face->first = mesh->count;
    face->count = count;
    face->blend = surface->blend;
    mesh->count += count;
    for (uint32 edge = 0; edge < 4; ++edge)
        data[6][edge] = hd_world_clip_edge(surface->clip[edge], edge, center, data[3]);
    uint32 mask = stencil ? surface->mask + 1u : 0u;
    float mask_pass = stencil ? (surface->mask & 1u ? 4.0f : 1.0f) : 0.0f;
    HD_RENDERER *renderer = hd_mission.renderer;
    VID_MATERIAL *material = renderer->effect_material[mask][hd_blend_pass[face->blend]];
    data[13][2] = hd_palette_band(renderer, surface->palette_bucket);
    sint32 queued = hd_queue_face(renderer, mesh, face, data, bucket, material, mask_pass);
    data[13][2] = 0.0f;
    return queued;
}

static sint32 hd_queue_effect(const HD_EFFECT_SURFACE *surface, HD_MESH *mesh, HD_TRANSLUCENT_FACE *face, float data[HD_DRAW_VECTORS][4], XY center, float depth, sint32 stencil, uint32 count)
{
    return hd_queue_effect_bucket(surface, mesh, face, data, center, (sint32)floorf(depth / 8.0f), stencil, count);
}

static VECTORF hd_aircraft_effect_point(const SVECTOR *previous, const SVECTOR *current, const MATRIXF *rotation, const HD_POSE *pose, float phase)
{
    VECTORF local = {previous->vx + phase * (current->vx - previous->vx), previous->vy + phase * (current->vy - previous->vy), previous->vz + phase * (current->vz - previous->vz)};
    VECTORF eye;
    ApplyMatrixf(rotation, &local, &eye);
    return (VECTORF){(eye.vx + pose->translation.vx) * pose->scale, (eye.vy + pose->translation.vy) * pose->scale, (eye.vz + pose->translation.vz) * pose->scale};
}

static float hd_engine_vertices(VID_VERTEX16 *vertices, const HD_ENGINE_FACE *face, const MATRIXF *rotation, const HD_POSE *pose, float phase)
{
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    VECTORF corners[4];
    float depth = 0.0f;
    for (uint32 i = 0; i < 4; ++i)
    {
        const VECTORF *before = &face->corners[0][i], *after = &face->corners[1][i];
        VECTORF local = {
            before->vx + phase * (after->vx - before->vx),
            before->vy + phase * (after->vy - before->vy),
            before->vz + phase * (after->vz - before->vz),
        };
        ApplyMatrixf(rotation, &local, &local);
        corners[i] = (VECTORF){
            (local.vx + pose->translation.vx) * pose->scale,
            (local.vy + pose->translation.vy) * pose->scale,
            (local.vz + pose->translation.vz) * pose->scale,
        };
        depth += corners[i].vz;
    }
    for (uint32 i = 0; i < 6; ++i)
    {
        uint32 corner = order[i];
        vertices[i] = hd_effect_vertex(&corners[corner], face->surface.color[corner]);
        vertices[i].tex[2] |= GPU_DRAW_BLEND;
    }
    return depth * 0.25f;
}

static sint32 hd_draw_halo(HD_MESH *mesh, HD_TRANSLUCENT_FACE *faces, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], float phase, sint32 stencil)
{
    const HD_HALO *halo = &hd_mission.halo;
    const HD_AIRCRAFT *aircraft = &hd_mission.aircraft[halo->slot];
    if (!aircraft->seen)
        return 0;
    HD_POSE pose = hd_mission_aircraft_pose(aircraft, phase);
    MATRIXF rotation;
    QuatMatrixf(&pose.rotation, &rotation);
    VECTORF points[HD_HALO_SECTORS + 1];
    for (uint32 i = 0; i <= HD_HALO_SECTORS; ++i)
        points[i] = hd_aircraft_effect_point(&halo->points[0][i], &halo->points[1][i], &rotation, &pose, phase);
    uint32 drawn = 0;
    /* the bucket sort reverses equal-depth submissions back to packet order */
    for (uint32 i = HD_HALO_SECTORS; i-- > 0;)
    {
        const HD_EFFECT_SURFACE *surface = &halo->sectors[i].surface;
        if (!surface->observed)
            continue;
        const VECTORF *corners[3] = {&points[i], &points[(i + 1u) % HD_HALO_SECTORS], &points[HD_HALO_SECTORS]};
        for (uint32 j = 0; j < 3; ++j)
        {
            VID_VERTEX16 *vertex = &vertices[mesh->count + j];
            *vertex = hd_effect_vertex(corners[j], surface->color[j]);
            vertex->tex[2] |= GPU_DRAW_BLEND;
        }
        if (!hd_queue_effect(surface, mesh, &faces[i], data, halo->center, pose.translation.vz * pose.scale, stencil, 3))
            return -1;
        ++drawn;
    }
    return (sint32)drawn;
}

static VECTORF hd_drift_point(const SVECTOR *point, const MATRIXF *transform, const MATRIXF *view, VECTORF center)
{
    VECTORF local = {(float)point->vx, (float)point->vy, (float)point->vz};
    VECTORF world, eye;
    ApplyMatrixf(transform, &local, &world);
    ApplyMatrixf(view, &world, &eye);
    return (VECTORF){eye.vx + center.vx, eye.vy + center.vy, eye.vz + center.vz};
}

static sint32 hd_queue_primitive(HD_MESH *mesh, HD_TRANSLUCENT_FACE *face, const GpuDrawPrimitive *draw, float data[HD_DRAW_VECTORS][4], XY center, sint32 bucket, sint32 stencil, VID_MATERIAL *materials[5][4])
{
    data[4][0] = (float)draw->texture_window;
    for (uint32 j = 0; j < 4; ++j)
        data[6][j] = hd_world_clip_edge(draw->clip[j], j, center, data[3]);
    uint32 force = draw->mask & 1u, check = draw->mask & 2u;
    uint32 first = stencil ? force : 0u;
    uint32 textured = (draw->flags & GPU_DRAW_TEXTURE) != 0;
    uint32 last = stencil && (force || textured);
    HD_RENDERER *renderer = hd_mission.renderer;
    for (uint32 bit = first; bit <= last; ++bit)
    {
        uint32 material = stencil ? (check | bit) + 1u : 0u;
        float mask = stencil ? (float)(1u + bit + force * 2u) : 0.0f;
        if (!hd_queue_face(renderer, mesh, face, data, bucket, materials[material][0], mask))
            return 0;
    }
    if (!(draw->flags & GPU_DRAW_BLEND))
        return 1;
    uint32 bit = textured || force;
    uint32 material = stencil ? (check | bit) + 1u : 0u;
    float mask = stencil ? (float)(1u + bit + force * 2u) : 0.0f;
    return hd_queue_face(renderer, mesh, face, data, bucket, materials[material][hd_blend_pass[face->blend]], mask);
}

static sint32 hd_draw_drift_sprite(const HD_DRIFT *drift, HD_MESH *mesh, HD_TRANSLUCENT_FACE *face, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], VECTORF center, const MATRIXF *transform, const MATRIXF *view, float phase, float focal, sint32 stencil)
{
    static const uint8 quad[6] = {0, 1, 2, 2, 1, 3};
    const GpuDrawPrimitive *draw = &drift->primitive;
    sint32 triangle = drift->has_basis, billboard = drift->form == HD_DRIFT_BILLBOARD;
    uint32 count = triangle ? 3 : 6;
    GpuDrawPrimitive surface = *draw;
    if (billboard)
        surface.count = 4;
    uint16 region[2];
    uint16 sampling = hd_surface_sampling(&surface, region, HD_SAMPLE_ATLAS);
    for (uint32 j = 0; j < count; ++j)
    {
        VECTORF corner = center;
        uint32 source_index = 0;
        if (billboard)
        {
            source_index = quad[j];
            const float *previous = drift->corners[0][source_index], *current = drift->corners[1][source_index];
            corner.vx += previous[0] + phase * (current[0] - previous[0]);
            corner.vy += previous[1] + phase * (current[1] - previous[1]);
        }
        else if (triangle)
        {
            source_index = j;
            corner = hd_drift_point(&drift->points[j], transform, view, center);
        }
        else
        {
            corner.vx += (quad[j] & 1u) * center.vz / focal;
            corner.vy += (quad[j] >> 1) * center.vz / focal;
        }
        const GpuDrawVertex *source = &draw->vertex[source_index];
        VID_VERTEX16 vertex = hd_effect_vertex(&corner, source->rgb);
        vertex.uv[0] = (sint16)source->u;
        vertex.uv[1] = (sint16)source->v;
        vertex.tex[0] = draw->page;
        vertex.tex[1] = draw->clut;
        vertex.tex[2] |= (uint16)draw->flags | sampling;
        if (sampling)
            memcpy(vertex.rect, region, sizeof(region));
        vertices[mesh->count + j] = vertex;
    }
    face->first = mesh->count;
    face->count = count;
    face->blend = drift->surface.blend;
    mesh->count += count;
    return hd_queue_primitive(mesh, face, draw, data, hd_mission.drift_center, (sint32)floorf(center.vz / 8.0f) - billboard, stencil, hd_mission.renderer->effect_material);
}

static sint32 hd_draw_drift(HD_MESH *mesh, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], float phase, float focal, sint32 stencil)
{
    MATRIXF view;
    hd_effect_view(phase, &view);
    static const uint8 quad[6] = {0, 1, 2, 2, 1, 3};
    sint32 drawn = 0;
    for (uint32 i = 0; i < hd_mission.drift_count; ++i)
    {
        const HD_DRIFT *drift = &hd_mission.drift[hd_mission.drift_order[i]];
        if (!drift->surface.observed)
            continue;
        VECTORF center = hd_effect_point(drift->position[0], drift->position[1], &view, phase);
        MATRIXF transform;
        for (uint32 row = 0; row < 3; ++row)
            for (uint32 column = 0; column < 3; ++column)
            {
                float prior = drift->transform[0].m[row][column];
                transform.m[row][column] = prior + phase * (drift->transform[1].m[row][column] - prior);
            }
        if (drift->form != HD_DRIFT_DOTS)
        {
            if (!drift->has_basis && center.vz < hd_mission_near)
                continue;
            if (!hd_draw_drift_sprite(drift, mesh, &hd_mission.drift_faces[i], vertices, data, center, &transform, &view, phase, focal, stencil))
                return -1;
            ++drawn;
            continue;
        }
        uint32 count = 0;
        for (uint32 dot = 0; dot < drift->count; ++dot)
        {
            VECTORF eye = hd_drift_point(&drift->points[dot], &transform, &view, center);
            if (eye.vz < hd_mission_near)
                continue;
            float size = eye.vz / focal;
            for (uint32 j = 0; j < 6; ++j)
            {
                VECTORF corner = {eye.vx + (quad[j] & 1u) * size, eye.vy + (quad[j] >> 1) * size, eye.vz};
                VID_VERTEX16 vertex = hd_effect_vertex(&corner, drift->colors[dot]);
                vertex.tex[2] |= GPU_DRAW_BLEND;
                vertices[mesh->count + count++] = vertex;
            }
        }
        if (count && !hd_queue_effect(&drift->surface, mesh, &hd_mission.drift_faces[i], data, hd_mission.drift_center, center.vz, stencil, count))
            return -1;
        drawn += (sint32)(count / 6u);
    }
    return drawn;
}

static void hd_order_render_packet(uint32 group, const void *packet)
{
    HD_RENDERER *renderer = hd_mission.renderer;
    HD_TRANSLUCENT_DRAW *draw = &renderer->translucent[renderer->translucent_count - 1u];
    /* order the interleaved render kinds by their native prepend sequence */
    draw->order = (uint64)group << 32 | ((uintptr_t)packet - (uintptr_t)hd_mission.render_first);
}

static sint32 hd_draw_screen_effect(HD_SCREEN_EFFECT *effect, HD_MESH *mesh, VID_VERTEX16 *vertices, const float projection[HD_DRAW_VECTORS][4], float phase, sint32 bucket, sint32 stencil, uint64 order)
{
    const XY center = hd_mission.screen_effect_center;
    const float focal = hd_mission.projection.distance;
    const float units = 1.0f / focal;
    HD_RENDERER *renderer = hd_mission.renderer;
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    data[3][2] = data[3][3] = 0.0f;
    data[13][0] = 0.0f;
    data[13][1] = 0.0f;
    data[7][0] = focal;
    for (uint32 i = 0; i < effect->count; ++i)
    {
        const GpuDrawPrimitive *primitive = &effect->primitive[i];
        HD_TRANSLUCENT_FACE *face = &effect->faces[i];
        face->first = mesh->count;
        face->count = 3;
        face->blend = (primitive->page >> 5) & 3u;
        for (uint32 j = 0; j < 3; ++j)
        {
            const GpuDrawVertex *source = &primitive->vertex[j];
            const float *rewind = effect->rewind[i][j];
            const VECTORF point = {(source->x - center.x + (1.0f - phase) * rewind[0]) * units,
                (source->y - center.y + (1.0f - phase) * rewind[1]) * units, 1.0f};
            VID_VERTEX16 vertex = hd_effect_vertex(&point, source->rgb);
            vertex.uv[0] = (sint16)source->u;
            vertex.uv[1] = (sint16)source->v;
            vertex.tex[0] = primitive->page;
            vertex.tex[1] = primitive->clut;
            vertex.tex[2] |= (uint16)primitive->flags;
            vertices[mesh->count++] = vertex;
        }
        uint32 first = renderer->translucent_count;
        if (!hd_queue_primitive(mesh, face, primitive, data, center, bucket, stencil, renderer->screen_effect_material))
            return 0;
        /* the observer already supplies triangles in draw order */
        uint32 sequence = (effect->count - 1u - i) * 3u;
        for (uint32 j = first; j < renderer->translucent_count; ++j)
            renderer->translucent[j].order = order + sequence + j - first;
    }
    return 1;
}

enum { HD_SCENE_HALO_SECTORS = 16 };

static float hd_flare_camera_height(float phase)
{
    const uint32 *from = hd_mission.camera[0].position, *to = hd_mission.camera[1].position;
    return ((float)(sint32)from[1] + phase * (float)(sint32)(to[1] - from[1])) / 4096.0f;
}

static sint32 hd_draw_scene_halo(HD_MESH *mesh, VID_VERTEX16 *vertices, const float projection[HD_DRAW_VECTORS][4],
                                float phase, sint32 stencil)
{
    const float height = hd_flare_camera_height(phase);
    if (height < -30720.0f)
        return 0;
    VECTORF position = hd_mission.scene_halo.direction;
    const float gap = -height - position.vy;
    position.vy = gap;
    MATRIXF view;
    hd_effect_view(phase, &view);
    VECTORF eye;
    ApplyMatrixf(&view, &position, &eye);
    if (eye.vz <= hd_mission_near)
        return 0;

    const float x = eye.vx / eye.vz, y = eye.vy / eye.vz;
    const float radius = 75.0f / 256.0f;
    const float horizontal = radius * (1.0f + 2.0f * fminf(gap / 8192.0f, 1.0f)) / 3.0f;
    const float roll = atan2f(-view.m[0][1], view.m[1][1]);
    const float c = cosf(roll), s = sinf(roll);
    const float tick = (float)(hd_mission.scene_halo.tick & 63u) - (hd_mission.view_continuous ? 1.0f - phase : 0.0f);
    const float pulse = tick * (64.0f * RAD12);
    const float fade = 1.0f - fmaxf(0.0f, fminf(gap / 32768.0f, 0.5f));
    const uint32 source = hd_mission.scene_halo.color;
    const uint32 color = (uint32)((source & 255u) * fade) << 16 |
        (uint32)(((source >> 8) & 255u) * fade) << 8 | (uint32)(((source >> 16) & 255u) * fade);
    const float focal = hd_mission.projection.distance;
    const VECTORF center = {x + 8.0f * cosf(pulse) / focal, y, 1.0f};
    VECTORF ring[HD_SCENE_HALO_SECTORS];
    for (uint32 i = 0; i < HD_SCENE_HALO_SECTORS; ++i)
    {
        const float angle = i * (256.0f * RAD12);
        const float roughness = sinf(pulse * 2.0f + i * (1365.0f * RAD12)) * (i ? 0.125f : 0.0625f);
        const float px = (sinf(angle) + roughness) * horizontal, py = cosf(angle) * radius;
        ring[i] = (VECTORF){x + c * px - s * py, y + s * px + c * py, 1.0f};
    }
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    data[3][2] = data[3][3] = data[13][0] = data[13][1] = data[13][3] = 0.0f;
    data[7][0] = focal;
    const GpuDrawPrimitive draw = {.clip = {-32768, -32768, 32767, 32767}, .page = 0x20, .flags = GPU_DRAW_BLEND, .mask = 2};
    HD_TRANSLUCENT_FACE *face = &hd_mission.scene_halo_faces;
    *face = (HD_TRANSLUCENT_FACE){.first = mesh->count, .count = HD_SCENE_HALO_SECTORS * 3u, .blend = 1};
    for (uint32 i = 0; i < HD_SCENE_HALO_SECTORS; ++i)
    {
        VID_VERTEX16 triangle[3] = {hd_effect_vertex(&center, color), hd_effect_vertex(&ring[i], 0x030303),
            hd_effect_vertex(&ring[(i + 1u) % HD_SCENE_HALO_SECTORS], 0x030303)};
        for (uint32 j = 0; j < 3; ++j)
        {
            triangle[j].tex[2] |= GPU_DRAW_BLEND;
            vertices[mesh->count++] = triangle[j];
        }
    }
    return hd_queue_primitive(mesh, face, &draw, data, (XY){0}, 30, stencil, hd_mission.renderer->screen_effect_material)
        ? HD_SCENE_HALO_SECTORS : -1;
}

enum { HD_FLARE_QUADS = 1 + 4 * EFFECT_LIGHT_RING_COUNT };

static sint32 hd_submit_flare_quad(HD_MESH *mesh, HD_TRANSLUCENT_FACE *face, VID_VERTEX16 *vertices,
                                   float data[HD_DRAW_VECTORS][4], const VECTORF points[4], uint32 color,
                                   uint16 page, uint16 clut, uint16 u, uint16 v, uint16 width, uint16 height)
{
    static const uint8 order[6] = {0, 1, 2, 2, 1, 3};
    uint16 flags = GPU_DRAW_BLEND;
    if (width && height)
        flags |= (uint16)GPU_DRAW_TEXTURE | HD_DRAW_FILTERED;
    *face = (HD_TRANSLUCENT_FACE){.first = mesh->count, .count = 6, .blend = (page >> 5) & 3u};
    for (uint32 i = 0; i < 6; ++i)
    {
        const uint32 j = order[i];
        VID_VERTEX16 vertex = hd_effect_vertex(&points[j], color);
        vertex.uv[0] = (sint16)(u + ((j & 1u) && width ? width - 1u : 0u));
        vertex.uv[1] = (sint16)(v + ((j & 2u) && height ? height - 1u : 0u));
        vertex.tex[0] = page;
        vertex.tex[1] = clut;
        vertex.tex[2] |= flags;
        vertex.rect[0] = u | v << 8;
        vertex.rect[1] = width && height ? (width - 1) | (height - 1) << 8 : 0;
        vertices[mesh->count++] = vertex;
    }
    const GpuDrawPrimitive draw = {.clip = {-32768, -32768, 32767, 32767}, .page = page, .flags = flags};
    return hd_queue_primitive(mesh, face, &draw, data, (XY){0}, HD_FLARE_QUADS - (sint32)(face->first / 6u),
                              vid_mask_available(), hd_mission.renderer->screen_effect_material);
}

static sint32 hd_draw_flare(const float projection[HD_DRAW_VECTORS][4], float phase, sint32 foreground)
{
    uint32 flags = hd_mission.flare.flags & (foreground ? 0xFFu : 0xFF00u);
    if (!flags)
        return 0;
    const float focal = hd_mission.projection.distance;
    MATRIXF view;
    hd_effect_view(phase, &view);
    VECTORF sun;
    ApplyMatrixf(&view, &hd_mission.flare.direction, &sun);
    if (sun.vz <= hd_mission_near)
        return 0;
    const float x = sun.vx * focal / sun.vz, y = sun.vy * focal / sun.vz;
    const float extent = fabsf(x) + fabsf(y);
    const float margin = focal / projection[3][0];
    if (foreground && (fabsf(x) > margin + 17.0f || fabsf(y) > 137.0f))
        return 0;

    HD_RENDERER *renderer = hd_mission.renderer;
    float visibility = 1.0f;
    if (foreground)
    {
        HD_FLARES_RESULT result;
        if (!hd_flares_resolve(renderer->flares, NULL, &result) || !result.ready)
            return -1;
        visibility = result.constant_visibility;
        if (visibility <= 0.0f)
            return 0;
    }
    HD_MESH *mesh = &hd_mission.flare_mesh[foreground];
    if (!mesh->geometry)
        mesh->geometry = vid_mesh_create_16(HD_FLARE_QUADS * 6u);
    if (!mesh->geometry || !hd_prepare_effect_materials(renderer, renderer->screen_effect_material, 0))
        return -1;
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    data[3][2] = data[3][3] = data[13][0] = data[13][1] = data[13][3] = 0.0f;
    data[7][0] = focal;
    mesh->count = 0;
    VID_VERTEX16 *vertices = vid_mesh_data_16(mesh->geometry);
    HD_TRANSLUCENT_FACE faces[HD_FLARE_QUADS];
    VECTORF points[4];
    uint32 count = 0;
    if (!foreground)
    {
        for (uint32 i = 0; i < 4; ++i)
            ApplyMatrixf(&view, &hd_mission.flare.disk[i], &points[i]);
        if (!hd_submit_flare_quad(mesh, &faces[count++], vertices, data, points, 0x808080u, 0x39, 0x4F16, 128, 32, 32, 32))
            return -1;
        const float power = 208.0f - extent;
        if (power > 0.0f)
        {
            const float radius = (power * 0.25f + 14.0f) / focal;
            const uint32 shade = (uint32)(power * 0.25f + 23.0f) * 0x010101u;
            const float direction = (4.0f * x + 8.0f * y) * RAD12;
            for (uint32 i = 0; i < 4; ++i)
            {
                const float angle = direction + (float)i * 1024.0f * RAD12;
                const float c = cosf(angle) * radius, s = sinf(angle) * radius;
                points[0] = (VECTORF){x / focal - c + s, y / focal - s - c, 1.0f};
                points[1 + (i & 1u)] = (VECTORF){x / focal + s, y / focal - c, 1.0f};
                points[2 - (i & 1u)] = (VECTORF){x / focal - c, y / focal - s, 1.0f};
                points[3] = (VECTORF){x / focal, y / focal, 1.0f};
                if (!hd_submit_flare_quad(mesh, &faces[count++], vertices, data, points, shade, 0x39, 0x4F56, 160, 32, 32, 32))
                    return -1;
            }
        }
    }
    else
    {
        float ratio = (312.0f - extent) / 312.0f;
        const float flash = flags == 1 && ratio > 0.5f ? (ratio - 0.5f) * 160.0f : 0.0f;
        if (ratio > 0.75f)
            ratio = 3.0f - 3.0f * ratio;
        const float height = hd_flare_camera_height(phase);
        const float size = (ratio - 0.125f) * 128.0f + 24.0f - fmaxf(0.0f, height - hd_mission.flare.ground) * 0.25f;
        for (uint32 i = 0; i < EFFECT_LIGHT_RING_COUNT; ++i)
        {
            const LIGHT_RING_STYLE *style = &light_ring_styles[i];
            const float power = size - style->threshold;
            if (power <= 0.0f)
                continue;
            const float coefficient = style->coefficient / (4096.0f * focal);
            const float cx = x * coefficient, cy = y * coefficient;
            const float radius = style->radius / focal;
            const uint32 shade = (uint32)(fminf(power, 255.0f) * visibility) * 0x010101u;
            const sint32 tiled = style->type < 2;
            for (uint32 part = 0; part < (tiled ? 4u : 1u); ++part)
            {
                const float left = cx + (part & 1u ? radius : -radius);
                const float top = cy + (part & 2u ? radius : -radius);
                const float right = tiled ? cx : cx + radius, bottom = tiled ? cy : cy + radius;
                points[0] = (VECTORF){left, top, 1.0f};
                points[1] = (VECTORF){right, top, 1.0f};
                points[2] = (VECTORF){left, bottom, 1.0f};
                points[3] = (VECTORF){right, bottom, 1.0f};
                const uint16 u = tiled ? 192u + style->type * 32u : 224u + (style->type & 1u) * 16u;
                if (!hd_submit_flare_quad(mesh, &faces[count++], vertices, data, points, shade, 0x38, style->palette,
                                          u, tiled ? 32 : 0, tiled ? 32 : 16, tiled ? 32 : 16))
                    return -1;
            }
        }
        const float visible_flash = flash * visibility;
        if (visible_flash >= 1.0f)
        {
            const float right = 1.0f / projection[3][0], bottom = 1.0f / projection[3][1];
            points[0] = (VECTORF){-right, -bottom, 1.0f};
            points[1] = (VECTORF){right, -bottom, 1.0f};
            points[2] = (VECTORF){-right, bottom, 1.0f};
            points[3] = (VECTORF){right, bottom, 1.0f};
            if (!hd_submit_flare_quad(mesh, &faces[count++], vertices, data, points, (uint32)visible_flash * 0x010101u, 0x20, 0, 0, 0, 0, 0))
                return -1;
        }
    }
    if (!count)
        return 0;
    vid_mesh_commit_range(mesh->geometry, 0, mesh->count);
    return hd_draw_translucent(renderer) ? (sint32)(count * 2u) : -1;
}

static sint32 hd_draw_foreground_flare(VID_RECT viewport, float phase)
{
    if (!hd_mission.view_valid || !(hd_mission.flare.flags & 0xFFu))
        return 0;
    HD_RENDERER *renderer = hd_mission.renderer;
    float data[HD_DRAW_VECTORS][4] = {0};
    if (!hd_begin_geometry_pass(renderer, viewport, hd_mission.projection.distance, hd_mission_near, hd_mission_far, 0, data))
        return -1;
    hd_sync_vram(renderer);
    return hd_draw_flare(data, phase, 1);
}

static sint32 hd_draw_detail_lines(const float projection[HD_DRAW_VECTORS][4], float phase)
{
    static const uint8 indices[6] = {0, 1, 2, 1, 2, 3};
    HD_RENDERER *renderer = hd_mission.renderer;
    HD_MESH *mesh = &hd_mission.detail_line_mesh;
    if (!mesh->geometry)
        mesh->geometry = vid_mesh_create_16(HD_DETAIL_LINE_CAPACITY * 6u);
    if (!mesh->geometry || !hd_prepare_effect_materials(renderer, renderer->screen_effect_material, 0))
        return -1;
    const float focal = hd_mission.projection.distance;
    sint32 stencil = vid_mask_available();
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    data[13][1] = 0.0f;
    data[7][0] = focal;
    mesh->count = 0;
    VID_VERTEX16 *vertices = vid_mesh_data_16(mesh->geometry);
    uint64 order = (uint64)renderer->translucent_count << 32;
    for (uint32 i = 0; i < hd_mission.detail_line_count; ++i)
    {
        HD_DETAIL_LINE *line = &hd_mission.detail_lines[i];
        if (!line->observed)
            continue;
        VECTORF ends[2], corners[4];
        for (uint32 j = 0; j < 2; ++j)
        {
            const VECTORF *a = &line->endpoints[0][j], *b = &line->endpoints[1][j];
            ends[1u - j] = (VECTORF){a->vx + phase * (b->vx - a->vx), a->vy + phase * (b->vy - a->vy), a->vz + phase * (b->vz - a->vz)};
        }
        if (ends[0].vz < hd_mission_near || ends[1].vz < hd_mission_near)
            continue;
        hd_effect_stroke(ends, focal, 0.0f, 1, corners);
        const GpuDrawPrimitive *draw = &line->draw;
        HD_TRANSLUCENT_FACE *face = &line->face;
        face->first = mesh->count;
        face->count = 6;
        face->blend = (draw->page >> 5) & 3u;
        for (uint32 j = 0; j < 6; ++j)
        {
            uint32 corner = indices[j];
            VID_VERTEX16 vertex = hd_effect_vertex(&corners[corner], draw->vertex[corner / 2u].rgb);
            vertex.tex[2] |= draw->flags & GPU_DRAW_BLEND;
            vertices[mesh->count++] = vertex;
        }
        uint32 first = renderer->translucent_count;
        if (!hd_queue_primitive(mesh, face, draw, data, hd_mission.local_quad_center, hd_mission.detail_line_bucket, stencil, renderer->screen_effect_material))
            return -1;
        uint32 rank = HD_DETAIL_LINE_CAPACITY - i;
        for (uint32 j = first; j < renderer->translucent_count; ++j)
            renderer->translucent[j].order = order + rank * 3u + j - first;
    }
    if (mesh->count)
        vid_mesh_commit_range(mesh->geometry, 0, mesh->count);
    return (sint32)(mesh->count / 6u);
}

static void hd_local_source_material(HD_LOCAL_QUAD *quad, uint16 page, uint16 clut, uint32 u, uint32 v, uint32 width, uint32 height, float intensity)
{
    static const uint8 corners[2][3] = {{0, 1, 2}, {1, 2, 3}};
    const uint32 color = hd_effect_color(quad->source_color, intensity);
    for (uint32 half = 0; half < 2; ++half)
    {
        GpuDrawPrimitive draw = {.clip = {-32768, -32768, 32767, 32767}, .count = 3, .page = page,
            .clut = clut, .flags = GPU_DRAW_TEXTURE | GPU_DRAW_BLEND};
        for (uint32 vertex = 0; vertex < 3; ++vertex)
        {
            const uint32 corner = corners[half][vertex];
            draw.vertex[vertex].u = u + ((corner & 1u) ? width - 1u : 0u);
            draw.vertex[vertex].v = v + ((corner & 2u) ? height - 1u : 0u);
            draw.vertex[vertex].rgb = color;
        }
        quad->draw[half] = draw;
    }
}

static sint32 hd_weather_material(HD_LOCAL_QUAD *quad, const VECTORF points[4], float phase)
{
    float depth = 0.0f;
    for (uint32 i = 0; i < 4; ++i)
        depth += fmaxf(0.0f, points[i].vz) / 16.0f;
    if (depth < 300.0f)
        return 0;
    quad->bucket = (uint16)hd_effect_truncate(fminf(4094.0f, depth));
    const float a = quad->corners[0][0].vy, b = quad->corners[1][0].vy;
    const float height = a + phase * (b - a);
    const float intensity = fmaxf(0.0f, 1.0f - fmaxf(0.0f, height) / 16384.0f) *
        (1.0f - fmaxf(0.0f, 556.0f - depth) / 256.0f);
    const uint32 span = depth < 1536.0f ? 64u : 32u;
    const uint16 clut = (uint16)(0x4dd6u + 64u * quad->weather_layer + (height > 0.0f ? 128u : 0u));
    hd_local_source_material(quad, quad->weather_page, clut, quad->weather_variant * span, 64u - span, span, span / 2u, intensity);
    return 1;
}

static sint32 hd_draw_local_quads(HD_MESH *mesh, VID_VERTEX16 *vertices, const float projection[HD_DRAW_VECTORS][4], float phase, sint32 stencil, uint32 parts)
{
    static const uint8 indices[2][3] = {{0, 1, 2}, {1, 2, 3}};
    static const uint32 form_parts[] = {HD_MISSION_WEATHER, HD_MISSION_DETAIL_STRIPS, HD_MISSION_DETAIL_SPRITES, HD_MISSION_DETAIL_SPRITES};
    HD_RENDERER *renderer = hd_mission.renderer;
    uint64 order = (uint64)renderer->translucent_count << 32;
    MATRIXF view;
    hd_effect_view(phase, &view);
    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    const float focal = projection[7][0];
    sint32 drawn = 0;
    const uint32 sources = (parts & (HD_MISSION_WEATHER | HD_MISSION_DETAIL_SPRITES)) ? hd_mission.local_source_count : 0u;
    for (uint32 i = 0; i < sources + hd_mission.local_quad_count; ++i)
    {
        HD_LOCAL_QUAD *quad = i < sources ? hd_mission.local_source_order[i] : hd_mission.local_quad_order[i - sources];
        if (!quad->halves || !(parts & form_parts[quad->form]))
            continue;
        sint32 overlay = quad->form == HD_LOCAL_STRIP || quad->form == HD_LOCAL_BILLBOARD;
        VECTORF points[4];
        for (uint32 j = 0; j < 4; ++j)
        {
            const SVECTOR *a = &quad->corners[0][j], *b = &quad->corners[1][j];
            const VECTORF local = {a->vx + phase * (b->vx - a->vx), a->vy + phase * (b->vy - a->vy), a->vz + phase * (b->vz - a->vz)};
            ApplyMatrixf(&view, &local, &points[j]);
            if (quad->form == HD_LOCAL_PLANE)
                points[j].vz += 9216.0f;
        }
        if (quad->form == HD_LOCAL_WEATHER && !hd_weather_material(quad, points, phase))
            continue;
        if (overlay && !hd_prepare_effect_materials(renderer, renderer->screen_effect_material, 0))
            return -1;
        if (quad->form == HD_LOCAL_STRIP)
        {
            float zoom = (quad->size[0] + phase * (quad->size[1] - quad->size[0])) / focal;
            VECTORF ends[2] = {points[2], points[1]};
            for (uint32 j = 0; j < 2; ++j)
            {
                ends[j].vx *= zoom;
                ends[j].vy *= zoom;
                ends[j].vz += 4096.0f;
            }
            if (ends[0].vz < hd_mission_near || ends[1].vz < hd_mission_near)
                continue;
            hd_effect_stroke(ends, focal, 140.0f, 0, points);
        }
        else if (quad->form == HD_LOCAL_BILLBOARD)
        {
            VECTORF center = points[0];
            center.vz += 14336.0f;
            if (center.vz < hd_mission_near)
                continue;
            float units = center.vz / focal;
            const float size = fmaxf(2.0f, (23686.0f - center.vz) / 4096.0f) * units;
            const float intensity = fmaxf(0.0f, 1.0f - fabsf(center.vz - 7168.0f) / 16384.0f);
            hd_local_source_material(quad, 0x38, 0x4616, 0xf0, 0x10, 16, 16, intensity);
            const float offset = size * 0.5f;
            for (uint32 j = 0; j < 4; ++j)
                points[j] = (VECTORF){center.vx - offset + (j & 1u) * size, center.vy - offset + (j >> 1) * size, center.vz};
        }
        HD_TRANSLUCENT_FACE *face = &quad->face;
        const GpuDrawPrimitive *material = &quad->draw[(quad->halves & 1u) ? 0 : 1];
        face->first = mesh->count;
        face->blend = (material->page >> 5) & 3u;
        for (uint32 half = 0; half < 2; ++half)
        {
            if (!(quad->halves & (1u << half)))
                continue;
            const GpuDrawPrimitive *primitive = &quad->draw[half];
            uint16 region[2];
            uint16 sampling = hd_surface_sampling(primitive, region, HD_SAMPLE_ATLAS);
            for (uint32 j = 0; j < 3; ++j)
            {
                const GpuDrawVertex *source = &primitive->vertex[j];
                VID_VERTEX16 vertex = hd_effect_vertex(&points[indices[half][j]], source->rgb);
                vertex.uv[0] = (sint16)source->u;
                vertex.uv[1] = (sint16)source->v;
                vertex.tex[0] = primitive->page;
                vertex.tex[1] = primitive->clut;
                vertex.tex[2] |= (uint16)primitive->flags | sampling;
                if (sampling)
                    memcpy(vertex.rect, region, sizeof(region));
                vertices[mesh->count++] = vertex;
            }
        }
        face->count = mesh->count - face->first;
        uint32 first = renderer->translucent_count;
        if (!hd_queue_primitive(mesh, face, material, data, hd_mission.local_quad_center, quad->bucket, stencil, overlay ? renderer->screen_effect_material : renderer->effect_material))
            return -1;
        /* screen overlays link forward and world quads prepend */
        uint32 rank = overlay ? HD_LOCAL_QUAD_CAPACITY - i : i;
        for (uint32 j = first; j < renderer->translucent_count; ++j)
            renderer->translucent[j].order = order + rank * 3u + j - first;
        ++drawn;
    }
    return drawn;
}

static sint32 hd_mesh_effect_points(const HD_MESH_EFFECT_QUAD *quad, float phase, float focal, VECTORF points[4])
{
    const HD_MISSION_OBJECT *object = &hd_mission.objects[quad->slot];
    HD_POSE pose = hd_view_pose(hd_mission.camera, object->pose, object->level, phase);
    MATRIXF rotation;
    QuatMatrixf(&pose.rotation, &rotation);
    if (quad->form == HD_MESH_EFFECT_RING)
    {
        for (uint32 i = 0; i < 4; ++i)
        {
            const VECTORF *a = &quad->source.corners[0][i], *b = &quad->source.corners[1][i];
            const VECTORF local = {a->vx + phase * (b->vx - a->vx), a->vy + phase * (b->vy - a->vy), a->vz + phase * (b->vz - a->vz)};
            ApplyMatrixf(&rotation, &local, &points[i]);
            points[i].vx = (points[i].vx + pose.translation.vx) * pose.scale;
            points[i].vy = (points[i].vy + pose.translation.vy) * pose.scale;
            points[i].vz = (points[i].vz + pose.translation.vz) * pose.scale;
        }
        return 1;
    }
    sint32 glow = quad->form == HD_MESH_EFFECT_GLOW;
    const SVECTOR anchor = {0, 0, glow ? SCENE_MESH_GLOW_Z : SCENE_MESH_BILLBOARD_Z};
    VECTORF center = hd_aircraft_effect_point(&anchor, &anchor, &rotation, &pose, 1.0f);
    if (center.vz < hd_mission_near)
        return 0;
    float width = glow ? SCENE_MESH_GLOW_WIDTH : SCENE_MESH_BILLBOARD_WIDTH;
    float minimum = glow ? SCENE_MESH_GLOW_MIN_SIZE : SCENE_MESH_BILLBOARD_MIN_SIZE;
    width = fmaxf(width, minimum * center.vz / focal);
    for (uint32 i = 0; i < 4; ++i)
    {
        float x = glow ? quad->source.offsets[i][0] : (i & 1u) ? 0.5f : -0.5f;
        float y = glow ? quad->source.offsets[i][1] : (i & 2u) ? 0.5f : -0.5f;
        points[i] = (VECTORF){center.vx + x * width, center.vy + y * width, center.vz};
    }
    return 1;
}

static sint32 hd_draw_mesh_effects(HD_MESH *mesh, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], float phase, float focal, sint32 stencil)
{
    static const uint8 indices[2][3] = {{0, 1, 2}, {1, 2, 3}};
    HD_RENDERER *renderer = hd_mission.renderer;
    uint64 order = (uint64)renderer->translucent_count << 32;
    sint32 drawn = 0;
    for (uint32 i = 0; i < hd_mission.mesh_billboard_count + hd_mission.mesh_effect_count; ++i)
    {
        HD_MESH_EFFECT_QUAD *quad = i < hd_mission.mesh_billboard_count ? hd_mission.mesh_billboard_order[i] :
            hd_mission.mesh_effect_order[i - hd_mission.mesh_billboard_count];
        VECTORF points[4];
        if (!quad->halves || !hd_mesh_effect_points(quad, phase, focal, points))
            continue;
        const GpuDrawPrimitive *material = &quad->draw[(quad->halves & 1u) ? 0 : 1];
        HD_TRANSLUCENT_FACE *face = &quad->face;
        face->first = mesh->count;
        face->blend = (material->page >> 5) & 3u;
        for (uint32 half = 0; half < 2; ++half)
        {
            if (!(quad->halves & (1u << half)))
                continue;
            const GpuDrawPrimitive *draw = &quad->draw[half];
            uint16 region[2];
            uint16 sampling = hd_surface_sampling(draw, region, HD_SAMPLE_CATALOG);
            for (uint32 j = 0; j < 3; ++j)
            {
                uint32 corner = indices[half][j];
                const GpuDrawVertex *source = &draw->vertex[j];
                VID_VERTEX16 vertex = hd_effect_vertex(&points[corner], source->rgb);
                vertex.uv[0] = (sint16)source->u;
                vertex.uv[1] = (sint16)source->v;
                vertex.tex[0] = draw->page;
                vertex.tex[1] = draw->clut;
                vertex.tex[2] |= (uint16)draw->flags | sampling;
                if (sampling)
                {
                    vertex.rect[0] = region[0];
                    vertex.rect[1] = region[1];
                }
                vertices[mesh->count++] = vertex;
            }
        }
        face->count = mesh->count - face->first;
        uint32 first = renderer->translucent_count;
        const sint32 bucket = quad->native ? hd_effect_truncate(points[0].vz / 8.0f) : (sint32)quad->bucket;
        if (!hd_queue_primitive(mesh, face, material, data, hd_mission.screen_effect_center, bucket, stencil, renderer->effect_material))
            return -1;
        const uint32 rank = quad->native ? i : hd_mission.mesh_billboard_count + hd_mission.mesh_effect_observed - quad->draw_order;
        for (uint32 j = first; j < renderer->translucent_count; ++j)
            renderer->translucent[j].order = order + rank * 4u + j - first;
        ++drawn;
    }
    return drawn;
}

static sint32 hd_draw_radial(HD_MESH *mesh, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], float phase, float focal, sint32 stencil, uint32 group)
{
    static const uint8 quad[6] = {0, 1, 2, 2, 1, 3};
    MATRIXF view;
    hd_effect_view(phase, &view);
    sint32 drawn = 0;
    for (uint32 i = 0; i < hd_mission.radial_count; ++i)
    {
        const HD_RADIAL *radial = &hd_mission.radial[hd_mission.radial_order[i]];
        const HD_EFFECT_SURFACE *surface = &radial->surface;
        if (!surface->observed)
            continue;
        VECTORF center = hd_effect_point(radial->position[0], radial->position[1], &view, phase);
        if (center.vz < hd_mission_near)
            continue;
        uint32 count = 0;
        if (!radial->sectors)
        {
            float size = center.vz / focal;
            for (uint32 j = 0; j < 6; ++j)
            {
                VECTORF point = {center.vx + (quad[j] & 1u) * size, center.vy + (quad[j] >> 1) * size, center.vz};
                VID_VERTEX16 vertex = hd_effect_vertex(&point, surface->color[0]);
                vertex.tex[2] |= GPU_DRAW_BLEND;
                vertices[mesh->count + count++] = vertex;
            }
        }
        else
        {
            float radius[2];
            for (uint32 j = 0; j < 2; ++j)
                radius[j] = radial->radius[0][j] + phase * (radial->radius[1][j] - radial->radius[0][j]);
            uint32 step = 4096u / radial->sectors;
            for (uint32 j = 0; j < radial->sectors; ++j)
            {
                VECTORF points[4];
                for (uint32 k = 0; k < 2; ++k)
                {
                    uint32 angle = (j + k) * step;
                    float x = rsin(angle) / 4096.0f, y = rcos(angle) / 4096.0f;
                    points[2 * k] = (VECTORF){center.vx + x * radius[1], center.vy + y * radius[1], center.vz};
                    points[2 * k + 1] = (VECTORF){center.vx + x * radius[0], center.vy + y * radius[0], center.vz};
                }
                if (!radial->annulus)
                {
                    points[0] = center;
                    points[2] = points[3];
                }
                for (uint32 k = 0; k < (radial->annulus ? 6u : 3u); ++k)
                {
                    uint32 corner = radial->annulus ? quad[k] : k;
                    VID_VERTEX16 vertex = hd_effect_vertex(&points[corner], surface->color[corner]);
                    vertex.tex[2] |= GPU_DRAW_BLEND;
                    vertices[mesh->count + count++] = vertex;
                }
            }
        }
        if (!hd_queue_effect_bucket(surface, mesh, &hd_mission.radial_faces[i], data, hd_mission.render_center, radial->bucket, stencil, count))
            return -1;
        hd_order_render_packet(group, radial->packet);
        drawn += radial->sectors ? radial->sectors : 1;
    }
    return drawn;
}

static sint32 hd_draw_render_meshes(HD_MESH *mesh, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], float phase, sint32 stencil, uint32 group)
{
    static const uint8 quad[6] = {0, 1, 2, 2, 1, 3};
    MATRIXF view, rotation;
    hd_effect_view(phase, &view);
    uint32 active = EFFECT_RENDER_CAPACITY;
    VECTORF center = {0};
    float scale = 0.0f;
    for (uint32 i = 0; i < hd_mission.render_mesh_count; ++i)
    {
        HD_RENDER_MESH_DRAW *draw = &hd_mission.render_mesh_draws[i];
        if (!draw->surface.observed)
            continue;
        if (active != draw->slot)
        {
            active = draw->slot;
            const HD_RENDER_MESH_POSE *pose = &hd_mission.render_mesh[active];
            center = hd_effect_point(pose->position[0], pose->position[1], &view, phase);
            scale = pose->scale[0] + phase * (pose->scale[1] - pose->scale[0]);
            QUATF model;
            SlerpQuatf(&pose->rotation[0], &pose->rotation[1], phase, &model);
            QuatMatrixf(&model, &rotation);
        }
        VECTORF points[4];
        for (uint32 pair = 0; pair < 2; ++pair)
        {
            uint32 angle = (draw->sector + pair) * (4096u / HD_RENDER_MESH_SECTORS);
            sint32 x = rsin(angle), y = rcos(angle);
            SVECTOR local_points[2] = {{(sint16)(x * 3 / 4), (sint16)(y * 3 / 4), 0, 0}, {(sint16)x, (sint16)y, 0, 0}};
            for (uint32 corner = 0; corner < 2; ++corner)
            {
                float unit = scale / 4096.0f;
                VECTORF local = {local_points[corner].vx * unit, local_points[corner].vy * unit, 0.0f}, world, eye;
                ApplyMatrixf(&rotation, &local, &world);
                ApplyMatrixf(&view, &world, &eye);
                points[2 * pair + corner] = (VECTORF){eye.vx + center.vx, eye.vy + center.vy, eye.vz + center.vz};
            }
        }
        for (uint32 j = 0; j < 6; ++j)
        {
            uint32 corner = quad[j];
            VID_VERTEX16 vertex = hd_effect_vertex(&points[corner], draw->surface.color[corner]);
            vertex.tex[2] |= GPU_DRAW_BLEND;
            vertices[mesh->count + j] = vertex;
        }
        if (!hd_queue_effect_bucket(&draw->surface, mesh, &draw->face, data, hd_mission.render_center, draw->bucket, stencil, 6))
            return 0;
        hd_order_render_packet(group, draw->packet);
    }
    return 1;
}

static sint32 hd_draw_segments(HD_MESH *mesh, VID_VERTEX16 *vertices, float data[HD_DRAW_VECTORS][4], float phase, sint32 stencil, uint32 group)
{
    static const uint8 quad[6] = {0, 1, 2, 2, 1, 3};
    MATRIXF view;
    hd_effect_view(phase, &view);
    VECTORF anchors[2];
    uint32 active = EFFECT_SEGMENT_CAPACITY;
    for (uint32 i = 0; i < hd_mission.segment_count; ++i)
    {
        HD_SEGMENT_DRAW *draw = hd_mission.segment_draws[i];
        const HD_SEGMENT *segment = &hd_mission.segments[draw->slot];
        if (!draw->surface.observed)
            continue;
        if (active != draw->slot)
        {
            active = draw->slot;
            for (uint32 j = 0; j < 2; ++j)
                anchors[j] = hd_effect_point(segment->position[0][j], segment->position[1][j], &view, phase);
        }
        for (uint32 j = 0; j < 6; ++j)
        {
            uint32 corner = quad[j];
            VECTORF point = anchors[(draw->second >> corner) & 1u];
            point.vx += draw->offset[0][corner][0] + phase * (draw->offset[1][corner][0] - draw->offset[0][corner][0]);
            point.vy += draw->offset[0][corner][1] + phase * (draw->offset[1][corner][1] - draw->offset[0][corner][1]);
            if (point.vz > 0.0f && point.vz <= hd_mission_near)
            {
                /* retain the original near-plane silhouette inside the HD depth range */
                float depth = hd_mission_near + 0.01f;
                float factor = depth / point.vz;
                point = (VECTORF){point.vx * factor, point.vy * factor, depth};
            }
            VID_VERTEX16 vertex = hd_effect_vertex(&point, draw->surface.color[corner]);
            vertex.tex[2] |= GPU_DRAW_BLEND;
            vertices[mesh->count + j] = vertex;
        }
        if (!hd_queue_effect_bucket(&draw->surface, mesh, &draw->face, data, hd_mission.render_center, segment->bucket, stencil, 6))
            return 0;
        hd_order_render_packet(group, draw->order);
    }
    return 1;
}

static sint32 hd_mission_draw_effects(float phase, const float projection[HD_DRAW_VECTORS][4], uint32 parts)
{
    uint32 trails = (parts & HD_MISSION_TRAILS) ? hd_mission.trail_count : 0;
    uint32 engines = (parts & HD_MISSION_ENGINES) ? hd_mission.engine_count : 0;
    HD_RENDERER *renderer = hd_mission.renderer;
    sint32 stencil = vid_mask_available();
    uint32 quads = trails + engines * HD_ENGINE_QUADS;
    sint32 halo = (parts & HD_MISSION_HALO) && hd_mission.halo.bytes;
    uint32 drift = (parts & HD_MISSION_DRIFT) ? hd_mission.drift_primitives : 0;
    uint32 radial = (parts & HD_MISSION_RADIAL) ? hd_mission.radial_sectors : 0;
    uint32 render_meshes = (parts & HD_MISSION_EFFECT_MESH) ? hd_mission.render_mesh_count : 0;
    uint32 segments = (parts & HD_MISSION_SEGMENTS) ? hd_mission.segment_count : 0;
    uint32 cockpit = (parts & HD_MISSION_COCKPIT_EFFECT) ? hd_mission.cockpit_effect.count : 0;
    sint32 scene_halo = (parts & HD_MISSION_SCENE_HALO) && hd_mission.scene_halo.color;
    uint32 screen_triangles = cockpit + (scene_halo ? HD_SCENE_HALO_SECTORS : 0u);
    uint32 local_quads = (parts & (HD_MISSION_DETAIL_STRIPS | HD_MISSION_DETAIL_SPRITES)) ? hd_mission.local_quad_count : 0;
    if (parts & (HD_MISSION_WEATHER | HD_MISSION_DETAIL_SPRITES))
        local_quads += hd_mission.local_source_count;
    uint32 mesh_effects = (parts & HD_MISSION_MESH_EFFECTS) ? hd_mission.mesh_effect_count + hd_mission.mesh_billboard_count : 0;
    uint32 count = quads + drift + radial + render_meshes + segments + (halo ? HD_HALO_SECTORS : 0) + screen_triangles + local_quads + mesh_effects;
    if (!count)
        return 0;
    HD_MESH *mesh = &hd_mission.effect_mesh;
    if (!hd_prepare_effect_materials(renderer, renderer->effect_material, 1) || (screen_triangles && !hd_prepare_effect_materials(renderer, renderer->screen_effect_material, 0)))
        return -1;
    if (count > hd_mission.effect_capacity)
    {
        uint32 capacity = hd_mission.effect_capacity * 2u + 32u;
        if (capacity < count)
            capacity = count;
        VID_GEOMETRY *geometry = vid_mesh_create_16(capacity * 6u);
        if (!geometry)
            return -1;
        vid_mesh_free(mesh->geometry);
        mesh->geometry = geometry;
        hd_mission.effect_capacity = capacity;
    }

    if (trails)
    {
        MATRIXF view;
        hd_effect_view(phase, &view);
        for (uint32 family = 0; family < HD_TRAIL_FAMILIES; ++family)
            for (uint32 group = 0; group < HD_TRAIL_GROUPS; ++group)
                for (uint32 i = 0; i < HD_TRAIL_SECTIONS; ++i)
                {
                    HD_TRAIL_SECTION *section = &hd_mission.trail_sections[family][group][i];
                    if (section->published)
                        for (uint32 j = 0; j < (family == HD_TRAIL_QUAD ? 4u : 2u); ++j)
                            section->view[j] = hd_effect_point(section->position[0][j], section->position[1][j], &view, phase);
                }
    }

    float data[HD_DRAW_VECTORS][4];
    memcpy(data, projection, sizeof(data));
    const float focal = hd_mission.projection.distance;
    data[7][0] = focal;
    data[13][1] = 0.0f;
    VID_VERTEX16 *vertices = vid_mesh_data_16(mesh->geometry);
    mesh->count = 0;
    for (uint32 i = 0; i < trails; ++i)
    {
        const HD_TRAIL_DRAW *trail = &hd_mission.trail_draws[i];
        if (!trail->surface.observed || !hd_trail_vertices(vertices + mesh->count, trail, focal))
            continue;
        float depth = hd_trail_side(trail->family, trail->ends[0], trail->family == HD_TRAIL_QUAD ? 0 : 2048).vz;
        if (!hd_queue_effect(&trail->surface, mesh, &hd_mission.effect_faces[i], data, hd_mission.trail_center, depth, stencil, 6))
            return -1;
    }
    uint32 local_quad_start = mesh->count;
    sint32 local_quad_drawn = local_quads ? hd_draw_local_quads(mesh, vertices, data, phase, stencil, parts) : 0;
    if (local_quad_drawn < 0)
        return -1;
    uint32 local_quad_vertices = mesh->count - local_quad_start;
    uint32 drift_start = mesh->count;
    sint32 drift_drawn = drift ? hd_draw_drift(mesh, vertices, data, phase, focal, stencil) : 0;
    if (drift_drawn < 0)
        return -1;
    uint32 drift_vertices = mesh->count - drift_start;
    uint32 radial_start = mesh->count;
    uint32 render_group = renderer->translucent_count;
    sint32 radial_drawn = radial ? hd_draw_radial(mesh, vertices, data, phase, focal, stencil, render_group) : 0;
    if (radial_drawn < 0)
        return -1;
    uint32 radial_vertices = mesh->count - radial_start;
    if (render_meshes && !hd_draw_render_meshes(mesh, vertices, data, phase, stencil, render_group))
        return -1;
    if (segments && !hd_draw_segments(mesh, vertices, data, phase, stencil, render_group))
        return -1;
    uint64 cockpit_order = ((uint64)render_group << 32) + ((uintptr_t)hd_mission.cockpit_effect.first - (uintptr_t)hd_mission.render_first);
    if (cockpit && !hd_draw_screen_effect(&hd_mission.cockpit_effect, mesh, vertices, data, phase, 2, stencil, cockpit_order))
        return -1;
    const sint32 halo_triangles = scene_halo ? hd_draw_scene_halo(mesh, vertices, data, phase, stencil) : 0;
    if (halo_triangles < 0)
        return -1;
    screen_triangles = cockpit + (uint32)halo_triangles;
    uint32 mesh_effect_start = mesh->count;
    sint32 mesh_effects_drawn = mesh_effects ? hd_draw_mesh_effects(mesh, vertices, data, phase, focal, stencil) : 0;
    if (mesh_effects_drawn < 0)
        return -1;
    uint32 mesh_effect_vertices = mesh->count - mesh_effect_start;
    data[4][0] = projection[4][0];
    for (uint32 i = 0; i < engines; ++i)
    {
        const HD_ENGINE_DRAW *draw = &hd_mission.engine_draws[i];
        const HD_AIRCRAFT *aircraft = &hd_mission.aircraft[draw->slot];
        if (!aircraft->seen)
            continue;
        HD_POSE pose = hd_mission_aircraft_pose(aircraft, phase);
        const float scale = (float)(1u << aircraft->mesh_level) / (float)(1u << aircraft->level);
        pose.translation.vx *= scale;
        pose.translation.vy *= scale;
        pose.translation.vz *= scale;
        pose.scale /= scale;
        MATRIXF rotation;
        QuatMatrixf(&pose.rotation, &rotation);
        for (uint32 j = 0; j < HD_ENGINE_QUADS; ++j)
        {
            const HD_ENGINE_FACE *face = &draw->faces[j];
            if (!face->seen)
                continue;
            float depth = hd_engine_vertices(vertices + mesh->count, face, &rotation, &pose, phase);
            if (!hd_queue_effect(&face->surface, mesh, &hd_mission.effect_faces[trails + i * HD_ENGINE_QUADS + j], data, hd_mission.engine_center, depth, stencil, 6))
                return -1;
        }
    }
    sint32 drawn = (sint32)((mesh->count - local_quad_vertices - mesh_effect_vertices - drift_vertices - radial_vertices - screen_triangles * 3u) / 6u) + local_quad_drawn + mesh_effects_drawn + drift_drawn + radial_drawn + (sint32)screen_triangles;
    if (halo)
    {
        sint32 triangles = hd_draw_halo(mesh, hd_mission.effect_faces + quads, vertices, data, phase, stencil);
        if (triangles < 0)
            return -1;
        drawn += triangles;
    }
    if (mesh->count)
        vid_mesh_commit_range(mesh->geometry, 0, mesh->count);
    return drawn;
}

sint32 hd_mission_draw_world(VID_RECT viewport, float phase, uint32 texture_window, uint32 parts)
{
    if (!hd_mission.view_valid || hd_mission.step_open)
        return 0;
    float data[HD_DRAW_VECTORS][4] = {0};
    if (!hd_begin_geometry_pass(hd_mission.renderer, viewport, hd_mission.projection.distance, hd_mission_near, hd_mission_far, texture_window, data))
        return -1;
    hd_sync_vram(hd_mission.renderer);
    phase = phase < 0.0f ? 0.0f : phase > 1.0f ? 1.0f : phase;
    data[13][0] = (hd_mission.shake[0][0] + phase * (hd_mission.shake[1][0] - hd_mission.shake[0][0])) * 2.0f * viewport.h / (240.0f * viewport.w);
    data[13][3] = -(hd_mission.shake[0][1] + phase * (hd_mission.shake[1][1] - hd_mission.shake[0][1])) * (2.0f / 240.0f);
    sint32 detail = 0;
    sint32 detail_lines = (parts & HD_MISSION_DETAIL_LINES) && hd_mission.detail_line_count;
    sint32 background = hd_mission.detail_line_bucket == 4094;
    if (detail_lines && background)
    {
        detail = hd_draw_detail_lines(data, phase);
        if (detail < 0 || !hd_draw_translucent(hd_mission.renderer))
            return -1;
    }
    sint32 flare = (parts & HD_MISSION_BACKGROUND_FLARE) ? hd_draw_flare(data, phase, 0) : 0;
    if (flare < 0)
        return -1;
    if (flare || detail)
        vid_pass(data[5][3] ? hd_mission.renderer->world_mask[0][0] : hd_mission.renderer->material[0]);
    sint32 backdrop = 0;
    if ((parts & HD_MISSION_FAR_TERRAIN) && hd_mission.far_terrain_seen && hd_mission.far_terrain.count)
    {
        float backdrop_data[HD_DRAW_VECTORS][4];
        memcpy(backdrop_data, data, sizeof(backdrop_data));
        backdrop = hd_mission_draw_terrain(phase, backdrop_data, HD_MISSION_FAR_TERRAIN);
        /* the far plane was drawn as a backdrop before the world ordering table */
        if (backdrop < 0 || !vid_clear_depth())
            return -1;
        vid_pass(data[5][3] ? hd_mission.renderer->world_mask[0][0] : hd_mission.renderer->material[0]);
    }
    /* the terrain edge blends against the background before opaque objects */
    sint32 terrain = (parts & HD_MISSION_TERRAIN) ? hd_mission_draw_terrain(phase, data, HD_MISSION_TERRAIN) : 0;
    data[4][2] = data[4][3] = 0.0f;
    if (detail_lines && !background)
    {
        detail = hd_draw_detail_lines(data, phase);
        if (detail < 0)
            return -1;
    }
    sint32 effects = hd_mission_draw_effects(phase, data, parts);
    sint32 particle = (parts & HD_MISSION_PARTICLES) ? hd_mission_draw_particles(phase, data) : 0;
    sint32 meshes = (parts & HD_MISSION_MESHES) ? hd_mission_draw_meshes(phase, data) : 0;
    sint32 aircraft = (parts & HD_MISSION_AIRCRAFT) ? hd_mission_draw_aircraft(phase, data) : 0;
    if (effects < 0 || particle < 0 || meshes < 0 || aircraft < 0 || terrain < 0 || !hd_draw_translucent(hd_mission.renderer))
        return -1;
    return backdrop + flare + detail + effects + particle + meshes + aircraft + terrain;
}

static sint32 hd_draw_native_panorama(VID_RECT viewport, float phase)
{
    const float distance = (float)hd_mission.panorama.height - hd_flare_camera_height(phase);
    const float brightness = 1.0f - fmaxf(0.0f, (distance - 4000.0f) / 32768.0f);
    if (brightness <= 0.0f)
        return 0;
    enum { SECTORS = 32 };
    HD_MESH *mesh = &hd_mission.panorama.mesh;
    if (!mesh->geometry)
        mesh->geometry = vid_mesh_create_16(SECTORS * 6u);
    HD_RENDERER *renderer = hd_mission.renderer;
    if (!mesh->geometry || !hd_prepare_effect_materials(renderer, renderer->screen_effect_material, 0))
        return -1;
    float data[HD_DRAW_VECTORS][4] = {0};
    if (!hd_begin_geometry_pass(renderer, viewport, hd_mission.projection.distance, hd_mission_near, hd_mission_far, 0, data))
        return -1;
    data[7][0] = hd_mission.projection.distance;
    MATRIXF view;
    hd_effect_view(phase, &view);
    const uint32 word = hd_mission.panorama.color;
    const uint32 color = (uint32)((word & 255u) * brightness) << 16 |
        (uint32)(((word >> 8u) & 255u) * brightness) << 8 | (uint32)(((word >> 16u) & 255u) * brightness);
    const uint16 page = (word >> 24u) ? 0x59u : 0x39u;
    const uint16 clut = 0x4ED6u;
    const sint32 wide = hd_mission.panorama.wide;
    const float half_height = wide ? 1536.0f : 768.0f;
    VECTORF corners[SECTORS][2];
    for (uint32 i = 0; i < SECTORS; ++i)
    {
        const float angle = (float)i * (128.0f * RAD12);
        const float x = 16384.0f * sinf(angle), z = 16384.0f * cosf(angle);
        for (uint32 j = 0; j < 2; ++j)
        {
            const VECTORF point = {x, distance * 0.25f + (j ? half_height : -half_height), z};
            ApplyMatrixf(&view, &point, &corners[i][j]);
        }
    }
    const GpuDrawPrimitive draw = {
        .clip = {-32768, -32768, 32767, 32767}, .page = page,
        .flags = GPU_DRAW_TEXTURE | GPU_DRAW_BLEND, .mask = 1,
    };
    const sint32 stencil = vid_mask_available();
    VID_VERTEX16 *vertices = vid_mesh_data_16(mesh->geometry);
    if (!vertices)
        return -1;
    HD_TRANSLUCENT_FACE faces[SECTORS];
    static const uint8 order[] = {0, 1, 2, 2, 1, 3};
    for (uint32 i = 0; i < SECTORS; ++i)
    {
        const uint32 u = (i & 3u) * 64u;
        const uint32 v = 128u + (wide ? ((i << 4u) & 64u) : ((i << 3u) & 96u));
        const uint32 height = wide ? 64u : 32u;
        for (uint32 j = 0; j < 6; ++j)
        {
            const uint32 corner = order[j];
            const VECTORF *point = &corners[(i + (corner & 1u)) % SECTORS][corner >> 1u];
            VID_VERTEX16 vertex = hd_effect_vertex(point, color);
            vertex.uv[0] = (sint16)(u + ((corner & 1u) ? 63 : 0));
            vertex.uv[1] = (sint16)(v + ((corner & 2u) ? height - 1u : 0));
            vertex.tex[0] = page;
            vertex.tex[1] = clut;
            vertex.tex[2] |= (uint16)draw.flags | HD_DRAW_FILTERED;
            vertex.rect[0] = (uint16)(u | (v << 8u));
            vertex.rect[1] = (uint16)(63u | ((height - 1u) << 8u));
            vertices[i * 6u + j] = vertex;
        }
        faces[i] = (HD_TRANSLUCENT_FACE){.first = i * 6u, .count = 6, .blend = (page >> 5u) & 3u};
        if (!hd_queue_primitive(mesh, &faces[i], &draw, data, (XY){0}, 32 - (sint32)i, stencil, renderer->screen_effect_material))
            return -1;
    }
    vid_mesh_commit_range(mesh->geometry, 0, SECTORS * 6u);
    return hd_draw_translucent(renderer) ? 1 : -1;
}

sint32 hd_mission_draw_sky(VID_RECT viewport, float phase)
{
    if (!hd_mission.view_valid || hd_mission.step_open || !hd_sky_frame.valid)
        return 0;
    HD_UI_FRAME *prior = hd_ui_frame;
    hd_ui_frame = &hd_sky_frame;
    sint32 drawn = hd_ui_draw_frame(viewport, 0, phase);
    if (drawn >= 0 && hd_mission.panorama.active)
    {
        const sint32 panorama = hd_draw_native_panorama(viewport, phase);
        drawn = panorama < 0 ? -1 : drawn + panorama;
    }
    hd_ui_frame = prior;
    return drawn;
}

static sint32 hd_mission_draw(VID_RECT viewport, float phase)
{
    const uint32 parts = HD_MISSION_MESHES | HD_MISSION_AIRCRAFT | HD_MISSION_TERRAIN | HD_MISSION_FAR_TERRAIN | HD_MISSION_PARTICLES | HD_MISSION_TRAILS | HD_MISSION_ENGINES | HD_MISSION_HALO | HD_MISSION_DRIFT | HD_MISSION_RADIAL | HD_MISSION_EFFECT_MESH | HD_MISSION_SEGMENTS | HD_MISSION_COCKPIT_EFFECT | HD_MISSION_SCENE_HALO | HD_MISSION_BACKGROUND_FLARE | HD_MISSION_WEATHER | HD_MISSION_DETAIL_STRIPS | HD_MISSION_DETAIL_LINES | HD_MISSION_DETAIL_SPRITES | HD_MISSION_MESH_EFFECTS;
    return hd_mission_draw_sky(viewport, phase) >= 0 && hd_mission_draw_world(viewport, phase, 0, parts) >= 0 &&
           hd_mission_draw_heat(viewport, phase) >= 0 && (!hd_ui_frame->valid || hd_ui_draw_frame(viewport, 0, phase) >= 0);
}

sint32 hd_mission_prepare_heat(VID_RECT viewport)
{
    if (!hd_mission.heat_count)
        return 1;
    HD_RENDERER *renderer = hd_mission.renderer;
    if (!renderer)
        return 0;
    if (!renderer->heat_shader)
    {
        static const char vertex[] =
            "layout(location=0) in vec4 aPos; uniform vec4 uDraw[34];\n"
            "out vec2 vUV; out vec4 vColor; out float vDepth; out vec2 vFog;\n"
            "void main(){ vUV=mix(uDraw[1].xy,uDraw[1].zw,aPos.xy); gl_Position=vec4(vUV*uDraw[0].zw,0.0,1.0); vColor=vec4(1.0); vDepth=0.0; vFog=vec2(0.0); }\n";
        static const char fragment[] =
            "uniform vec4 uDraw[34]; uniform sampler2D uAux0;\n"
            "float pattern(vec2 local, float row){\n"
            "    vec2 uv=vec2(clamp(local.x+8.0,0.5,15.5),clamp(2.5-local.y,0.5,4.5));\n"
            "    float base=floor(row);\n"
            "    float a=texture(uAux0,(uv+vec2(0.0,base))/vec2(16.0,20.0)).r;\n"
            "    float b=texture(uAux0,(uv+vec2(0.0,mod(base+1.0,16.0)))/vec2(16.0,20.0)).r;\n"
            "    return mix(a,b,fract(row))*15.0+0.5;\n"
            "}\n"
            "void main(){\n"
            "    vec2 offset=vec2(0.0); float total=0.0, strength=0.0, depth=1.0;\n"
            "    for(int i=2;i<int(uDraw[0].y)+2;++i){\n"
            "        vec4 point=uDraw[i]; vec2 local=vUV-point.xy;\n"
            "        vec2 radius=local/vec2(8.0,2.5);\n"
            "        float r2=dot(radius,radius); if(r2>=1.0) continue;\n"
            "        float w=1.0-smoothstep(0.0,1.0,r2);\n"
            "        vec2 shift=vec2(pattern(local,point.w)-(local.x+8.0),-local.y);\n"
            "        offset+=shift*w; total+=w; strength=max(strength,w); depth=min(depth,point.z);\n"
            "    }\n"
            "    if(total<=0.0) discard;\n"
            "    gl_FragDepth=depth;\n"
            "    vec2 size=vec2(textureSize(uTex,0));\n"
            "    vec2 shift=offset*(strength*uDraw[0].x/total);\n"
            "    vec2 uv=clamp((gl_FragCoord.xy+shift)/size,0.5/size,1.0-0.5/size);\n"
            "    outColor=vec4(texture(uTex,uv).rgb,1.0);\n"
            "}\n";
        renderer->heat_shader = vid_shader_create(vertex, fragment);
    }
    if (!renderer->heat_image)
        renderer->heat_image = vid_target_create();
    if (!renderer->heat_pattern)
        renderer->heat_pattern = vid_tex_create_fmt(16, 20, VID_R8);
    if (!renderer->heat_geometry)
    {
        renderer->heat_geometry = vid_mesh_create_2d(6);
        if (renderer->heat_geometry)
        {
            static const float corners[6][2] = {{0,0},{1,0},{0,1},{0,1},{1,0},{1,1}};
            VID_VERTEX2D *vertices = vid_mesh_data_2d(renderer->heat_geometry);
            memset(vertices, 0, 6 * sizeof(*vertices));
            for (uint32 i = 0; i < 6; ++i)
                memcpy(vertices[i].pos, corners[i], sizeof(corners[i]));
            vid_mesh_commit(renderer->heat_geometry);
            vid_mesh_static(renderer->heat_geometry);
        }
    }
    if (!renderer->heat_shader || !renderer->heat_image || !renderer->heat_pattern || !renderer->heat_geometry)
        return 0;
    // decode the original 4-bit remap texture, not the dynamically copied framebuffer palette
    uint8 pattern[20][16];
    for (uint32 y = 0; y < 20; ++y)
    {
        for (uint32 x = 0; x < 16; ++x)
            pattern[y][x] = (uint8)(((VRAM[(256 + y) * GPU_VRAM_WIDTH + 448 + x / 4] >> ((x & 3u) * 4)) & 15u) * 17u);
    }
    uint8 *pixels = vid_tex_data(renderer->heat_pattern);
    if (!renderer->heat_material || memcmp(pixels, pattern, sizeof(pattern)))
    {
        memcpy(pixels, pattern, sizeof(pattern));
        vid_tex_commit(renderer->heat_pattern);
    }
    if (!renderer->heat_material)
    {
        renderer->heat_material = vid_mat_create();
        if (!renderer->heat_material)
            return 0;
        VID_MATERIAL_DATA *material = vid_mat_data(renderer->heat_material);
        material->shader = renderer->heat_shader;
        material->texture = vid_target_texture(renderer->heat_image);
        material->aux[0] = renderer->heat_pattern;
        material->filter = VID_FILTER_LINEAR;
        material->aux_filter[0] = VID_FILTER_LINEAR;
        material->blend = VID_BLEND_NONE;
        material->depth_test = 1;
        material->depth_compare = VID_DEPTH_LEQUAL;
        vid_mat_commit(renderer->heat_material);
    }
    if (renderer->heat_width != viewport.w || renderer->heat_height != viewport.h)
    {
        if (!vid_prepare_target(renderer->heat_image, viewport.w, viewport.h))
            return 0;
        renderer->heat_width = viewport.w;
        renderer->heat_height = viewport.h;
    }
    return 1;
}

sint32 hd_mission_draw_heat(VID_RECT viewport, float phase)
{
    if (!hd_mission.heat_count)
        return 0;
    HD_RENDERER *renderer = hd_mission.renderer;
    if (!renderer || !renderer->heat_geometry || !renderer->heat_material || viewport.w <= 0 || viewport.h <= 0)
        return -1;
    const float x_scale = 2.0f * viewport.h / (240.0f * viewport.w), y_scale = 2.0f / 240.0f;
    const float focal = hd_mission.projection.distance;
    const float shift_x = (hd_mission.shake[0][0] + phase * (hd_mission.shake[1][0] - hd_mission.shake[0][0])) * x_scale;
    const float shift_y = -(hd_mission.shake[0][1] + phase * (hd_mission.shake[1][1] - hd_mission.shake[0][1])) * y_scale;
    const float depth_scale = (hd_mission_far + hd_mission_near) / (hd_mission_far - hd_mission_near);
    const float depth_bias = -2.0f * hd_mission_far * hd_mission_near / (hd_mission_far - hd_mission_near);
    uint32 strips = 0;
    for (uint32 slot = 0; slot < MISSION_ACTOR_COUNT; ++slot)
    {
        const HD_AIRCRAFT *aircraft = &hd_mission.aircraft[slot];
        if (!aircraft->seen)
            continue;
        HD_POSE pose = hd_mission_aircraft_pose(aircraft, phase);
        const float scale = (float)(1u << aircraft->mesh_level) / (float)(1u << aircraft->level);
        pose.translation.vx *= scale;
        pose.translation.vy *= scale;
        pose.translation.vz *= scale;
        pose.scale /= scale;
        MATRIXF rotation;
        QuatMatrixf(&pose.rotation, &rotation);
        float data[HD_HEAT_POINTS + 2][4] = {{viewport.h / 240.0f, 0.0f, x_scale, y_scale}};
        uint32 points = 0;
        float min_x = 1.0f / x_scale, max_x = -min_x;
        float min_y = 1.0f / y_scale, max_y = -min_y;
        for (uint32 emitter = 0; emitter < HD_ENGINE_EMITTERS; ++emitter)
        {
            for (uint32 index = 0; index < HD_HEAT_SEGMENTS; ++index)
            {
                const HD_HEAT_SEGMENT *segment = &hd_mission.heat[slot][emitter][index];
                if (!segment->seen)
                    continue;
                const VECTORF *a = &segment->position[0], *b = &segment->position[1];
                VECTORF point = {a->vx + phase * (b->vx - a->vx), a->vy + phase * (b->vy - a->vy), a->vz + phase * (b->vz - a->vz)};
                ApplyMatrixf(&rotation, &point, &point);
                point.vx = (point.vx + pose.translation.vx) * pose.scale;
                point.vy = (point.vy + pose.translation.vy) * pose.scale;
                point.vz = (point.vz + pose.translation.vz) * pose.scale;
                if (point.vz <= hd_mission_near || point.vz >= hd_mission_far)
                    continue;
                const float x = point.vx * focal / point.vz + shift_x / x_scale;
                const float y = -point.vy * focal / point.vz + shift_y / y_scale;
                if (fabsf(x) > 1.0f / x_scale + 8.0f || fabsf(y) > 1.0f / y_scale + 2.5f)
                    continue;
                const float before = segment->pattern_row[0], after = segment->pattern_row[1];
                const float difference = after - before;
                const float delta = difference - 16.0f * floorf((difference + 8.0f) / 16.0f);
                const float row = before + phase * delta;
                float *entry = data[2 + points++];
                entry[0] = x;
                entry[1] = y;
                entry[2] = (depth_scale + depth_bias / point.vz) * 0.5f + 0.5f;
                entry[3] = row - 16.0f * floorf(row / 16.0f);
                min_x = fminf(min_x, x - 8.0f);
                max_x = fmaxf(max_x, x + 8.0f);
                min_y = fminf(min_y, y - 2.5f);
                max_y = fmaxf(max_y, y + 2.5f);
            }
        }
        if (!points)
            continue;
        if (!strips)
        {
            if (!vid_capture_target_color(renderer->heat_image))
                return -1;
            vid_viewport(viewport);
            vid_pass(renderer->heat_material);
        }
        // one quad covers the combined refraction field of both engines
        data[0][1] = (float)points;
        data[1][0] = min_x;
        data[1][1] = min_y;
        data[1][2] = max_x;
        data[1][3] = max_y;
        vid_uniforms(&data[0][0], points + 2);
        if (!vid_submit(renderer->heat_geometry, NULL, 0, 6))
            return -1;
        strips += points;
    }
    return (sint32)strips;
}

static sint32 hd_feedback_prepare(void)
{
    if (hd_feedback.resolve)
        return 1;
    static const char vertex[] = "layout(location=0) in vec4 aPos;\n"
                                 "void main() { gl_Position = vec4(aPos.xy, 0.0, 1.0); }\n";
    static const char fragment[] = "layout(location=1) out vec4 outMask;\n"
                                   "void main() { outMask = vec4(1.0); }\n";
    hd_feedback.resolve_shader = vid_shader_create(vertex, fragment);
    hd_feedback.quad = vid_mesh_create_2d(6);
    if (!hd_feedback.resolve_shader || !hd_feedback.quad)
        goto fail;
    static const float xy[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1}};
    VID_VERTEX2D *vertices = vid_mesh_data_2d(hd_feedback.quad);
    memset(vertices, 0, 6 * sizeof(*vertices));
    for (uint32 i = 0; i < 6; ++i)
        memcpy(vertices[i].pos, xy[i], sizeof(xy[i]));
    vid_mesh_commit(hd_feedback.quad);
    vid_mesh_static(hd_feedback.quad);

    for (uint32 i = 0; i < HD_FEEDBACK_SLOTS; ++i)
    {
        VID_TARGET *target = vid_target_create_masked_surface();
        if (!target)
            goto fail;
        hd_feedback.image[i] = target;
        for (uint32 blend = 0; blend < HD_FEEDBACK_BLEND_MODES; ++blend)
        {
            VID_MATERIAL *handle = vid_mat_create();
            if (!handle)
                goto fail;
            hd_feedback.material[i][blend] = handle;
            VID_MATERIAL_DATA *material = vid_mat_data(handle);
            material->shader = hd_mission.renderer->ui_shader;
            material->texture = hd_mission.renderer->vram;
            material->aux[0] = vid_target_texture(target);
            material->aux[1] = vid_target_surface_texture(target);
            material->mask = VID_MASK_WRITE_SET;
            material->blend = vid_mat_read(hd_mission.renderer->material[blend])->blend;
            vid_mat_commit(handle);
        }
    }
    hd_feedback.resolve = vid_mat_create();
    if (!hd_feedback.resolve)
        goto fail;
    VID_MATERIAL_DATA *resolve = vid_mat_data(hd_feedback.resolve);
    resolve->shader = hd_feedback.resolve_shader;
    resolve->mask = VID_MASK_TEST_SET;
    resolve->surface_write = VID_SURFACE_ONLY;
    vid_mat_commit(hd_feedback.resolve);
    return 1;

fail:
    hd_feedback_release();
    return 0;
}

static sint32 hd_mission_clear_color(float clear[3])
{
    if (!hd_mission.terrain_fog.available || !hd_mission.depth_palette.requested ||
        hd_mission.terrain_fog.near_plane < 0.0f || hd_mission.terrain_fog.far_plane <= hd_mission.terrain_fog.near_plane)
        return 0;
    const uint32 color = hd_mission.terrain_fog.color;
    for (uint32 channel = 0; channel < 3; ++channel)
        clear[channel] = ((color >> (8u * channel)) & 255u) / 255.0f;
    return 1;
}

static sint32 hd_mission_begin_draw(VID_RECT viewport, float phase)
{
    const uint8 *background = hd_ui_frame->clear;
    float clear[3] = {background[0] / 255.0f, background[1] / 255.0f, background[2] / 255.0f};
    hd_mission_clear_color(clear);
    if (viewport.w > 0 && viewport.h > 0)
        hd_mission_prepare_aircraft_shadow(phase, 0);
    return viewport.w > 0 && viewport.h > 0 && hd_mission_prepare_heat(viewport) && vid_begin(clear[0], clear[1], clear[2]);
}

static void hd_feedback_capture(void)
{
    if (!hd_mission.view_valid || !hd_ui_frame->hud || !hd_ui_frame->valid || !(hd_ui_frame->feedback || hd_mission.screen_feedback_active))
    {
        hd_feedback.latest = hd_feedback.source = HD_FEEDBACK_SLOTS;
        return;
    }
    hd_feedback.source = hd_feedback.latest;
    if (!hd_feedback_prepare())
        return;
    uint32 destination = hd_feedback.source == 0 ? 1 : 0;
    sint32 width, height;
    vid_resize(&width, &height);
    const VID_RECT viewport = {0, 0, width, height};
    if (!hd_mission_begin_draw(viewport, 1.0f))
        return;
    if (!vid_target_select_offscreen_size(hd_feedback.image[destination], viewport.w, viewport.h) || !hd_mission_draw(viewport, 1.0f))
    {
        vid_cancel();
        return;
    }
    vid_viewport(viewport);
    vid_pass(hd_feedback.resolve);
    if (!vid_submit(hd_feedback.quad, NULL, 0, 6))
    {
        vid_cancel();
        return;
    }
    if (vid_end())
        hd_feedback.latest = destination;
}

sint32 hd_mission_present(float phase)
{
    if (!hd_mission.view_valid)
        return 0;
    sint32 width, height;
    vid_resize(&width, &height);
    const VID_RECT viewport = {0, 0, width, height};
    if (!hd_mission_begin_draw(viewport, phase))
        return 0;
    if (!vid_target_select(hd_mission.target) || !hd_mission_draw(viewport, phase))
    {
        vid_cancel();
        return 0;
    }
    return vid_end();
}

void hd_ui_finish_step(sint32 mission, sint32 transition)
{
    HD_UI_FRAME *frame = hd_ui_frame;
    sint32 page = hd_ui_page_index(&frame->source);
    if (!frame->valid || page < 0)
    {
        for (uint32 i = 0; i < HD_UI_PAGE_COUNT; ++i)
            hd_ui_pages[i].valid = 0;
        hd_ui_tall_owns = 0;
        hd_ui_black_bands = 0;
        hd_ui_strip_valid = 0;
        return;
    }
    if (mission && !transition)
    {
        hd_ui_publish_bands((uint32)page);
        hd_ui_pages[page].valid = 0;
        hd_ui_tall_owns &= page == HD_UI_TALL_PAGE ? 0u : ~(1u << page);
        return;
    }
    if (!hd_ui_page_scratch)
        hd_ui_page_scratch = vid_target_create_masked();
    sint32 width, height;
    vid_resize(&width, &height);
    VID_RECT viewport = vid_best_fit(width, height);
    viewport.x = viewport.y = 0;
    const uint32 copy = frame->copy_destination;
    if (copy)
    {
        if (!hd_ui_copy_scratch)
            hd_ui_copy_scratch = vid_target_create_masked();
        if (!hd_ui_copy_scratch || !vid_prepare_target(hd_ui_copy_scratch, viewport.w, viewport.h))
            goto failed;
    }
    const sint32 retain = !mission && !frame->clears && hd_ui_history_ready(page);
    const sint32 retain_tunnel = retain && frame->tunnel_submitted && !copy;
    const sint32 single_target = hd_ui_pages[page].valid && !(hd_ui_black_bands & hd_ui_page_bands[page]) &&
        (page == HD_UI_TALL_PAGE ? hd_ui_tall_owns == 3 && !hd_ui_strip_valid : !(hd_ui_tall_owns & (1u << page)));
    if (retain_tunnel && !single_target)
    {
        if (!frame->tunnel_background)
            frame->tunnel_background = vid_target_create_masked();
        if (!frame->tunnel_background || !vid_begin(0.0f, 0.0f, 0.0f))
            goto failed;
        if (!vid_target_select_offscreen_size(frame->tunnel_background, viewport.w, viewport.h) || !hd_ui_queue_history(page, viewport, 1))
            goto cancel;
        if (!vid_end())
            goto failed;
        frame->tunnel_has_background = 1;
    }
    float clear[3] = {frame->clear[0] / 255.0f, frame->clear[1] / 255.0f, frame->clear[2] / 255.0f};
    if (mission)
    {
        hd_mission_clear_color(clear);
        hd_mission_prepare_aircraft_shadow(1.0f, 0);
        if (!hd_mission_prepare_heat(viewport))
            goto failed;
    }
    if (!hd_ui_page_scratch || viewport.w <= 0 || viewport.h <= 0 || !vid_begin(clear[0], clear[1], clear[2]))
        goto failed;
    if (!vid_target_select_offscreen_size(hd_ui_page_scratch, viewport.w, viewport.h))
        goto cancel;
    vid_viewport(viewport);
    hd_ui_copy_target = copy ? hd_ui_copy_scratch : NULL;
    sint32 recorded = (!retain || (frame->tunnel_has_background ? vid_blit_target(frame->tunnel_background, 1) : hd_ui_queue_history(page, viewport, 1))) && (mission ? hd_mission_draw(viewport, 1.0f) : hd_ui_draw_frame(viewport, 1, 1.0f) >= 0);
    hd_ui_copy_target = NULL;
    if (!recorded)
        goto cancel;
    if (!vid_end())
        goto failed;
    hd_ui_publish_bands((uint32)page);
    VID_TARGET *prior = hd_ui_pages[page].image;
    if (retain_tunnel && single_target)
    {
        /* transfer the prior page directly to the interpolated presentation */
        VID_TARGET *unused = frame->tunnel_background;
        frame->tunnel_background = prior;
        frame->tunnel_has_background = 1;
        prior = unused;
    }
    hd_ui_pages[page].image = hd_ui_page_scratch;
    hd_ui_pages[page].valid = 1;
    hd_ui_pages[page].w = viewport.w;
    hd_ui_pages[page].h = viewport.h;
    if (page == HD_UI_TALL_PAGE)
        hd_ui_tall_owns = 3;
    else
        hd_ui_tall_owns &= ~(1u << page);
    hd_ui_page_scratch = prior;
    if (copy)
    {
        hd_ui_publish_bands(copy - 1);
        prior = hd_ui_pages[copy - 1].image;
        hd_ui_pages[copy - 1].image = hd_ui_copy_scratch;
        hd_ui_pages[copy - 1].valid = 1;
        hd_ui_pages[copy - 1].w = viewport.w;
        hd_ui_pages[copy - 1].h = viewport.h;
        hd_ui_tall_owns &= ~(1u << (copy - 1));
        hd_ui_copy_scratch = prior;
    }
    return;

cancel:
    vid_cancel();
failed:
    hd_ui_pages[page].valid = 0;
    hd_ui_tall_owns &= page == HD_UI_TALL_PAGE ? 0u : ~(1u << page);
    if (copy)
    {
        hd_ui_pages[copy - 1].valid = 0;
        hd_ui_tall_owns &= ~(1u << (copy - 1));
    }
}
