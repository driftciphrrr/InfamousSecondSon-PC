// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Second variant of the debris vertex shader 0x3ab1ca58 (debris_light_walk.vert), the one the
// game's 1.00 release (CUSA00004) draws with: its light-probe data is read as 16-bit halves. The
// same change as there: the tetrahedron walk starts where the last walk in the same 64-unit cell
// ended and takes at most 8 steps a frame.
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
    uint buf6_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(16u), int(8u)) >> 2u;
    uint buf7_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(24u), int(8u)) >> 2u;
    uint buf8_off = bitfieldExtract(push_data.buf_offsets0.z, int(0u), int(8u));
    uint buf9_off = bitfieldExtract(push_data.buf_offsets0.z, int(8u), int(8u));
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
    uint _1236;
    uint _1237;
    uint _1238;
    uint _1239;
    uint _1240;
    uint _1241;
    uint _1242;
    uint _1243;
    uint _1244;
    uint _1245;
    uint _1246;
    uint _1247;
    uint _1248;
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
        float _494;
        bool _762;
        uint _807;
        uint _747;
        uint _748;
        uint _749;
        uint _750;
        uint _751;
        uint _806;
        uint _808;
        float _809;
        uint _810;
        uint _811;
        uint _812;
        uint _813;
        uint _410 = 0u;
        bool _411 = true;
        uint _412 = ssbo_3_1.data[_230];
        uint _413;
        float _414 = _294;
        uint _415;
        uint _416;
        uint _417;
        uint _418 = 0u;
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
            bool _423 = _411 && (((_410 < min(srt_flatbuf_1.data[10u], 8u)) ? _411 : false) || (!_411));
            if (!_423)
            {
                _808 = _413;
                _809 = _414;
                _810 = _415;
                _811 = _416;
                _812 = _417;
                _813 = _418;
                break;
            }
            else
            {
                uint _426 = (_412 * 16u) + buf4_dword_off;
                uvec4 _438 = uvec4(ssbo_5_1.data[_426], ssbo_5_1.data[_426 + 1u], ssbo_5_1.data[_426 + 2u], ssbo_5_1.data[_426 + 3u]);
                uint _439 = _438.x;
                uint _440 = _438.y;
                uint _441 = _438.z;
                uint _442 = _438.w;
                uint _445 = ((_412 * 16u) + 4u) + buf4_dword_off;
                uvec4 _457 = uvec4(ssbo_5_1.data[_445], ssbo_5_1.data[_445 + 1u], ssbo_5_1.data[_445 + 2u], ssbo_5_1.data[_445 + 3u]);
                uint _458 = _457.x;
                uint _459 = _457.y;
                uint _460 = _457.z;
                uint _461 = _457.w;
                uint _464 = ((_412 * 16u) + 8u) + buf4_dword_off;
                uvec4 _476 = uvec4(ssbo_5_1.data[_464], ssbo_5_1.data[_464 + 1u], ssbo_5_1.data[_464 + 2u], ssbo_5_1.data[_464 + 3u]);
                uint _477 = _476.x;
                uint _478 = _476.y;
                uint _479 = _476.z;
                uint _484 = uint(ssbo_6_7.data[0u + buf5_off]);
                _494 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_484, int(0u), int(8u)), bitfieldExtract(_484, int(8u), int(8u)), bitfieldExtract(_484, int(16u), int(8u)), bitfieldExtract(_484, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x).w;
                bool _497 = _423 && (65535u != floatBitsToUint(_494));
                uint _538;
                uint _539;
                uint _540;
                uint _541;
                uint _542;
                if (_497)
                {
                    precise float _500 = _403 * uintBitsToFloat(_439);
                    precise float _501 = _500 + uintBitsToFloat(_442);
                    precise float _504 = _403 * uintBitsToFloat(_458);
                    precise float _505 = _504 + uintBitsToFloat(_461);
                    precise float _507 = uintBitsToFloat(_459) * _406;
                    precise float _508 = _507 + _505;
                    precise float _511 = uintBitsToFloat(_477) * _403;
                    precise float _512 = _511 + uintBitsToFloat(_476.w);
                    precise float _514 = _406 * uintBitsToFloat(_440);
                    precise float _515 = _514 + _501;
                    precise float _518 = uintBitsToFloat(_441) * _409;
                    precise float _519 = _518 + _515;
                    precise float _522 = _409 * uintBitsToFloat(_460);
                    precise float _523 = _522 + _508;
                    precise float _526 = _406 * uintBitsToFloat(_478);
                    precise float _527 = _526 + _512;
                    precise float _530 = (-_519) + (-_523);
                    precise float _532 = uintBitsToFloat(_479) * _409;
                    precise float _533 = _532 + _527;
                    precise float _535 = _530 - _533;
                    precise float _536 = 1.0 + _535;
                    _538 = floatBitsToUint(_515);
                    _539 = floatBitsToUint(_519);
                    _540 = floatBitsToUint(_523);
                    _541 = floatBitsToUint(_536);
                    _542 = floatBitsToUint(_533);
                }
                else
                {
                    _538 = _442;
                    _539 = _461;
                    _540 = _413;
                    _541 = _417;
                    _542 = _415;
                }
                bool _544 = _423 && (!_497);
                if (_544)
                {
                    precise float _546 = uintBitsToFloat(_439) * _403;
                    precise float _548 = _406 * uintBitsToFloat(_440);
                    precise float _549 = _548 + _546;
                    precise float _551 = _409 * uintBitsToFloat(_441);
                    precise float _552 = _551 + _549;
                    float _553 = uintBitsToFloat(_538);
                    precise float _554 = _552 - _553;
                    uint _743;
                    uint _744;
                    uint _745;
                    uint _746;
                    if (_544 && (_552 >= _553))
                    {
                        precise float _560 = _554 * uintBitsToFloat(_477);
                        precise float _561 = _560 + uintBitsToFloat(_478);
                        precise float _563 = _561 * _554;
                        precise float _564 = _563 + uintBitsToFloat(_479);
                        precise float _566 = uintBitsToFloat(_458) * _554;
                        precise float _568 = uintBitsToFloat(_460) * _554;
                        precise float _570 = uintBitsToFloat(_459) * _554;
                        float _571 = 1.0 / _564;
                        uint _572 = 0u + buf6_dword_off;
                        uvec3 _581 = uvec3(ssbo_7_1.data[_572], ssbo_7_1.data[_572 + 1u], ssbo_7_1.data[_572 + 2u]);
                        uint _585 = 0u + buf6_dword_off;
                        uvec3 _594 = uvec3(ssbo_7_1.data[_585], ssbo_7_1.data[_585 + 1u], ssbo_7_1.data[_585 + 2u]);
                        uint _598 = 0u + buf6_dword_off;
                        uvec3 _607 = uvec3(ssbo_7_1.data[_598], ssbo_7_1.data[_598 + 1u], ssbo_7_1.data[_598 + 2u]);
                        uint _611 = 0u + buf7_dword_off;
                        uvec3 _620 = uvec3(ssbo_8_1.data[_611], ssbo_8_1.data[_611 + 1u], ssbo_8_1.data[_611 + 2u]);
                        uint _624 = 0u + buf7_dword_off;
                        uvec3 _633 = uvec3(ssbo_8_1.data[_624], ssbo_8_1.data[_624 + 1u], ssbo_8_1.data[_624 + 2u]);
                        uint _637 = 0u + buf7_dword_off;
                        uvec3 _646 = uvec3(ssbo_8_1.data[_637], ssbo_8_1.data[_637 + 1u], ssbo_8_1.data[_637 + 2u]);
                        precise float _652 = uintBitsToFloat(_620.y) * _566;
                        precise float _653 = _652 + uintBitsToFloat(_581.y);
                        precise float _656 = uintBitsToFloat(_620.z) * _566;
                        precise float _657 = _656 + uintBitsToFloat(_581.z);
                        precise float _660 = uintBitsToFloat(_633.z) * _568;
                        precise float _661 = _660 + uintBitsToFloat(_594.z);
                        precise float _662 = _406 - _653;
                        precise float _663 = _661 - _657;
                        precise float _666 = uintBitsToFloat(_633.y) * _568;
                        precise float _667 = _666 + uintBitsToFloat(_594.y);
                        precise float _670 = uintBitsToFloat(_620.x) * _566;
                        precise float _671 = _670 + uintBitsToFloat(_581.x);
                        precise float _674 = uintBitsToFloat(_646.y) * _570;
                        precise float _675 = _674 + uintBitsToFloat(_607.y);
                        precise float _678 = _568 * uintBitsToFloat(_633.x);
                        precise float _679 = _678 + uintBitsToFloat(_594.x);
                        precise float _680 = _663 * _662;
                        precise float _681 = _409 - _657;
                        precise float _682 = _667 - _653;
                        precise float _683 = _679 - _671;
                        precise float _684 = _675 - _653;
                        precise float _687 = uintBitsToFloat(_646.z) * _570;
                        precise float _688 = _687 + uintBitsToFloat(_607.z);
                        precise float _689 = _683 * _681;
                        precise float _690 = _403 - _671;
                        precise float _691 = _684 * _681;
                        precise float _692 = _688 - _657;
                        precise float _694 = _681 * (-_682);
                        precise float _695 = _694 + _680;
                        precise float _698 = _570 * uintBitsToFloat(_646.x);
                        precise float _699 = _698 + uintBitsToFloat(_607.x);
                        float _700 = uintBitsToFloat(_439);
                        precise float _701 = _700 * _695;
                        precise float _702 = _682 * _690;
                        precise float _703 = _699 - _671;
                        precise float _705 = _690 * (-_663);
                        precise float _706 = _705 + _689;
                        precise float _708 = _662 * (-_692);
                        precise float _709 = _708 + _691;
                        precise float _710 = _692 * _690;
                        float _711 = uintBitsToFloat(_440);
                        precise float _712 = _706 * _711;
                        precise float _713 = _712 + _701;
                        precise float _715 = _662 * (-_683);
                        precise float _716 = _715 + _702;
                        precise float _717 = _700 * _709;
                        precise float _719 = _681 * (-_703);
                        precise float _720 = _719 + _710;
                        precise float _721 = _703 * _662;
                        float _722 = uintBitsToFloat(_441);
                        precise float _723 = _716 * _722;
                        precise float _724 = _723 + _713;
                        precise float _725 = _720 * _711;
                        precise float _726 = _725 + _717;
                        precise float _728 = _690 * (-_684);
                        precise float _729 = _728 + _721;
                        precise float _731 = (-_571) * _724;
                        precise float _732 = _731 + 1.0;
                        precise float _733 = _729 * _722;
                        precise float _734 = _733 + _726;
                        precise float _735 = _571 * _724;
                        precise float _737 = _571 * _734;
                        precise float _740 = _734 * (-_571);
                        precise float _741 = _740 + _732;
                        _743 = floatBitsToUint(_741);
                        _744 = floatBitsToUint(_735);
                        _745 = 0u;
                        _746 = floatBitsToUint(_737);
                    }
                    else
                    {
                        _743 = 1065353216u;
                        _744 = 1065353216u;
                        _745 = 3221225472u;
                        _746 = 1065353216u;
                    }
                    _747 = _743;
                    _748 = _744;
                    _749 = _745;
                    _750 = _746;
                    _751 = floatBitsToUint(_554);
                }
                else
                {
                    _747 = _539;
                    _748 = _540;
                    _749 = _541;
                    _750 = _542;
                    _751 = _418;
                }
                _762 = _423 && (!((-0.00999999977648258209228515625) <= min(uintBitsToFloat(_749), min(min(uintBitsToFloat(_747), uintBitsToFloat(_748)), uintBitsToFloat(_750)))));
                if (!_762)
                {
                    _808 = _748;
                    _809 = _494;
                    _810 = _750;
                    _811 = _747;
                    _812 = _749;
                    _813 = _751;
                    break;
                }
                else
                {
                    float _764 = uintBitsToFloat(_749);
                    float _765 = uintBitsToFloat(_748);
                    float _766 = uintBitsToFloat(_750);
                    uint _777 = uint(ssbo_9_7.data[0u + buf8_off]);
                    vec4 _786 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_777, int(0u), int(8u)), bitfieldExtract(_777, int(8u), int(8u)), bitfieldExtract(_777, int(16u), int(8u)), bitfieldExtract(_777, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
                    uint _788 = floatBitsToUint(_786.x);
                    bool _792 = _762 && (uintBitsToFloat(_747) >= min(_764, min(_765, _766)));
                    if (_792)
                    {
                        bool _793 = _792 && (_765 < min(_766, _764));
                        uint _795;
                        if (_793)
                        {
                            _795 = floatBitsToUint(_786.y);
                        }
                        else
                        {
                            _795 = _788;
                        }
                        bool _797 = _792 && (!_793);
                        uint _805;
                        if (_797)
                        {
                            bool _798 = _797 && (_766 < _764);
                            uint _800;
                            if (_798)
                            {
                                _800 = floatBitsToUint(_786.z);
                            }
                            else
                            {
                                _800 = _795;
                            }
                            uint _804;
                            if (_797 && (!_798))
                            {
                                _804 = floatBitsToUint(_786.w);
                            }
                            else
                            {
                                _804 = _800;
                            }
                            _805 = _804;
                        }
                        else
                        {
                            _805 = _795;
                        }
                        _806 = _805;
                    }
                    else
                    {
                        _806 = _788;
                    }
                    _807 = _410 + 1u;
                    if (true)
                    {
                        _410 = _807;
                        _411 = _762;
                        _412 = _806;
                        _413 = _748;
                        _414 = _494;
                        _415 = _750;
                        _416 = _747;
                        _417 = _749;
                        _418 = _751;
                        continue;
                    }
                    else
                    {
                        _808 = _748;
                        _809 = _494;
                        _810 = _750;
                        _811 = _747;
                        _812 = _749;
                        _813 = _751;
                        break;
                    }
                }
            }
        }
        if (_412 < wsTets) { wsCache.e[wsKey] = uvec2(wsTag, _412); }
        float _817 = clamp(max(0.0, uintBitsToFloat(_808)), 0.0, 1.0);
        float _821 = clamp(max(0.0, uintBitsToFloat(_810)), 0.0, 1.0);
        float _824 = clamp(max(0.0, uintBitsToFloat(_811)), 0.0, 1.0);
        precise float _825 = _824 + _817;
        precise float _826 = _825 + _821;
        float _829 = clamp(max(0.0, uintBitsToFloat(_812)), 0.0, 1.0);
        precise float _830 = _826 + _829;
        float _831 = 1.0 / _830;
        precise float _832 = _831 * _824;
        precise float _833 = _831 * _817;
        precise float _834 = _831 * _821;
        precise float _835 = _831 * _829;
        uint _839 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _848 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_839, int(0u), int(8u)), bitfieldExtract(_839, int(8u), int(8u)), bitfieldExtract(_839, int(16u), int(8u)), bitfieldExtract(_839, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _856 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _865 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_856, int(0u), int(8u)), bitfieldExtract(_856, int(8u), int(8u)), bitfieldExtract(_856, int(16u), int(8u)), bitfieldExtract(_856, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _873 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _882 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_873, int(0u), int(8u)), bitfieldExtract(_873, int(8u), int(8u)), bitfieldExtract(_873, int(16u), int(8u)), bitfieldExtract(_873, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _890 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _899 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_890, int(0u), int(8u)), bitfieldExtract(_890, int(8u), int(8u)), bitfieldExtract(_890, int(16u), int(8u)), bitfieldExtract(_890, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _909 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _918 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_909, int(0u), int(8u)), bitfieldExtract(_909, int(8u), int(8u)), bitfieldExtract(_909, int(16u), int(8u)), bitfieldExtract(_909, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        float _919 = _918.w;
        uint _923 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _932 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_923, int(0u), int(8u)), bitfieldExtract(_923, int(8u), int(8u)), bitfieldExtract(_923, int(16u), int(8u)), bitfieldExtract(_923, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        float _933 = _932.w;
        uint _937 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _946 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_937, int(0u), int(8u)), bitfieldExtract(_937, int(8u), int(8u)), bitfieldExtract(_937, int(16u), int(8u)), bitfieldExtract(_937, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _954 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _963 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_954, int(0u), int(8u)), bitfieldExtract(_954, int(8u), int(8u)), bitfieldExtract(_954, int(16u), int(8u)), bitfieldExtract(_954, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _971 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _980 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_971, int(0u), int(8u)), bitfieldExtract(_971, int(8u), int(8u)), bitfieldExtract(_971, int(16u), int(8u)), bitfieldExtract(_971, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        float _981 = _980.w;
        uint _985 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _994 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_985, int(0u), int(8u)), bitfieldExtract(_985, int(8u), int(8u)), bitfieldExtract(_985, int(16u), int(8u)), bitfieldExtract(_985, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _1002 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _1011 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_1002, int(0u), int(8u)), bitfieldExtract(_1002, int(8u), int(8u)), bitfieldExtract(_1002, int(16u), int(8u)), bitfieldExtract(_1002, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _1019 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _1028 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_1019, int(0u), int(8u)), bitfieldExtract(_1019, int(8u), int(8u)), bitfieldExtract(_1019, int(16u), int(8u)), bitfieldExtract(_1019, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _1036 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _1045 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_1036, int(0u), int(8u)), bitfieldExtract(_1036, int(8u), int(8u)), bitfieldExtract(_1036, int(16u), int(8u)), bitfieldExtract(_1036, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        float _1046 = _1045.w;
        uint _1050 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _1059 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_1050, int(0u), int(8u)), bitfieldExtract(_1050, int(8u), int(8u)), bitfieldExtract(_1050, int(16u), int(8u)), bitfieldExtract(_1050, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _1067 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _1076 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_1067, int(0u), int(8u)), bitfieldExtract(_1067, int(8u), int(8u)), bitfieldExtract(_1067, int(16u), int(8u)), bitfieldExtract(_1067, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        uint _1084 = uint(ssbo_10_7.data[0u + buf9_off]);
        vec4 _1093 = vec4(vec4(uintBitsToFloat(uvec4(bitfieldExtract(_1084, int(0u), int(8u)), bitfieldExtract(_1084, int(8u), int(8u)), bitfieldExtract(_1084, int(16u), int(8u)), bitfieldExtract(_1084, int(24u), int(8u)))).x, 0.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x, vec4(0.0, 1.0, 0.0, 0.0).x);
        precise float _1099 = (-0.001000000047497451305389404296875) * ((65535u == floatBitsToUint(_809)) ? uintBitsToFloat(_813) : 0.0);
        precise float _1101 = _1099 + 2.0;
        precise float _1104 = _848.x * _832;
        precise float _1105 = _919 * _848.w;
        precise float _1106 = _919 * _848.y;
        precise float _1107 = _919 * _946.w;
        precise float _1108 = _919 * _946.y;
        precise float _1109 = _919 * _963.w;
        precise float _1110 = _919 * _848.z;
        precise float _1111 = _919 * _963.y;
        precise float _1112 = _946.x * _832;
        precise float _1113 = _1109 * _832;
        precise float _1114 = _865.x * _833;
        precise float _1115 = _1114 + _1104;
        precise float _1116 = _882.x * _834;
        precise float _1117 = _1116 + _1115;
        precise float _1118 = _919 * _963.z;
        precise float _1119 = _919 * _946.z;
        precise float _1120 = _1046 * _865.w;
        precise float _1121 = _1106 * _832;
        precise float _1122 = _1046 * _865.y;
        precise float _1123 = _1110 * _832;
        precise float _1124 = _1046 * _994.w;
        precise float _1125 = _1046 * _994.z;
        precise float _1126 = _1111 * _832;
        precise float _1127 = _1118 * _832;
        precise float _1128 = _1046 * _1059.z;
        precise float _1129 = _963.x * _832;
        precise float _1130 = _981 * _882.w;
        precise float _1131 = _1046 * _865.z;
        precise float _1132 = _1107 * _832;
        precise float _1133 = _981 * _882.y;
        precise float _1134 = _981 * _882.z;
        precise float _1135 = _981 * _1011.y;
        precise float _1136 = _981 * _1011.z;
        precise float _1137 = _981 * _1028.y;
        precise float _1138 = _833 * _1122;
        precise float _1139 = _1138 + _1121;
        precise float _1140 = _981 * _1028.z;
        precise float _1141 = _833 * _1131;
        precise float _1142 = _1141 + _1123;
        precise float _1143 = _981 * _1011.w;
        precise float _1144 = _833 * _1124;
        precise float _1145 = _1144 + _1132;
        precise float _1146 = _833 * _994.x;
        precise float _1147 = _1146 + _1112;
        precise float _1148 = _981 * _1028.w;
        precise float _1149 = _833 * _1128;
        precise float _1150 = _1149 + _1127;
        precise float _1151 = _833 * _1059.x;
        precise float _1152 = _1151 + _1129;
        precise float _1153 = _933 * _899.w;
        precise float _1154 = _933 * _899.y;
        precise float _1155 = _1105 * _832;
        precise float _1156 = _833 * _1120;
        precise float _1157 = _1156 + _1155;
        precise float _1158 = _933 * _899.z;
        precise float _1159 = _1119 * _832;
        precise float _1160 = _1046 * _1059.w;
        precise float _1161 = _833 * _1125;
        precise float _1162 = _1161 + _1159;
        precise float _1163 = _833 * _1160;
        precise float _1164 = _1163 + _1113;
        precise float _1165 = _933 * _1076.w;
        precise float _1166 = _933 * _1076.y;
        precise float _1167 = _1136 * _834;
        precise float _1168 = _1167 + _1162;
        precise float _1169 = _933 * _1076.z;
        precise float _1170 = _933 * _1093.w;
        precise float _1171 = _933 * _1093.y;
        precise float _1172 = _1140 * _834;
        precise float _1173 = _1172 + _1150;
        precise float _1174 = _933 * _1093.z;
        precise float _1175 = _834 * _1133;
        precise float _1176 = _1175 + _1139;
        precise float _1177 = _834 * _1130;
        precise float _1178 = _1177 + _1157;
        precise float _1179 = _834 * _1134;
        precise float _1180 = _1179 + _1142;
        precise float _1181 = _834 * _1143;
        precise float _1182 = _1181 + _1145;
        precise float _1183 = _834 * _1011.x;
        precise float _1184 = _1183 + _1147;
        precise float _1185 = _834 * _1028.x;
        precise float _1186 = _1185 + _1152;
        precise float _1187 = _899.x * _835;
        precise float _1188 = _1187 + _1117;
        precise float _1190 = _1108 * _832;
        precise float _1191 = _1046 * _994.y;
        precise float _1192 = _1046 * _1059.y;
        precise float _1193 = _833 * _1191;
        precise float _1194 = _1193 + _1190;
        precise float _1195 = _833 * _1192;
        precise float _1196 = _1195 + _1126;
        precise float _1197 = _1135 * _834;
        precise float _1198 = _1197 + _1194;
        precise float _1199 = _1148 * _834;
        precise float _1200 = _1199 + _1164;
        precise float _1201 = _1137 * _834;
        precise float _1202 = _1201 + _1196;
        precise float _1203 = _1093.x * _835;
        precise float _1204 = _1203 + _1186;
        precise float _1206 = _835 * _1153;
        precise float _1207 = _1206 + _1178;
        precise float _1209 = _835 * _1154;
        precise float _1210 = _1209 + _1176;
        precise float _1212 = _835 * _1158;
        precise float _1213 = _1212 + _1180;
        precise float _1215 = _835 * _1165;
        precise float _1216 = _1215 + _1182;
        precise float _1218 = _835 * _1166;
        precise float _1219 = _1218 + _1198;
        precise float _1221 = _835 * _1169;
        precise float _1222 = _1221 + _1168;
        precise float _1224 = _835 * _1076.x;
        precise float _1225 = _1224 + _1184;
        precise float _1227 = _835 * _1170;
        precise float _1228 = _1227 + _1200;
        precise float _1230 = _835 * _1171;
        precise float _1231 = _1230 + _1202;
        precise float _1233 = _835 * _1174;
        precise float _1234 = _1233 + _1173;
        _1236 = floatBitsToUint(_1228);
        _1237 = floatBitsToUint(_1231);
        _1238 = floatBitsToUint(_1234);
        _1239 = floatBitsToUint(_1207);
        _1240 = floatBitsToUint(_1210);
        _1241 = floatBitsToUint(_1216);
        _1242 = floatBitsToUint(_1213);
        _1243 = floatBitsToUint(_1219);
        _1244 = floatBitsToUint(_1222);
        _1245 = floatBitsToUint(_1188);
        _1246 = floatBitsToUint(_1225);
        _1247 = floatBitsToUint(_1204);
        _1248 = floatBitsToUint(clamp(_1101, 0.0, 1.0));
    }
    else
    {
        _1236 = 0u;
        _1237 = 0u;
        _1238 = 0u;
        _1239 = 0u;
        _1240 = 0u;
        _1241 = 0u;
        _1242 = 0u;
        _1243 = 0u;
        _1244 = 0u;
        _1245 = 0u;
        _1246 = 0u;
        _1247 = 0u;
        _1248 = 0u;
    }
    uint _1258 = ((_233 * 24u) + 20u) + buf3_dword_off;
    uvec4 _1270 = uvec4(ssbo_4_1.data[_1258], ssbo_4_1.data[_1258 + 1u], ssbo_4_1.data[_1258 + 2u], ssbo_4_1.data[_1258 + 3u]);
    uint _1277 = ((_233 * 24u) + 16u) + buf3_dword_off;
    uvec3 _1286 = uvec3(ssbo_4_1.data[_1277], ssbo_4_1.data[_1277 + 1u], ssbo_4_1.data[_1277 + 2u]);
    uint _1293 = ((_233 * 24u) + 12u) + buf3_dword_off;
    uvec4 _1305 = uvec4(ssbo_4_1.data[_1293], ssbo_4_1.data[_1293 + 1u], ssbo_4_1.data[_1293 + 2u], ssbo_4_1.data[_1293 + 3u]);
    precise float _1310 = _303 * _212;
    precise float _1311 = _306 * _212;
    precise float _1313 = _211 * uintBitsToFloat(_246);
    precise float _1314 = _1313 + _1310;
    precise float _1316 = uintBitsToFloat(_247) * _211;
    precise float _1317 = _1316 + _1311;
    precise float _1318 = _309 * _212;
    precise float _1320 = _210 * uintBitsToFloat(_261);
    precise float _1321 = _1320 + _1314;
    precise float _1322 = _1321 * _1321;
    precise float _1324 = uintBitsToFloat(_262) * _210;
    precise float _1325 = _1324 + _1317;
    precise float _1327 = _211 * uintBitsToFloat(_248);
    precise float _1328 = _1327 + _1318;
    precise float _1329 = _1325 * _1325;
    precise float _1330 = _1329 + _1322;
    precise float _1332 = uintBitsToFloat(_263) * _210;
    precise float _1333 = _1332 + _1328;
    precise float _1334 = _1333 * _1333;
    precise float _1335 = _1334 + _1330;
    float _1337 = min(3.4028234663852885981170418348452e+38, inversesqrt(_1335));
    precise float _1338 = _1321 * _1337;
    precise float _1339 = _1325 * _1337;
    precise float _1341 = uintBitsToFloat(_1236) * _1338;
    precise float _1342 = _1333 * _1337;
    precise float _1344 = _1339 * uintBitsToFloat(_1237);
    precise float _1345 = _1344 + _1341;
    precise float _1402 = _1342 * uintBitsToFloat(_1238);
    precise float _1403 = _1402 + _1345;
    precise float _1429 = uintBitsToFloat(_1239) * _1338;
    precise float _1431 = _1339 * uintBitsToFloat(_1240);
    precise float _1432 = _1431 + _1429;
    precise float _1434 = uintBitsToFloat(_1241) * _1338;
    precise float _1436 = _1342 * uintBitsToFloat(_1242);
    precise float _1437 = _1436 + _1432;
    precise float _1439 = _1339 * uintBitsToFloat(_1243);
    precise float _1440 = _1439 + _1434;
    precise float _1442 = uintBitsToFloat(_1244) * _1342;
    precise float _1443 = _1442 + _1440;
    float _1444 = uintBitsToFloat(_1245);
    precise float _1445 = _1444 - _1437;
    float _1446 = uintBitsToFloat(_1246);
    precise float _1447 = _1446 - _1443;
    float _1448 = uintBitsToFloat(_1247);
    precise float _1449 = _1448 - _1403;
    precise float _1450 = _1444 + _1437;
    precise float _1451 = _1446 + _1443;
    precise float _1452 = _1448 + _1403;
    precise float _1458 = uintBitsToFloat(ssbo_11_1.data[11u + buf10_dword_off]) * _330;
    precise float _1459 = _1458 + uintBitsToFloat(ssbo_11_1.data[15u + buf10_dword_off]);
    precise float _1461 = uintBitsToFloat(ssbo_11_1.data[8u + buf10_dword_off]) * _330;
    precise float _1462 = _1461 + uintBitsToFloat(ssbo_11_1.data[12u + buf10_dword_off]);
    precise float _1464 = uintBitsToFloat(ssbo_11_1.data[9u + buf10_dword_off]) * _330;
    precise float _1465 = _1464 + uintBitsToFloat(ssbo_11_1.data[13u + buf10_dword_off]);
    precise float _1467 = uintBitsToFloat(ssbo_11_1.data[10u + buf10_dword_off]) * _330;
    precise float _1468 = _1467 + uintBitsToFloat(ssbo_11_1.data[14u + buf10_dword_off]);
    precise float _1470 = uintBitsToFloat(ssbo_11_1.data[4u + buf10_dword_off]) * _328;
    precise float _1471 = _1470 + _1462;
    precise float _1473 = uintBitsToFloat(ssbo_11_1.data[5u + buf10_dword_off]) * _328;
    precise float _1474 = _1473 + _1465;
    precise float _1476 = uintBitsToFloat(ssbo_11_1.data[6u + buf10_dword_off]) * _328;
    precise float _1477 = _1476 + _1468;
    precise float _1479 = uintBitsToFloat(ssbo_11_1.data[7u + buf10_dword_off]) * _328;
    precise float _1480 = _1479 + _1459;
    precise float _1482 = uintBitsToFloat(ssbo_11_1.data[0u + buf10_dword_off]) * _326;
    precise float _1483 = _1482 + _1471;
    precise float _1485 = uintBitsToFloat(ssbo_11_1.data[1u + buf10_dword_off]) * _326;
    precise float _1486 = _1485 + _1474;
    precise float _1488 = uintBitsToFloat(ssbo_11_1.data[2u + buf10_dword_off]) * _326;
    precise float _1489 = _1488 + _1477;
    precise float _1491 = uintBitsToFloat(ssbo_11_1.data[3u + buf10_dword_off]) * _326;
    precise float _1492 = _1491 + _1480;
    gl_Position.x = _1483;
    gl_Position.y = _1486;
    gl_Position.z = _1489;
    gl_Position.w = _1492;
    float _1497 = 1.0 / _1492;
    precise float _1498 = _1483 * _1497;
    precise float _1499 = _1486 * _1497;
    precise float _1503 = _1498 * uintBitsToFloat(ssbo_11_1.data[36u + buf10_dword_off]);
    precise float _1504 = _1503 + uintBitsToFloat(ssbo_11_1.data[38u + buf10_dword_off]);
    precise float _1506 = _1499 * uintBitsToFloat(ssbo_11_1.data[37u + buf10_dword_off]);
    precise float _1507 = _1506 + uintBitsToFloat(ssbo_11_1.data[39u + buf10_dword_off]);
    precise float _1509 = uintBitsToFloat(ssbo_11_1.data[46u + buf10_dword_off]) * _1504;
    precise float _1511 = uintBitsToFloat(ssbo_11_1.data[47u + buf10_dword_off]) * _1507;
    precise float _1516 = 0.00390625 * float(255u & ssbo_4_1.data[((_233 * 24u) + 11u) + buf3_dword_off]);
    precise float _1519 = uintBitsToFloat(_1270.z) * _222.x;
    precise float _1520 = _1519 + uintBitsToFloat(_1270.x);
    precise float _1523 = uintBitsToFloat(_1270.w) * _222.y;
    precise float _1524 = _1523 + uintBitsToFloat(_1270.y);
    out_attr6.x = _1445;
    out_attr6.y = _1447;
    out_attr6.z = _1449;
    out_attr6.w = 0.0;
    out_attr5.x = _1450;
    out_attr5.y = _1451;
    out_attr5.z = _1452;
    out_attr5.w = uintBitsToFloat(_1248);
    out_attr4.x = uintBitsToFloat(_1286.x);
    out_attr4.y = uintBitsToFloat(_1286.y);
    out_attr4.z = uintBitsToFloat(_1286.z);
    out_attr4.w = 0.0;
    out_attr3.x = _1509;
    out_attr3.y = _1511;
    out_attr3.z = _1516;
    out_attr3.w = 0.0;
    out_attr2.x = uintBitsToFloat(_1305.x);
    out_attr2.y = uintBitsToFloat(_1305.y);
    out_attr2.z = uintBitsToFloat(_1305.z);
    out_attr2.w = uintBitsToFloat(_1305.w);
    out_attr1.x = _1520;
    out_attr1.y = _1524;
    out_attr1.z = _222.z;
    out_attr1.w = 0.0;
    out_attr0.x = _1321;
    out_attr0.y = _1325;
    out_attr0.z = _1333;
    out_attr0.w = 0.0;
}

