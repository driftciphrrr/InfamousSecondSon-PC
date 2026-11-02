// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's debris vertex shader 0x3ab1ca58 (glass, wood and rubble pieces
// thrown about in fights, drawn into the G-buffer), translated from its SPIR-V and changed in the
// same place as particle_light_walk.vert: the walk through the light-probe tetrahedra. It walks
// from the draw's start tetrahedron for every vertex, up to the step count the draw gives; in the
// prologue's Hank fight its draws took 3.2 ms of the GPU frame. Here the walk starts where the
// last walk in the same 64-unit cell of space ended (the scratch table particle_light_walk.vert
// uses, entries tagged with the draw's start tetrahedron) and takes at most 8 steps a frame.
#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : require
#extension GL_EXT_shader_8bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
#extension GL_EXT_shader_16bit_storage : require
#if defined(GL_ARB_gpu_shader_int64)
#extension GL_ARB_gpu_shader_int64 : require
#else
#error No extension available for 64-bit integers.
#endif
#extension GL_EXT_buffer_reference : require
layout(buffer_reference, std430, buffer_reference_align = 8) buffer WarmCache { uvec2 e[]; };
const uint64_t kWarmAddr = 0x5CA7C4EDC0DE0001ul;

struct full_result_i32x2
{
    int _m0;
    int _m1;
};

struct full_result_u32x2
{
    uint _m0;
    uint _m1;
};

struct frexp_result_f32
{
    float _m0;
    int _m1;
};

uint _127;
uint _128;
uint _129;
uint _130;

layout(set = 0, binding = 5, std430) readonly buffer ssbo_2
{
    uint data[];
} ssbo_2_1;

layout(set = 0, binding = 6, std430) readonly buffer ssbo_3
{
    uint data[];
} ssbo_3_1;

layout(set = 0, binding = 7, std430) readonly buffer ssbo_4
{
    uint data[];
} ssbo_4_1;

layout(set = 0, binding = 8, std430) readonly buffer ssbo_5
{
    uint data[];
} ssbo_5_1;

layout(set = 0, binding = 9, std430) readonly buffer ssbo_6
{
    uint data[];
} ssbo_6_1;

layout(set = 0, binding = 9, std430) readonly buffer ssbo_6_2
{
    float data[];
} ssbo_6_3;

layout(set = 0, binding = 9, std430) readonly buffer ssbo_6_4
{
    uint16_t data[];
} ssbo_6_5;

layout(set = 0, binding = 9, std430) readonly buffer ssbo_6_6
{
    uint8_t data[];
} ssbo_6_7;

layout(set = 0, binding = 10, std430) readonly buffer ssbo_7
{
    uint data[];
} ssbo_7_1;

layout(set = 0, binding = 11, std430) readonly buffer ssbo_8
{
    uint data[];
} ssbo_8_1;

layout(set = 0, binding = 12, std430) readonly buffer ssbo_9
{
    uint data[];
} ssbo_9_1;

layout(set = 0, binding = 12, std430) readonly buffer ssbo_9_2
{
    float data[];
} ssbo_9_3;

layout(set = 0, binding = 12, std430) readonly buffer ssbo_9_4
{
    uint16_t data[];
} ssbo_9_5;

layout(set = 0, binding = 12, std430) readonly buffer ssbo_9_6
{
    uint8_t data[];
} ssbo_9_7;

layout(set = 0, binding = 13, std430) readonly buffer ssbo_10
{
    uint data[];
} ssbo_10_1;

layout(set = 0, binding = 13, std430) readonly buffer ssbo_10_2
{
    float data[];
} ssbo_10_3;

layout(set = 0, binding = 13, std430) readonly buffer ssbo_10_4
{
    uint16_t data[];
} ssbo_10_5;

layout(set = 0, binding = 13, std430) readonly buffer ssbo_10_6
{
    uint8_t data[];
} ssbo_10_7;

layout(set = 0, binding = 14, std430) readonly buffer ssbo_11
{
    uint data[];
} ssbo_11_1;

layout(set = 0, binding = 15, std430) readonly buffer clip_planes
{
    float data[];
} clip_planes_1;

layout(set = 0, binding = 16, std430) readonly buffer srt_flatbuf
{
    uint data[];
} srt_flatbuf_1;

layout(push_constant, std430) uniform AuxData
{
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    float jitter_x;
    float jitter_y;
} push_data;

layout(location = 0) in vec4 vs_in_attr0;
layout(location = 1) in vec4 vs_in_attr1;
layout(location = 2) in vec4 vs_in_attr2;
layout(location = 0) out vec4 out_attr0;
layout(location = 1) out vec4 out_attr1;
layout(location = 2) out vec4 out_attr2;
layout(location = 3) out vec4 out_attr3;
layout(location = 4) out vec4 out_attr4;
layout(location = 5) out vec4 out_attr5;
layout(location = 6) out vec4 out_attr6;

void main()
{
    uint buf2_dword_off = bitfieldExtract(push_data.buf_offsets0.x, int(16u), int(8u)) >> 2u;
    uint buf3_dword_off = bitfieldExtract(push_data.buf_offsets0.x, int(24u), int(8u)) >> 2u;
    uint buf4_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(0u), int(8u)) >> 2u;
    uint buf5_off = bitfieldExtract(push_data.buf_offsets0.y, int(8u), int(8u));
    uint buf5_dword_off = buf5_off >> 2u;
    uint buf6_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(16u), int(8u)) >> 2u;
    uint buf7_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(24u), int(8u)) >> 2u;
    uint buf8_off = bitfieldExtract(push_data.buf_offsets0.z, int(0u), int(8u));
    uint buf8_dword_off = buf8_off >> 2u;
    uint buf9_off = bitfieldExtract(push_data.buf_offsets0.z, int(8u), int(8u));
    uint buf9_dword_off = buf9_off >> 2u;
    uint buf10_dword_off = bitfieldExtract(push_data.buf_offsets0.z, int(16u), int(8u)) >> 2u;
    vec4 _193 = vec4(vs_in_attr0.x, vs_in_attr0.y, vs_in_attr0.z, vs_in_attr0.w);
    vec4 _196 = vec4(_193.x, _193.y, _193.z, vec4(0.0, 1.0, 0.0, 0.0).y);
    float _197 = _196.x;
    float _198 = _196.y;
    float _199 = _196.z;
    vec4 _208 = vec4(vs_in_attr1.x, vs_in_attr1.y, vs_in_attr1.z, vs_in_attr1.w);
    vec4 _209 = vec4(_208.x, _208.y, _208.z, vec4(0.0, 1.0, 0.0, 0.0).y);
    float _210 = _209.x;
    float _211 = _209.y;
    float _212 = _209.z;
    vec4 _221 = vec4(vs_in_attr2.x, vs_in_attr2.y, vs_in_attr2.z, vs_in_attr2.w);
    vec4 _222 = vec4(_221.x, _221.y, _221.z, vec4(0.0, 1.0, 0.0, 0.0).y);
    uint _230 = 78u + buf2_dword_off;
    uint _233 = ssbo_2_1.data[0u + (bitfieldExtract(push_data.buf_offsets0.x, int(8u), int(8u)) >> 2u)] + uint(gl_InstanceIndex);
    uint _236 = ((_233 * 24u) + 8u) + buf3_dword_off;
    uvec3 _245 = uvec3(ssbo_4_1.data[_236], ssbo_4_1.data[_236 + 1u], ssbo_4_1.data[_236 + 2u]);
    uint _246 = _245.x;
    uint _247 = _245.y;
    uint _248 = _245.z;
    uint _251 = ((_233 * 24u) + 4u) + buf3_dword_off;
    uvec3 _260 = uvec3(ssbo_4_1.data[_251], ssbo_4_1.data[_251 + 1u], ssbo_4_1.data[_251 + 2u]);
    uint _261 = _260.x;
    uint _262 = _260.y;
    uint _263 = _260.z;
    uint _265 = (_233 * 24u) + buf3_dword_off;
    uvec3 _274 = uvec3(ssbo_4_1.data[_265], ssbo_4_1.data[_265 + 1u], ssbo_4_1.data[_265 + 2u]);
    float _280 = uintBitsToFloat(_246);
    precise float _281 = _280 * _280;
    float _282 = uintBitsToFloat(_247);
    precise float _283 = _282 * _282;
    precise float _284 = _283 + _281;
    float _285 = uintBitsToFloat(_248);
    precise float _286 = _285 * _285;
    precise float _287 = _286 + _284;
    float _291 = min(3.4028234663852885981170418348452e+38, inversesqrt(_287));
    precise float _292 = _285 * _291;
    precise float _293 = _282 * _291;
    precise float _294 = _280 * _291;
    float _295 = uintBitsToFloat(_262);
    precise float _296 = _295 * _292;
    float _297 = uintBitsToFloat(_263);
    precise float _298 = _297 * _294;
    float _299 = uintBitsToFloat(_261);
    precise float _300 = _299 * _293;
    precise float _302 = _293 * (-_297);
    precise float _303 = _302 + _296;
    precise float _305 = _292 * (-_299);
    precise float _306 = _305 + _298;
    precise float _308 = _294 * (-_295);
    precise float _309 = _308 + _300;
    precise float _311 = _199 * _303;
    precise float _312 = _311 + uintBitsToFloat(_274.x);
    precise float _314 = _199 * _306;
    precise float _315 = _314 + uintBitsToFloat(_274.y);
    precise float _317 = _199 * _309;
    precise float _318 = _317 + uintBitsToFloat(_274.z);
    precise float _319 = _280 * _198;
    precise float _320 = _319 + _312;
    precise float _321 = _282 * _198;
    precise float _322 = _321 + _315;
    precise float _323 = _285 * _198;
    precise float _324 = _323 + _318;
    precise float _325 = _197 * _299;
    precise float _326 = _325 + _320;
    precise float _327 = _295 * _197;
    precise float _328 = _327 + _322;
    precise float _329 = _297 * _197;
    precise float _330 = _329 + _324;
    uint _1396;
    uint _1397;
    uint _1398;
    uint _1399;
    uint _1400;
    uint _1401;
    uint _1402;
    uint _1403;
    uint _1404;
    uint _1405;
    uint _1406;
    uint _1407;
    uint _1408;
    if (!(ssbo_3_1.data[_230] >= 65535u))
    {
        precise float _384 = uintBitsToFloat(ssbo_3_1.data[68u + buf2_dword_off]) * _330;
        precise float _385 = _384 + uintBitsToFloat(ssbo_3_1.data[72u + buf2_dword_off]);
        precise float _387 = uintBitsToFloat(ssbo_3_1.data[69u + buf2_dword_off]) * _330;
        precise float _388 = _387 + uintBitsToFloat(ssbo_3_1.data[73u + buf2_dword_off]);
        precise float _390 = uintBitsToFloat(ssbo_3_1.data[70u + buf2_dword_off]) * _330;
        precise float _391 = _390 + uintBitsToFloat(ssbo_3_1.data[74u + buf2_dword_off]);
        precise float _393 = uintBitsToFloat(ssbo_3_1.data[64u + buf2_dword_off]) * _328;
        precise float _394 = _393 + _385;
        precise float _396 = uintBitsToFloat(ssbo_3_1.data[65u + buf2_dword_off]) * _328;
        precise float _397 = _396 + _388;
        precise float _399 = uintBitsToFloat(ssbo_3_1.data[66u + buf2_dword_off]) * _328;
        precise float _400 = _399 + _391;
        precise float _402 = uintBitsToFloat(ssbo_3_1.data[60u + buf2_dword_off]) * _326;
        precise float _403 = _402 + _394;
        precise float _405 = uintBitsToFloat(ssbo_3_1.data[61u + buf2_dword_off]) * _326;
        precise float _406 = _405 + _397;
        precise float _408 = uintBitsToFloat(ssbo_3_1.data[62u + buf2_dword_off]) * _326;
        precise float _409 = _408 + _400;
        float _509;
        float _511;
        float _513;
        float _515;
        bool _789;
        uint _846;
        uint _774;
        uint _775;
        uint _776;
        uint _777;
        uint _778;
        uint _845;
        float _847;
        uint _848;
        float _849;
        float _850;
        uint _851;
        float _852;
        uint _853;
        uint _854;
        uint _855;
        uint _410 = 0u;
        bool _411 = true;
        uint _412 = ssbo_3_1.data[_230];
        float _413 = _197;
        uint _414;
        float _415 = _294;
        float _416 = _199;
        uint _417;
        float _418 = _198;
        uint _419;
        uint _420;
        uint _421 = 0u;
        ivec3 wsCell = ivec3(floor(vec3(_403, _406, _409) * 0.015625));
        uint wsHash = (uint(wsCell.x) * 73856093u) ^ (uint(wsCell.y) * 19349663u) ^ (uint(wsCell.z) * 83492791u);
        uint wsStart = ssbo_3_1.data[_230];
        uint wsTag = ((uint(wsCell.x) * 2654435761u + uint(wsCell.y)) * 2246822519u + uint(wsCell.z)) * 3266489917u + wsStart * 668265263u + 0x9e3779b9u;
        wsTag = max(wsTag, 1u);
        uint wsKey = (wsHash ^ (wsStart * 2654435769u) ^ 0x5bd1e995u) & 1048575u;
        WarmCache wsCache = WarmCache(kWarmAddr);
        uint wsTets = uint(ssbo_5_1.data.length()) > buf4_dword_off ? (uint(ssbo_5_1.data.length()) - buf4_dword_off) / 16u : 0u;
        { uvec2 wsC = wsCache.e[wsKey]; if (wsC.x == wsTag && wsC.y < wsTets) { _412 = wsC.y; } }
        for (;;)
        {
            bool _426 = _411 && (((_410 < min(srt_flatbuf_1.data[10u], 8u)) ? _411 : false) || (!_411));
            if (!_426)
            {
                _847 = _413;
                _848 = _414;
                _849 = _415;
                _850 = _416;
                _851 = _417;
                _852 = _418;
                _853 = _419;
                _854 = _420;
                _855 = _421;
                break;
            }
            else
            {
                uint _429 = (_412 * 16u) + buf4_dword_off;
                uvec4 _441 = uvec4(ssbo_5_1.data[_429], ssbo_5_1.data[_429 + 1u], ssbo_5_1.data[_429 + 2u], ssbo_5_1.data[_429 + 3u]);
                uint _442 = _441.x;
                uint _443 = _441.y;
                uint _444 = _441.z;
                uint _445 = _441.w;
                uint _448 = ((_412 * 16u) + 4u) + buf4_dword_off;
                uvec4 _460 = uvec4(ssbo_5_1.data[_448], ssbo_5_1.data[_448 + 1u], ssbo_5_1.data[_448 + 2u], ssbo_5_1.data[_448 + 3u]);
                uint _461 = _460.x;
                uint _462 = _460.y;
                uint _463 = _460.z;
                uint _464 = _460.w;
                uint _467 = ((_412 * 16u) + 8u) + buf4_dword_off;
                uvec4 _479 = uvec4(ssbo_5_1.data[_467], ssbo_5_1.data[_467 + 1u], ssbo_5_1.data[_467 + 2u], ssbo_5_1.data[_467 + 3u]);
                uint _480 = _479.x;
                uint _481 = _479.y;
                uint _482 = _479.z;
                uint _485 = (_412 * 16u) + buf5_dword_off;
                uvec2 _491 = uvec2(ssbo_6_1.data[_485], ssbo_6_1.data[_485 + 1u]);
                uint _492 = _491.y;
                uint _497 = _491.x;
                vec4 _507 = vec4(vec4(uintBitsToFloat(uvec2(bitfieldExtract(_497, int(0u), int(16u)), bitfieldExtract(_497, int(16u), int(16u)))), uintBitsToFloat(uvec2(bitfieldExtract(_492, int(0u), int(16u)), bitfieldExtract(_492, int(16u), int(16u))))));
                vec4 _508 = vec4(_507.x, _507.y, _507.z, _507.w);
                _509 = _508.x;
                uint _510 = floatBitsToUint(_509);
                _511 = _508.y;
                uint _512 = floatBitsToUint(_511);
                _513 = _508.z;
                uint _514 = floatBitsToUint(_513);
                _515 = _508.w;
                bool _518 = _426 && (65535u != floatBitsToUint(_515));
                uint _559;
                uint _560;
                uint _561;
                uint _562;
                uint _563;
                if (_518)
                {
                    precise float _521 = _403 * uintBitsToFloat(_442);
                    precise float _522 = _521 + uintBitsToFloat(_445);
                    precise float _525 = _403 * uintBitsToFloat(_461);
                    precise float _526 = _525 + uintBitsToFloat(_464);
                    precise float _528 = uintBitsToFloat(_462) * _406;
                    precise float _529 = _528 + _526;
                    precise float _532 = uintBitsToFloat(_480) * _403;
                    precise float _533 = _532 + uintBitsToFloat(_479.w);
                    precise float _535 = _406 * uintBitsToFloat(_443);
                    precise float _536 = _535 + _522;
                    precise float _539 = uintBitsToFloat(_444) * _409;
                    precise float _540 = _539 + _536;
                    precise float _543 = _409 * uintBitsToFloat(_463);
                    precise float _544 = _543 + _529;
                    precise float _547 = _406 * uintBitsToFloat(_481);
                    precise float _548 = _547 + _533;
                    precise float _551 = (-_540) + (-_544);
                    precise float _553 = uintBitsToFloat(_482) * _409;
                    precise float _554 = _553 + _548;
                    precise float _556 = _551 - _554;
                    precise float _557 = 1.0 + _556;
                    _559 = floatBitsToUint(_536);
                    _560 = floatBitsToUint(_540);
                    _561 = floatBitsToUint(_544);
                    _562 = floatBitsToUint(_557);
                    _563 = floatBitsToUint(_554);
                }
                else
                {
                    _559 = _445;
                    _560 = _464;
                    _561 = _414;
                    _562 = _420;
                    _563 = _417;
                }
                bool _565 = _426 && (!_518);
                if (_565)
                {
                    precise float _567 = uintBitsToFloat(_442) * _403;
                    precise float _569 = _406 * uintBitsToFloat(_443);
                    precise float _570 = _569 + _567;
                    precise float _572 = _409 * uintBitsToFloat(_444);
                    precise float _573 = _572 + _570;
                    float _574 = uintBitsToFloat(_559);
                    precise float _575 = _573 - _574;
                    uint _770;
                    uint _771;
                    uint _772;
                    uint _773;
                    if (_565 && (_573 >= _574))
                    {
                        precise float _581 = _575 * uintBitsToFloat(_480);
                        precise float _582 = _581 + uintBitsToFloat(_481);
                        precise float _584 = _582 * _575;
                        precise float _585 = _584 + uintBitsToFloat(_482);
                        precise float _587 = uintBitsToFloat(_461) * _575;
                        precise float _589 = uintBitsToFloat(_463) * _575;
                        precise float _591 = uintBitsToFloat(_462) * _575;
                        float _592 = 1.0 / _585;
                        uint _594 = (_510 * 3u) + buf6_dword_off;
                        uvec3 _603 = uvec3(ssbo_7_1.data[_594], ssbo_7_1.data[_594 + 1u], ssbo_7_1.data[_594 + 2u]);
                        uint _608 = (_514 * 3u) + buf6_dword_off;
                        uvec3 _617 = uvec3(ssbo_7_1.data[_608], ssbo_7_1.data[_608 + 1u], ssbo_7_1.data[_608 + 2u]);
                        uint _622 = (_512 * 3u) + buf6_dword_off;
                        uvec3 _631 = uvec3(ssbo_7_1.data[_622], ssbo_7_1.data[_622 + 1u], ssbo_7_1.data[_622 + 2u]);
                        uint _636 = (_510 * 3u) + buf7_dword_off;
                        uvec3 _645 = uvec3(ssbo_8_1.data[_636], ssbo_8_1.data[_636 + 1u], ssbo_8_1.data[_636 + 2u]);
                        uint _650 = (_514 * 3u) + buf7_dword_off;
                        uvec3 _659 = uvec3(ssbo_8_1.data[_650], ssbo_8_1.data[_650 + 1u], ssbo_8_1.data[_650 + 2u]);
                        uint _664 = (_512 * 3u) + buf7_dword_off;
                        uvec3 _673 = uvec3(ssbo_8_1.data[_664], ssbo_8_1.data[_664 + 1u], ssbo_8_1.data[_664 + 2u]);
                        precise float _679 = uintBitsToFloat(_645.y) * _587;
                        precise float _680 = _679 + uintBitsToFloat(_603.y);
                        precise float _683 = uintBitsToFloat(_645.z) * _587;
                        precise float _684 = _683 + uintBitsToFloat(_603.z);
                        precise float _687 = uintBitsToFloat(_659.z) * _589;
                        precise float _688 = _687 + uintBitsToFloat(_617.z);
                        precise float _689 = _406 - _680;
                        precise float _690 = _688 - _684;
                        precise float _693 = uintBitsToFloat(_659.y) * _589;
                        precise float _694 = _693 + uintBitsToFloat(_617.y);
                        precise float _697 = uintBitsToFloat(_645.x) * _587;
                        precise float _698 = _697 + uintBitsToFloat(_603.x);
                        precise float _701 = uintBitsToFloat(_673.y) * _591;
                        precise float _702 = _701 + uintBitsToFloat(_631.y);
                        precise float _705 = _589 * uintBitsToFloat(_659.x);
                        precise float _706 = _705 + uintBitsToFloat(_617.x);
                        precise float _707 = _690 * _689;
                        precise float _708 = _409 - _684;
                        precise float _709 = _694 - _680;
                        precise float _710 = _706 - _698;
                        precise float _711 = _702 - _680;
                        precise float _714 = uintBitsToFloat(_673.z) * _591;
                        precise float _715 = _714 + uintBitsToFloat(_631.z);
                        precise float _716 = _710 * _708;
                        precise float _717 = _403 - _698;
                        precise float _718 = _711 * _708;
                        precise float _719 = _715 - _684;
                        precise float _721 = _708 * (-_709);
                        precise float _722 = _721 + _707;
                        precise float _725 = _591 * uintBitsToFloat(_673.x);
                        precise float _726 = _725 + uintBitsToFloat(_631.x);
                        float _727 = uintBitsToFloat(_442);
                        precise float _728 = _727 * _722;
                        precise float _729 = _709 * _717;
                        precise float _730 = _726 - _698;
                        precise float _732 = _717 * (-_690);
                        precise float _733 = _732 + _716;
                        precise float _735 = _689 * (-_719);
                        precise float _736 = _735 + _718;
                        precise float _737 = _719 * _717;
                        float _738 = uintBitsToFloat(_443);
                        precise float _739 = _733 * _738;
                        precise float _740 = _739 + _728;
                        precise float _742 = _689 * (-_710);
                        precise float _743 = _742 + _729;
                        precise float _744 = _727 * _736;
                        precise float _746 = _708 * (-_730);
                        precise float _747 = _746 + _737;
                        precise float _748 = _730 * _689;
                        float _749 = uintBitsToFloat(_444);
                        precise float _750 = _743 * _749;
                        precise float _751 = _750 + _740;
                        precise float _752 = _747 * _738;
                        precise float _753 = _752 + _744;
                        precise float _755 = _717 * (-_711);
                        precise float _756 = _755 + _748;
                        precise float _758 = (-_592) * _751;
                        precise float _759 = _758 + 1.0;
                        precise float _760 = _756 * _749;
                        precise float _761 = _760 + _753;
                        precise float _762 = _592 * _751;
                        precise float _764 = _592 * _761;
                        precise float _767 = _761 * (-_592);
                        precise float _768 = _767 + _759;
                        _770 = floatBitsToUint(_768);
                        _771 = floatBitsToUint(_762);
                        _772 = 0u;
                        _773 = floatBitsToUint(_764);
                    }
                    else
                    {
                        _770 = 1065353216u;
                        _771 = 1065353216u;
                        _772 = 3221225472u;
                        _773 = 1065353216u;
                    }
                    _774 = _770;
                    _775 = _771;
                    _776 = _772;
                    _777 = _773;
                    _778 = floatBitsToUint(_575);
                }
                else
                {
                    _774 = _560;
                    _775 = _561;
                    _776 = _562;
                    _777 = _563;
                    _778 = _421;
                }
                _789 = _426 && (!((-0.00999999977648258209228515625) <= min(uintBitsToFloat(_776), min(min(uintBitsToFloat(_774), uintBitsToFloat(_775)), uintBitsToFloat(_777)))));
                if (!_789)
                {
                    _847 = _509;
                    _848 = _775;
                    _849 = _515;
                    _850 = _513;
                    _851 = _777;
                    _852 = _511;
                    _853 = _774;
                    _854 = _776;
                    _855 = _778;
                    break;
                }
                else
                {
                    float _791 = uintBitsToFloat(_776);
                    float _792 = uintBitsToFloat(_775);
                    float _793 = uintBitsToFloat(_777);
                    uint _802 = (_412 * 16u) + buf8_dword_off;
                    uvec2 _808 = uvec2(ssbo_9_1.data[_802], ssbo_9_1.data[_802 + 1u]);
                    uint _809 = _808.y;
                    uint _814 = _808.x;
                    vec4 _824 = vec4(vec4(uintBitsToFloat(uvec2(bitfieldExtract(_814, int(0u), int(16u)), bitfieldExtract(_814, int(16u), int(16u)))), uintBitsToFloat(uvec2(bitfieldExtract(_809, int(0u), int(16u)), bitfieldExtract(_809, int(16u), int(16u))))));
                    vec4 _825 = vec4(_824.x, _824.y, _824.z, _824.w);
                    uint _827 = floatBitsToUint(_825.x);
                    bool _831 = _789 && (uintBitsToFloat(_774) >= min(_791, min(_792, _793)));
                    if (_831)
                    {
                        bool _832 = _831 && (_792 < min(_793, _791));
                        uint _834;
                        if (_832)
                        {
                            _834 = floatBitsToUint(_825.y);
                        }
                        else
                        {
                            _834 = _827;
                        }
                        bool _836 = _831 && (!_832);
                        uint _844;
                        if (_836)
                        {
                            bool _837 = _836 && (_793 < _791);
                            uint _839;
                            if (_837)
                            {
                                _839 = floatBitsToUint(_825.z);
                            }
                            else
                            {
                                _839 = _834;
                            }
                            uint _843;
                            if (_836 && (!_837))
                            {
                                _843 = floatBitsToUint(_825.w);
                            }
                            else
                            {
                                _843 = _839;
                            }
                            _844 = _843;
                        }
                        else
                        {
                            _844 = _834;
                        }
                        _845 = _844;
                    }
                    else
                    {
                        _845 = _827;
                    }
                    _846 = _410 + 1u;
                    if (true)
                    {
                        _410 = _846;
                        _411 = _789;
                        _412 = _845;
                        _413 = _509;
                        _414 = _775;
                        _415 = _515;
                        _416 = _513;
                        _417 = _777;
                        _418 = _511;
                        _419 = _774;
                        _420 = _776;
                        _421 = _778;
                        continue;
                    }
                    else
                    {
                        _847 = _509;
                        _848 = _775;
                        _849 = _515;
                        _850 = _513;
                        _851 = _777;
                        _852 = _511;
                        _853 = _774;
                        _854 = _776;
                        _855 = _778;
                        break;
                    }
                }
            }
        }
        if (_412 < wsTets) { wsCache.e[wsKey] = uvec2(wsTag, _412); }
        uint _856 = floatBitsToUint(_852);
        uint _857 = floatBitsToUint(_850);
        uint _858 = floatBitsToUint(_849);
        uint _859 = floatBitsToUint(_847);
        uint _861 = _859 * 7u;
        float _864 = clamp(max(0.0, uintBitsToFloat(_848)), 0.0, 1.0);
        uint _866 = _857 * 7u;
        float _869 = clamp(max(0.0, uintBitsToFloat(_851)), 0.0, 1.0);
        uint _870 = _856 * 7u;
        float _873 = clamp(max(0.0, uintBitsToFloat(_853)), 0.0, 1.0);
        uint _874 = _858 * 7u;
        precise float _875 = _873 + _864;
        precise float _876 = _875 + _869;
        float _879 = clamp(max(0.0, uintBitsToFloat(_854)), 0.0, 1.0);
        precise float _880 = _876 + _879;
        float _881 = 1.0 / _880;
        precise float _882 = _881 * _873;
        precise float _883 = _881 * _864;
        precise float _884 = _881 * _869;
        precise float _885 = _881 * _879;
        uint _888 = (_859 * 14u) + buf9_dword_off;
        uvec2 _894 = uvec2(ssbo_10_1.data[_888], ssbo_10_1.data[_888 + 1u]);
        vec4 _904 = vec4(vec4(unpackHalf2x16(_894.x), unpackHalf2x16(_894.y)));
        vec4 _905 = vec4(_904.x, _904.y, _904.z, _904.w);
        uint _911 = (_856 * 14u) + buf9_dword_off;
        uvec2 _917 = uvec2(ssbo_10_1.data[_911], ssbo_10_1.data[_911 + 1u]);
        vec4 _927 = vec4(vec4(unpackHalf2x16(_917.x), unpackHalf2x16(_917.y)));
        vec4 _928 = vec4(_927.x, _927.y, _927.z, _927.w);
        uint _934 = (_857 * 14u) + buf9_dword_off;
        uvec2 _940 = uvec2(ssbo_10_1.data[_934], ssbo_10_1.data[_934 + 1u]);
        vec4 _950 = vec4(vec4(unpackHalf2x16(_940.x), unpackHalf2x16(_940.y)));
        vec4 _951 = vec4(_950.x, _950.y, _950.z, _950.w);
        uint _957 = (_858 * 14u) + buf9_dword_off;
        uvec2 _963 = uvec2(ssbo_10_1.data[_957], ssbo_10_1.data[_957 + 1u]);
        vec4 _973 = vec4(vec4(unpackHalf2x16(_963.x), unpackHalf2x16(_963.y)));
        vec4 _974 = vec4(_973.x, _973.y, _973.z, _973.w);
        uint _987 = ((_861 + 6u) * 2u) + buf9_dword_off;
        uvec2 _993 = uvec2(ssbo_10_1.data[_987], ssbo_10_1.data[_987 + 1u]);
        vec4 _1003 = vec4(vec4(unpackHalf2x16(_993.x), unpackHalf2x16(_993.y)));
        vec4 _1004 = vec4(_1003.x, _1003.y, _1003.z, _1003.w);
        float _1005 = _1004.w;
        uint _1007 = ((_874 + 6u) * 2u) + buf9_dword_off;
        uvec2 _1013 = uvec2(ssbo_10_1.data[_1007], ssbo_10_1.data[_1007 + 1u]);
        vec4 _1023 = vec4(vec4(unpackHalf2x16(_1013.x), unpackHalf2x16(_1013.y)));
        vec4 _1024 = vec4(_1023.x, _1023.y, _1023.z, _1023.w);
        float _1025 = _1024.w;
        uint _1027 = ((_861 + 1u) * 2u) + buf9_dword_off;
        uvec2 _1033 = uvec2(ssbo_10_1.data[_1027], ssbo_10_1.data[_1027 + 1u]);
        vec4 _1043 = vec4(vec4(unpackHalf2x16(_1033.x), unpackHalf2x16(_1033.y)));
        vec4 _1044 = vec4(_1043.x, _1043.y, _1043.z, _1043.w);
        uint _1050 = ((_861 + 2u) * 2u) + buf9_dword_off;
        uvec2 _1056 = uvec2(ssbo_10_1.data[_1050], ssbo_10_1.data[_1050 + 1u]);
        vec4 _1066 = vec4(vec4(unpackHalf2x16(_1056.x), unpackHalf2x16(_1056.y)));
        vec4 _1067 = vec4(_1066.x, _1066.y, _1066.z, _1066.w);
        uint _1077 = ((_866 + 6u) * 2u) + buf9_dword_off;
        uvec2 _1083 = uvec2(ssbo_10_1.data[_1077], ssbo_10_1.data[_1077 + 1u]);
        vec4 _1093 = vec4(vec4(unpackHalf2x16(_1083.x), unpackHalf2x16(_1083.y)));
        vec4 _1094 = vec4(_1093.x, _1093.y, _1093.z, _1093.w);
        float _1095 = _1094.w;
        uint _1097 = ((_870 + 1u) * 2u) + buf9_dword_off;
        uvec2 _1103 = uvec2(ssbo_10_1.data[_1097], ssbo_10_1.data[_1097 + 1u]);
        vec4 _1113 = vec4(vec4(unpackHalf2x16(_1103.x), unpackHalf2x16(_1103.y)));
        vec4 _1114 = vec4(_1113.x, _1113.y, _1113.z, _1113.w);
        uint _1120 = ((_866 + 1u) * 2u) + buf9_dword_off;
        uvec2 _1126 = uvec2(ssbo_10_1.data[_1120], ssbo_10_1.data[_1120 + 1u]);
        vec4 _1136 = vec4(vec4(unpackHalf2x16(_1126.x), unpackHalf2x16(_1126.y)));
        vec4 _1137 = vec4(_1136.x, _1136.y, _1136.z, _1136.w);
        uint _1143 = ((_866 + 2u) * 2u) + buf9_dword_off;
        uvec2 _1149 = uvec2(ssbo_10_1.data[_1143], ssbo_10_1.data[_1143 + 1u]);
        vec4 _1159 = vec4(vec4(unpackHalf2x16(_1149.x), unpackHalf2x16(_1149.y)));
        vec4 _1160 = vec4(_1159.x, _1159.y, _1159.z, _1159.w);
        uint _1169 = ((_870 + 6u) * 2u) + buf9_dword_off;
        uvec2 _1175 = uvec2(ssbo_10_1.data[_1169], ssbo_10_1.data[_1169 + 1u]);
        vec4 _1185 = vec4(vec4(unpackHalf2x16(_1175.x), unpackHalf2x16(_1175.y)));
        vec4 _1186 = vec4(_1185.x, _1185.y, _1185.z, _1185.w);
        float _1187 = _1186.w;
        uint _1189 = ((_870 + 2u) * 2u) + buf9_dword_off;
        uvec2 _1195 = uvec2(ssbo_10_1.data[_1189], ssbo_10_1.data[_1189 + 1u]);
        vec4 _1205 = vec4(vec4(unpackHalf2x16(_1195.x), unpackHalf2x16(_1195.y)));
        vec4 _1206 = vec4(_1205.x, _1205.y, _1205.z, _1205.w);
        uint _1212 = ((_874 + 1u) * 2u) + buf9_dword_off;
        uvec2 _1218 = uvec2(ssbo_10_1.data[_1212], ssbo_10_1.data[_1212 + 1u]);
        vec4 _1228 = vec4(vec4(unpackHalf2x16(_1218.x), unpackHalf2x16(_1218.y)));
        vec4 _1229 = vec4(_1228.x, _1228.y, _1228.z, _1228.w);
        uint _1236 = ((_874 + 2u) * 2u) + buf9_dword_off;
        uvec2 _1242 = uvec2(ssbo_10_1.data[_1236], ssbo_10_1.data[_1236 + 1u]);
        vec4 _1252 = vec4(vec4(unpackHalf2x16(_1242.x), unpackHalf2x16(_1242.y)));
        vec4 _1253 = vec4(_1252.x, _1252.y, _1252.z, _1252.w);
        precise float _1259 = (-0.001000000047497451305389404296875) * ((65535u == _858) ? uintBitsToFloat(_855) : 0.0);
        precise float _1261 = _1259 + 2.0;
        precise float _1264 = _905.x * _882;
        precise float _1265 = _1005 * _905.w;
        precise float _1266 = _1005 * _905.y;
        precise float _1267 = _1005 * _1044.w;
        precise float _1268 = _1005 * _1044.y;
        precise float _1269 = _1005 * _1067.w;
        precise float _1270 = _1005 * _905.z;
        precise float _1271 = _1005 * _1067.y;
        precise float _1272 = _1044.x * _882;
        precise float _1273 = _1269 * _882;
        precise float _1274 = _928.x * _883;
        precise float _1275 = _1274 + _1264;
        precise float _1276 = _951.x * _884;
        precise float _1277 = _1276 + _1275;
        precise float _1278 = _1005 * _1067.z;
        precise float _1279 = _1005 * _1044.z;
        precise float _1280 = _1187 * _928.w;
        precise float _1281 = _1266 * _882;
        precise float _1282 = _1187 * _928.y;
        precise float _1283 = _1270 * _882;
        precise float _1284 = _1187 * _1114.w;
        precise float _1285 = _1187 * _1114.z;
        precise float _1286 = _1271 * _882;
        precise float _1287 = _1278 * _882;
        precise float _1288 = _1187 * _1206.z;
        precise float _1289 = _1067.x * _882;
        precise float _1290 = _1095 * _951.w;
        precise float _1291 = _1187 * _928.z;
        precise float _1292 = _1267 * _882;
        precise float _1293 = _1095 * _951.y;
        precise float _1294 = _1095 * _951.z;
        precise float _1295 = _1095 * _1137.y;
        precise float _1296 = _1095 * _1137.z;
        precise float _1297 = _1095 * _1160.y;
        precise float _1298 = _883 * _1282;
        precise float _1299 = _1298 + _1281;
        precise float _1300 = _1095 * _1160.z;
        precise float _1301 = _883 * _1291;
        precise float _1302 = _1301 + _1283;
        precise float _1303 = _1095 * _1137.w;
        precise float _1304 = _883 * _1284;
        precise float _1305 = _1304 + _1292;
        precise float _1306 = _883 * _1114.x;
        precise float _1307 = _1306 + _1272;
        precise float _1308 = _1095 * _1160.w;
        precise float _1309 = _883 * _1288;
        precise float _1310 = _1309 + _1287;
        precise float _1311 = _883 * _1206.x;
        precise float _1312 = _1311 + _1289;
        precise float _1313 = _1025 * _974.w;
        precise float _1314 = _1025 * _974.y;
        precise float _1315 = _1265 * _882;
        precise float _1316 = _883 * _1280;
        precise float _1317 = _1316 + _1315;
        precise float _1318 = _1025 * _974.z;
        precise float _1319 = _1279 * _882;
        precise float _1320 = _1187 * _1206.w;
        precise float _1321 = _883 * _1285;
        precise float _1322 = _1321 + _1319;
        precise float _1323 = _883 * _1320;
        precise float _1324 = _1323 + _1273;
        precise float _1325 = _1025 * _1229.w;
        precise float _1326 = _1025 * _1229.y;
        precise float _1327 = _1296 * _884;
        precise float _1328 = _1327 + _1322;
        precise float _1329 = _1025 * _1229.z;
        precise float _1330 = _1025 * _1253.w;
        precise float _1331 = _1025 * _1253.y;
        precise float _1332 = _1300 * _884;
        precise float _1333 = _1332 + _1310;
        precise float _1334 = _1025 * _1253.z;
        precise float _1335 = _884 * _1293;
        precise float _1336 = _1335 + _1299;
        precise float _1337 = _884 * _1290;
        precise float _1338 = _1337 + _1317;
        precise float _1339 = _884 * _1294;
        precise float _1340 = _1339 + _1302;
        precise float _1341 = _884 * _1303;
        precise float _1342 = _1341 + _1305;
        precise float _1343 = _884 * _1137.x;
        precise float _1344 = _1343 + _1307;
        precise float _1345 = _884 * _1160.x;
        precise float _1346 = _1345 + _1312;
        precise float _1347 = _974.x * _885;
        precise float _1348 = _1347 + _1277;
        precise float _1350 = _1268 * _882;
        precise float _1351 = _1187 * _1114.y;
        precise float _1352 = _1187 * _1206.y;
        precise float _1353 = _883 * _1351;
        precise float _1354 = _1353 + _1350;
        precise float _1355 = _883 * _1352;
        precise float _1356 = _1355 + _1286;
        precise float _1357 = _1295 * _884;
        precise float _1358 = _1357 + _1354;
        precise float _1359 = _1308 * _884;
        precise float _1360 = _1359 + _1324;
        precise float _1361 = _1297 * _884;
        precise float _1362 = _1361 + _1356;
        precise float _1363 = _1253.x * _885;
        precise float _1364 = _1363 + _1346;
        precise float _1366 = _885 * _1313;
        precise float _1367 = _1366 + _1338;
        precise float _1369 = _885 * _1314;
        precise float _1370 = _1369 + _1336;
        precise float _1372 = _885 * _1318;
        precise float _1373 = _1372 + _1340;
        precise float _1375 = _885 * _1325;
        precise float _1376 = _1375 + _1342;
        precise float _1378 = _885 * _1326;
        precise float _1379 = _1378 + _1358;
        precise float _1381 = _885 * _1329;
        precise float _1382 = _1381 + _1328;
        precise float _1384 = _885 * _1229.x;
        precise float _1385 = _1384 + _1344;
        precise float _1387 = _885 * _1330;
        precise float _1388 = _1387 + _1360;
        precise float _1390 = _885 * _1331;
        precise float _1391 = _1390 + _1362;
        precise float _1393 = _885 * _1334;
        precise float _1394 = _1393 + _1333;
        _1396 = floatBitsToUint(_1388);
        _1397 = floatBitsToUint(_1391);
        _1398 = floatBitsToUint(_1394);
        _1399 = floatBitsToUint(_1367);
        _1400 = floatBitsToUint(_1370);
        _1401 = floatBitsToUint(_1376);
        _1402 = floatBitsToUint(_1373);
        _1403 = floatBitsToUint(_1379);
        _1404 = floatBitsToUint(_1382);
        _1405 = floatBitsToUint(_1348);
        _1406 = floatBitsToUint(_1385);
        _1407 = floatBitsToUint(_1364);
        _1408 = floatBitsToUint(clamp(_1261, 0.0, 1.0));
    }
    else
    {
        _1396 = 0u;
        _1397 = 0u;
        _1398 = 0u;
        _1399 = 0u;
        _1400 = 0u;
        _1401 = 0u;
        _1402 = 0u;
        _1403 = 0u;
        _1404 = 0u;
        _1405 = 0u;
        _1406 = 0u;
        _1407 = 0u;
        _1408 = 0u;
    }
    uint _1418 = ((_233 * 24u) + 20u) + buf3_dword_off;
    uvec4 _1430 = uvec4(ssbo_4_1.data[_1418], ssbo_4_1.data[_1418 + 1u], ssbo_4_1.data[_1418 + 2u], ssbo_4_1.data[_1418 + 3u]);
    uint _1437 = ((_233 * 24u) + 16u) + buf3_dword_off;
    uvec3 _1446 = uvec3(ssbo_4_1.data[_1437], ssbo_4_1.data[_1437 + 1u], ssbo_4_1.data[_1437 + 2u]);
    uint _1453 = ((_233 * 24u) + 12u) + buf3_dword_off;
    uvec4 _1465 = uvec4(ssbo_4_1.data[_1453], ssbo_4_1.data[_1453 + 1u], ssbo_4_1.data[_1453 + 2u], ssbo_4_1.data[_1453 + 3u]);
    precise float _1470 = _303 * _212;
    precise float _1471 = _306 * _212;
    precise float _1473 = _211 * uintBitsToFloat(_246);
    precise float _1474 = _1473 + _1470;
    precise float _1476 = uintBitsToFloat(_247) * _211;
    precise float _1477 = _1476 + _1471;
    precise float _1478 = _309 * _212;
    precise float _1480 = _210 * uintBitsToFloat(_261);
    precise float _1481 = _1480 + _1474;
    precise float _1482 = _1481 * _1481;
    precise float _1484 = uintBitsToFloat(_262) * _210;
    precise float _1485 = _1484 + _1477;
    precise float _1487 = _211 * uintBitsToFloat(_248);
    precise float _1488 = _1487 + _1478;
    precise float _1489 = _1485 * _1485;
    precise float _1490 = _1489 + _1482;
    precise float _1492 = uintBitsToFloat(_263) * _210;
    precise float _1493 = _1492 + _1488;
    precise float _1494 = _1493 * _1493;
    precise float _1495 = _1494 + _1490;
    float _1497 = min(3.4028234663852885981170418348452e+38, inversesqrt(_1495));
    precise float _1498 = _1481 * _1497;
    precise float _1499 = _1485 * _1497;
    precise float _1501 = uintBitsToFloat(_1396) * _1498;
    precise float _1502 = _1493 * _1497;
    precise float _1504 = _1499 * uintBitsToFloat(_1397);
    precise float _1505 = _1504 + _1501;
    precise float _1559 = _1502 * uintBitsToFloat(_1398);
    precise float _1560 = _1559 + _1505;
    precise float _1586 = uintBitsToFloat(_1399) * _1498;
    precise float _1588 = _1499 * uintBitsToFloat(_1400);
    precise float _1589 = _1588 + _1586;
    precise float _1591 = uintBitsToFloat(_1401) * _1498;
    precise float _1593 = _1502 * uintBitsToFloat(_1402);
    precise float _1594 = _1593 + _1589;
    precise float _1596 = _1499 * uintBitsToFloat(_1403);
    precise float _1597 = _1596 + _1591;
    precise float _1599 = uintBitsToFloat(_1404) * _1502;
    precise float _1600 = _1599 + _1597;
    float _1601 = uintBitsToFloat(_1405);
    precise float _1602 = _1601 - _1594;
    float _1603 = uintBitsToFloat(_1406);
    precise float _1604 = _1603 - _1600;
    float _1605 = uintBitsToFloat(_1407);
    precise float _1606 = _1605 - _1560;
    precise float _1607 = _1601 + _1594;
    precise float _1608 = _1603 + _1600;
    precise float _1609 = _1605 + _1560;
    precise float _1615 = uintBitsToFloat(ssbo_11_1.data[11u + buf10_dword_off]) * _330;
    precise float _1616 = _1615 + uintBitsToFloat(ssbo_11_1.data[15u + buf10_dword_off]);
    precise float _1618 = uintBitsToFloat(ssbo_11_1.data[8u + buf10_dword_off]) * _330;
    precise float _1619 = _1618 + uintBitsToFloat(ssbo_11_1.data[12u + buf10_dword_off]);
    precise float _1621 = uintBitsToFloat(ssbo_11_1.data[9u + buf10_dword_off]) * _330;
    precise float _1622 = _1621 + uintBitsToFloat(ssbo_11_1.data[13u + buf10_dword_off]);
    precise float _1624 = uintBitsToFloat(ssbo_11_1.data[10u + buf10_dword_off]) * _330;
    precise float _1625 = _1624 + uintBitsToFloat(ssbo_11_1.data[14u + buf10_dword_off]);
    precise float _1627 = uintBitsToFloat(ssbo_11_1.data[4u + buf10_dword_off]) * _328;
    precise float _1628 = _1627 + _1619;
    precise float _1630 = uintBitsToFloat(ssbo_11_1.data[5u + buf10_dword_off]) * _328;
    precise float _1631 = _1630 + _1622;
    precise float _1633 = uintBitsToFloat(ssbo_11_1.data[6u + buf10_dword_off]) * _328;
    precise float _1634 = _1633 + _1625;
    precise float _1636 = uintBitsToFloat(ssbo_11_1.data[7u + buf10_dword_off]) * _328;
    precise float _1637 = _1636 + _1616;
    precise float _1639 = uintBitsToFloat(ssbo_11_1.data[0u + buf10_dword_off]) * _326;
    precise float _1640 = _1639 + _1628;
    precise float _1642 = uintBitsToFloat(ssbo_11_1.data[1u + buf10_dword_off]) * _326;
    precise float _1643 = _1642 + _1631;
    precise float _1645 = uintBitsToFloat(ssbo_11_1.data[2u + buf10_dword_off]) * _326;
    precise float _1646 = _1645 + _1634;
    precise float _1648 = uintBitsToFloat(ssbo_11_1.data[3u + buf10_dword_off]) * _326;
    precise float _1649 = _1648 + _1637;
    gl_Position.x = _1640;
    gl_Position.y = _1643;
    gl_Position.z = _1646;
    gl_Position.w = _1649;
    float _1654 = 1.0 / _1649;
    precise float _1655 = _1640 * _1654;
    precise float _1656 = _1643 * _1654;
    precise float _1660 = _1655 * uintBitsToFloat(ssbo_11_1.data[36u + buf10_dword_off]);
    precise float _1661 = _1660 + uintBitsToFloat(ssbo_11_1.data[38u + buf10_dword_off]);
    precise float _1663 = _1656 * uintBitsToFloat(ssbo_11_1.data[37u + buf10_dword_off]);
    precise float _1664 = _1663 + uintBitsToFloat(ssbo_11_1.data[39u + buf10_dword_off]);
    precise float _1666 = uintBitsToFloat(ssbo_11_1.data[46u + buf10_dword_off]) * _1661;
    precise float _1668 = uintBitsToFloat(ssbo_11_1.data[47u + buf10_dword_off]) * _1664;
    precise float _1673 = 0.00390625 * float(255u & ssbo_4_1.data[((_233 * 24u) + 11u) + buf3_dword_off]);
    precise float _1676 = uintBitsToFloat(_1430.z) * _222.x;
    precise float _1677 = _1676 + uintBitsToFloat(_1430.x);
    precise float _1680 = uintBitsToFloat(_1430.w) * _222.y;
    precise float _1681 = _1680 + uintBitsToFloat(_1430.y);
    out_attr6.x = _1602;
    out_attr6.y = _1604;
    out_attr6.z = _1606;
    out_attr6.w = 0.0;
    out_attr5.x = _1607;
    out_attr5.y = _1608;
    out_attr5.z = _1609;
    out_attr5.w = uintBitsToFloat(_1408);
    out_attr4.x = uintBitsToFloat(_1446.x);
    out_attr4.y = uintBitsToFloat(_1446.y);
    out_attr4.z = uintBitsToFloat(_1446.z);
    out_attr4.w = 0.0;
    out_attr3.x = _1666;
    out_attr3.y = _1668;
    out_attr3.z = _1673;
    out_attr3.w = 0.0;
    out_attr2.x = uintBitsToFloat(_1465.x);
    out_attr2.y = uintBitsToFloat(_1465.y);
    out_attr2.z = uintBitsToFloat(_1465.z);
    out_attr2.w = uintBitsToFloat(_1465.w);
    out_attr1.x = _1677;
    out_attr1.y = _1681;
    out_attr1.z = _222.z;
    out_attr1.w = 0.0;
    out_attr0.x = _1481;
    out_attr0.y = _1485;
    out_attr0.z = _1493;
    out_attr0.w = 0.0;
}

