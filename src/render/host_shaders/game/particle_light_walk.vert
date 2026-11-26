// SPDX-FileCopyrightText: Copyright 2026 InfamousSecondSon-PC
// SPDX-License-Identifier: GPL-2.0-or-later

// Replacement for the game's particle vertex shader 0xbbd2d927 (smoke, fog and rain quads),
// translated from its SPIR-V with native particle indexing and a cached walk through the light-probe
// tetrahedra. Nearby vertices can reuse an interior tetrahedron after checking that it contains
// their position. On a miss, use the game's starting tetrahedron and its full traversal limit.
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
// Particle hints use the final 4 MiB of the 16 MiB patch scratch. Debris uses the first 8 MiB.
layout(buffer_reference, std430, buffer_reference_align = 4) buffer WarmCache { uint entries[]; };
const uint64_t kWarmAddr = 0x5CA7C4EDC0DE0001ul;

struct frexp_result_f32
{
    float _m0;
    int _m1;
};

uint _154;
uint _155;
uint _156;
uint _157;
uint _158;
uint _159;
uint _160;

layout(set = 0, binding = 13, std430) readonly buffer ssbo_5
{
    uint data[];
} ssbo_5_1;

layout(set = 0, binding = 14, std430) readonly buffer ssbo_6
{
    uint data[];
} ssbo_6_1;

layout(set = 0, binding = 15, std430) readonly buffer ssbo_7
{
    uint data[];
} ssbo_7_1;

layout(set = 0, binding = 16, std430) readonly buffer ssbo_8
{
    uint data[];
} ssbo_8_1;

layout(set = 0, binding = 17, std430) readonly buffer ssbo_9
{
    uint data[];
} ssbo_9_1;

layout(set = 0, binding = 18, std430) readonly buffer ssbo_10
{
    uint data[];
} ssbo_10_1;

layout(set = 0, binding = 19, std430) readonly buffer ssbo_11
{
    uint data[];
} ssbo_11_1;

layout(set = 0, binding = 20, std430) readonly buffer ssbo_12
{
    uint data[];
} ssbo_12_1;

layout(set = 0, binding = 21, std430) readonly buffer ssbo_13
{
    uint data[];
} ssbo_13_1;

layout(set = 0, binding = 21, std430) readonly buffer ssbo_13_2
{
    float data[];
} ssbo_13_3;

layout(set = 0, binding = 21, std430) readonly buffer ssbo_13_4
{
    uint16_t data[];
} ssbo_13_5;

layout(set = 0, binding = 21, std430) readonly buffer ssbo_13_6
{
    uint8_t data[];
} ssbo_13_7;

layout(set = 0, binding = 22, std430) readonly buffer ssbo_14
{
    uint data[];
} ssbo_14_1;

layout(set = 0, binding = 23, std430) readonly buffer ssbo_15
{
    uint data[];
} ssbo_15_1;

layout(set = 0, binding = 24, std430) readonly buffer ssbo_16
{
    uint data[];
} ssbo_16_1;

layout(set = 0, binding = 25, std430) readonly buffer ssbo_17
{
    uint data[];
} ssbo_17_1;

layout(set = 0, binding = 25, std430) readonly buffer ssbo_17_2
{
    float data[];
} ssbo_17_3;

layout(set = 0, binding = 25, std430) readonly buffer ssbo_17_4
{
    uint16_t data[];
} ssbo_17_5;

layout(set = 0, binding = 25, std430) readonly buffer ssbo_17_6
{
    uint8_t data[];
} ssbo_17_7;

layout(set = 0, binding = 26, std430) readonly buffer ssbo_18
{
    uint data[];
} ssbo_18_1;

layout(set = 0, binding = 26, std430) readonly buffer ssbo_18_2
{
    float data[];
} ssbo_18_3;

layout(set = 0, binding = 26, std430) readonly buffer ssbo_18_4
{
    uint16_t data[];
} ssbo_18_5;

layout(set = 0, binding = 26, std430) readonly buffer ssbo_18_6
{
    uint8_t data[];
} ssbo_18_7;

layout(set = 0, binding = 27, std430) readonly buffer ssbo_19
{
    uint data[];
} ssbo_19_1;

layout(set = 0, binding = 28, std430) readonly buffer ssbo_20
{
    uint data[];
} ssbo_20_1;

layout(set = 0, binding = 29, std430) readonly buffer ssbo_21
{
    uint data[];
} ssbo_21_1;

layout(set = 0, binding = 30, std430) readonly buffer ssbo_22
{
    uint data[];
} ssbo_22_1;

layout(set = 0, binding = 31, std430) readonly buffer clip_planes
{
    float data[];
} clip_planes_1;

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

layout(set = 0, binding = 32) uniform texture2DArray vs_img0;
layout(set = 0, binding = 33) uniform texture2D vs_img1;
layout(set = 0, binding = 34) uniform sampler vs_samp0;

layout(location = 0) out vec4 out_attr0;
layout(location = 1) out vec4 out_attr1;
layout(location = 2) out vec4 out_attr2;
layout(location = 3) out vec4 out_attr3;
layout(location = 4) out vec4 out_attr4;
layout(location = 5) out vec4 out_attr5;
layout(location = 6) out vec4 out_attr6;
layout(location = 7) out vec4 out_attr7;
layout(location = 8) out vec4 out_attr8;
layout(location = 9) out vec4 out_attr9;

void main()
{
    uint buf4_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(0u), int(8u)) >> 2u;
    uint buf7_dword_off = bitfieldExtract(push_data.buf_offsets0.y, int(24u), int(8u)) >> 2u;
    uint buf8_dword_off = bitfieldExtract(push_data.buf_offsets0.z, int(0u), int(8u)) >> 2u;
    uint buf9_dword_off = bitfieldExtract(push_data.buf_offsets0.z, int(8u), int(8u)) >> 2u;
    uint buf10_dword_off = bitfieldExtract(push_data.buf_offsets0.z, int(16u), int(8u)) >> 2u;
    uint buf11_dword_off = bitfieldExtract(push_data.buf_offsets0.z, int(24u), int(8u)) >> 2u;
    uint buf12_off = bitfieldExtract(push_data.buf_offsets0.w, int(0u), int(8u));
    uint buf12_dword_off = buf12_off >> 2u;
    uint buf13_dword_off = bitfieldExtract(push_data.buf_offsets0.w, int(8u), int(8u)) >> 2u;
    uint buf14_dword_off = bitfieldExtract(push_data.buf_offsets0.w, int(16u), int(8u)) >> 2u;
    uint buf15_dword_off = bitfieldExtract(push_data.buf_offsets0.w, int(24u), int(8u)) >> 2u;
    uint buf16_off = bitfieldExtract(push_data.buf_offsets1.x, int(0u), int(8u));
    uint buf16_dword_off = buf16_off >> 2u;
    uint buf17_off = bitfieldExtract(push_data.buf_offsets1.x, int(8u), int(8u));
    uint buf17_dword_off = buf17_off >> 2u;
    uint buf18_dword_off = bitfieldExtract(push_data.buf_offsets1.x, int(16u), int(8u)) >> 2u;
    uint buf19_dword_off = bitfieldExtract(push_data.buf_offsets1.x, int(24u), int(8u)) >> 2u;
    uint buf20_dword_off = bitfieldExtract(push_data.buf_offsets1.y, int(0u), int(8u)) >> 2u;
    uint buf21_dword_off = bitfieldExtract(push_data.buf_offsets1.y, int(8u), int(8u)) >> 2u;
    // Split the vertex ID into the particle and its local mesh vertex. The guest
    // reciprocal sequence converts 2^32 to uint for one-vertex particles.
    const uint verticesPerParticle = ssbo_5_1.data[11u + buf4_dword_off];
    if (verticesPerParticle == 0u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }
    const uint vertex = uint(gl_VertexIndex);
    const uint particle = vertex / verticesPerParticle;
    const uint localVertex = vertex - particle * verticesPerParticle;
    uint _296 = particle * 2u + 1u + (bitfieldExtract(push_data.buf_offsets0.y, 8, 8) >> 2u);
    uint _301 = localVertex + (bitfieldExtract(push_data.buf_offsets0.y, 16, 8) >> 2u);
    uint _306 = ((ssbo_6_1.data[_296] * 24u) + 8u) + buf7_dword_off;
    uvec4 _318 = uvec4(ssbo_8_1.data[_306], ssbo_8_1.data[_306 + 1u], ssbo_8_1.data[_306 + 2u], ssbo_8_1.data[_306 + 3u]);
    uint _321 = (ssbo_6_1.data[_296] * 24u) + buf7_dword_off;
    uvec4 _333 = uvec4(ssbo_8_1.data[_321], ssbo_8_1.data[_321 + 1u], ssbo_8_1.data[_321 + 2u], ssbo_8_1.data[_321 + 3u]);
    uint _334 = _333.z;
    uint _337 = ((ssbo_6_1.data[_296] * 24u) + 4u) + buf7_dword_off;
    uvec4 _349 = uvec4(ssbo_8_1.data[_337], ssbo_8_1.data[_337 + 1u], ssbo_8_1.data[_337 + 2u], ssbo_8_1.data[_337 + 3u]);
    uint _350 = _349.x;
    uint _351 = _349.y;
    uint _352 = _349.z;
    uint _353 = _349.w;
    uint _357 = ((ssbo_6_1.data[_296] * 24u) + 12u) + buf7_dword_off;
    uvec4 _369 = uvec4(ssbo_8_1.data[_357], ssbo_8_1.data[_357 + 1u], ssbo_8_1.data[_357 + 2u], ssbo_8_1.data[_357 + 3u]);
    uint _372 = ((ssbo_6_1.data[_296] * 24u) + 16u) + buf7_dword_off;
    uvec4 _384 = uvec4(ssbo_8_1.data[_372], ssbo_8_1.data[_372 + 1u], ssbo_8_1.data[_372 + 2u], ssbo_8_1.data[_372 + 3u]);
    uint _388 = ((ssbo_6_1.data[_296] * 24u) + 20u) + buf7_dword_off;
    uvec4 _400 = uvec4(ssbo_8_1.data[_388], ssbo_8_1.data[_388 + 1u], ssbo_8_1.data[_388 + 2u], ssbo_8_1.data[_388 + 3u]);
    uint _403 = (ssbo_7_1.data[_301] * 12u) + buf8_dword_off;
    uvec2 _409 = uvec2(ssbo_9_1.data[_403], ssbo_9_1.data[_403 + 1u]);
    uint _410 = _409.x;
    uint _414 = ((ssbo_7_1.data[_301] * 12u) + 8u) + buf8_dword_off;
    uvec2 _420 = uvec2(ssbo_9_1.data[_414], ssbo_9_1.data[_414 + 1u]);
    uint _424 = _318.w >> 16u;
    bool _432 = 0u != ssbo_10_1.data[((_424 * 13u) + 10u) + buf9_dword_off];
    uint _553;
    uint _554;
    uint _555;
    uint _556;
    uvec4 _557;
    uint _558;
    uint _559;
    uint _560;
    uvec4 _561;
    uint _562;
    uvec4 _563;
    uint _564;
    uvec4 _565;
    uint _566;
    uvec4 _567;
    if (_432)
    {
        uint _524;
        uint _525;
        uint _526;
        uint _527;
        uvec4 _528;
        uvec4 _529;
        uvec4 _530;
        uvec4 _531;
        uvec4 _532;
        if (_432 && (int(2u) <= int(ssbo_7_1.data[_301])))
        {
            uint _435 = (_353 * 24u) + buf7_dword_off;
            uvec4 _447 = uvec4(ssbo_8_1.data[_435], ssbo_8_1.data[_435 + 1u], ssbo_8_1.data[_435 + 2u], ssbo_8_1.data[_435 + 3u]);
            uint _451 = ((_353 * 24u) + 8u) + buf7_dword_off;
            uint _466 = ((_353 * 24u) + 20u) + buf7_dword_off;
            uint _481 = ((_353 * 24u) + 4u) + buf7_dword_off;
            uvec3 _490 = uvec3(ssbo_8_1.data[_481], ssbo_8_1.data[_481 + 1u], ssbo_8_1.data[_481 + 2u]);
            uint _496 = ((_353 * 24u) + 16u) + buf7_dword_off;
            uint _511 = ((_353 * 24u) + 12u) + buf7_dword_off;
            _524 = _447.z;
            _525 = _490.x;
            _526 = _490.y;
            _527 = _490.z;
            _528 = _447;
            _529 = uvec4(ssbo_8_1.data[_451], ssbo_8_1.data[_451 + 1u], ssbo_8_1.data[_451 + 2u], ssbo_8_1.data[_451 + 3u]);
            _530 = uvec4(ssbo_8_1.data[_466], ssbo_8_1.data[_466 + 1u], ssbo_8_1.data[_466 + 2u], ssbo_8_1.data[_466 + 3u]);
            _531 = uvec4(ssbo_8_1.data[_511], ssbo_8_1.data[_511 + 1u], ssbo_8_1.data[_511 + 2u], ssbo_8_1.data[_511 + 3u]);
            _532 = uvec4(ssbo_8_1.data[_496], ssbo_8_1.data[_496 + 1u], ssbo_8_1.data[_496 + 2u], ssbo_8_1.data[_496 + 3u]);
        }
        else
        {
            _524 = _334;
            _525 = _350;
            _526 = _351;
            _527 = _352;
            _528 = _333;
            _529 = _318;
            _530 = _400;
            _531 = _369;
            _532 = _384;
        }
        float _537 = uintBitsToFloat(_410);
        precise float _540 = _537 * uintBitsToFloat(_525);
        precise float _541 = _540 + uintBitsToFloat(_528.x);
        precise float _545 = _537 * uintBitsToFloat(_526);
        precise float _546 = _545 + uintBitsToFloat(_528.y);
        precise float _550 = _537 * uintBitsToFloat(_527);
        precise float _551 = _550 + uintBitsToFloat(_528.z);
        _553 = _524;
        _554 = _525;
        _555 = _526;
        _556 = _527;
        _557 = _528;
        _558 = floatBitsToUint(_551);
        _559 = floatBitsToUint(_546);
        _560 = floatBitsToUint(_541);
        _561 = _529;
        _562 = 0u;
        _563 = _530;
        _564 = 1065353216u;
        _565 = _531;
        _566 = _530.x;
        _567 = _532;
    }
    else
    {
        _553 = _334;
        _554 = _350;
        _555 = _351;
        _556 = _352;
        _557 = _333;
        _558 = _157;
        _559 = _158;
        _560 = _159;
        _561 = _318;
        _562 = _400.x;
        _563 = _400;
        _564 = _160;
        _565 = _369;
        _566 = _420.y;
        _567 = _384;
    }
    uint _619;
    uint _620;
    uint _621;
    uint _622;
    uint _623;
    if (!_432)
    {
        float _589 = uintBitsToFloat(_410);
        precise float _591 = uintBitsToFloat(_554) * _589;
        precise float _592 = _591 + uintBitsToFloat(_557.x);
        precise float _596 = uintBitsToFloat(_555) * _589;
        precise float _597 = _596 + uintBitsToFloat(_557.y);
        precise float _600 = uintBitsToFloat(_556) * _589;
        precise float _601 = _600 + uintBitsToFloat(_557.z);
        float _604 = uintBitsToFloat(_409.y);
        precise float _605 = uintBitsToFloat(_561.y) * _604;
        precise float _606 = _605 + _597;
        precise float _609 = uintBitsToFloat(_561.z) * _604;
        precise float _610 = _609 + _601;
        precise float _613 = 1.525902189314365386962890625e-05 * float(int(_353));
        precise float _616 = _604 * uintBitsToFloat(_561.x);
        precise float _617 = _616 + _592;
        _619 = floatBitsToUint(_610);
        _620 = floatBitsToUint(_606);
        _621 = floatBitsToUint(_617);
        _622 = floatBitsToUint(_601);
        _623 = floatBitsToUint(_613);
    }
    else
    {
        _619 = _558;
        _620 = _559;
        _621 = _560;
        _622 = _553;
        _623 = _564;
    }
    uint _625 = _557.w >> 19u;
    uint _627 = (_625 * 2u) + buf10_dword_off;
    bool _631 = 65535u > ssbo_11_1.data[_627];
    uint _1518;
    uint _1519;
    uint _1520;
    uint _1521;
    uint _1522;
    // An empty volume has no valid probe weights to interpolate.
    if (_631 && ssbo_12_1.data[ssbo_11_1.data[_627 + 1u] * 20u + 19u + buf11_dword_off] != 0u)
    {
        uint _634 = ((_625 * 2u) + 1u) + buf10_dword_off;
        uint _639 = ((ssbo_11_1.data[_634] * 20u) + 8u) + buf11_dword_off;
        uvec3 _648 = uvec3(ssbo_12_1.data[_639], ssbo_12_1.data[_639 + 1u], ssbo_12_1.data[_639 + 2u]);
        uint _654 = ((ssbo_11_1.data[_634] * 20u) + 12u) + buf11_dword_off;
        uvec3 _663 = uvec3(ssbo_12_1.data[_654], ssbo_12_1.data[_654 + 1u], ssbo_12_1.data[_654 + 2u]);
        uint _669 = ((ssbo_11_1.data[_634] * 20u) + 4u) + buf11_dword_off;
        uvec3 _678 = uvec3(ssbo_12_1.data[_669], ssbo_12_1.data[_669 + 1u], ssbo_12_1.data[_669 + 2u]);
        uint _683 = (ssbo_11_1.data[_634] * 20u) + buf11_dword_off;
        uvec3 _692 = uvec3(ssbo_12_1.data[_683], ssbo_12_1.data[_683 + 1u], ssbo_12_1.data[_683 + 2u]);
        uint _693 = _692.x;
        uint _694 = _692.y;
        uint _695 = _692.z;
        uint _698 = ((ssbo_11_1.data[_634] * 20u) + 16u) + buf11_dword_off;
        uint _704 = ((ssbo_11_1.data[_634] * 20u) + 18u) + buf11_dword_off;
        uvec2 _710 = uvec2(ssbo_12_1.data[_704], ssbo_12_1.data[_704 + 1u]);
        uint _711 = _710.x;
        uint _712 = _710.y;
        float _713 = uintBitsToFloat(_619);
        precise float _716 = _713 * uintBitsToFloat(_648.x);
        precise float _717 = _716 + uintBitsToFloat(_663.x);
        precise float _720 = uintBitsToFloat(_648.y) * _713;
        precise float _721 = _720 + uintBitsToFloat(_663.y);
        precise float _724 = uintBitsToFloat(_648.z) * _713;
        precise float _725 = _724 + uintBitsToFloat(_663.z);
        float _726 = uintBitsToFloat(_620);
        precise float _728 = _726 * uintBitsToFloat(_678.x);
        precise float _729 = _728 + _717;
        uint _730 = floatBitsToUint(_729);
        precise float _732 = uintBitsToFloat(_678.y) * _726;
        precise float _733 = _732 + _721;
        precise float _735 = uintBitsToFloat(_678.z) * _726;
        precise float _736 = _735 + _725;
        float _738 = uintBitsToFloat(_621);
        precise float _739 = uintBitsToFloat(_693) * _738;
        precise float _740 = _739 + _729;
        precise float _742 = _738 * uintBitsToFloat(_694);
        precise float _743 = _742 + _733;
        precise float _745 = _738 * uintBitsToFloat(_695);
        precise float _746 = _745 + _736;
        uint _792;
        uint _794;
        uint _796;
        uint _798;
        bool _1133;
        uint _1190;
        uint _1117;
        uint _1118;
        uint _1119;
        uint _1120;
        uint _1121;
        uint _1189;
        uint _1191;
        uint _1192;
        uint _1193;
        uint _1194;
        uint _1195;
        uint _1196;
        uint _1197;
        uint _1198;
        uint _1199;
        uint _747 = 0u;
        bool _748 = _631;
        uint _749 = ssbo_11_1.data[_627];
        const uint seed = _749;
        const uint volume = ssbo_11_1.data[_634];
        const uint baseTet = ssbo_12_1.data[_698];
        const uvec3 cell = uvec3(ivec3(floor(vec3(_740, _743, _746) / 64.0)));
        const uint hash = cell.x * 73856093u ^ cell.y * 19349663u ^ cell.z * 83492791u ^
                          volume * 2654435769u;
        const uint slot = 3u * 1048576u + (hash & 0xfffffu);
        const uint tag = ((hash >> 16u) ^ (seed * 40503u)) << 16u;
        WarmCache cache = WarmCache(kWarmAddr);
        const uint hint = atomicAdd(cache.entries[slot], 0u);
        const uint candidate = hint & 0xffffu;
        // A hint may be stale or uninitialized. Check both buffers before dereferencing it.
        const uint indexWords = uint(ssbo_13_1.data.length());
        const uint planeWords = uint(ssbo_14_1.data.length());
        const uint capacity = min((indexWords - min(indexWords, buf12_dword_off)) / 16u,
                                  (planeWords - min(planeWords, buf13_dword_off)) / 16u);
        bool testingHint = (hint & 0xffff0000u) == tag && candidate != seed &&
                           candidate < min(_712, 65535u) && baseTet < capacity &&
                           candidate < capacity - baseTet;
        if (testingHint) {
            _749 = candidate;
        }
        // Walking from a cached tetrahedron. A cached start that doesn't contain the vertex is
        // a neighbour of the one that does, so the walk goes on from there rather than from the
        // seed (11-22 night counters: a third of cached starts missed, and restarting from the
        // seed made them the longest walks). Linear interpolation is continuous across shared
        // faces, so ending one face over gives the same light. Only a boundary tetrahedron,
        // whose extrapolation depends on the way in, still sends the walk back to the seed.
        bool fromHint = testingHint;
        uint _750;
        uint _751;
        uint _752 = _730;
        uint _753;
        uint _754 = _693;
        uint _755 = _694;
        uint _756 = _695;
        uint _757 = _622;
        uint _758 = 0u;
        const uint diagCtrl = cache.entries[2097152u + 8u]; // DIAG: 2 = old restart from seed
        uint diagRejects = 0u;
        for (;;)
        {
            bool _762 = _748 && _747 < _712;
            if (!_762)
            {
                _1191 = _750;
                _1192 = _751;
                _1193 = _752;
                _1194 = _753;
                _1195 = _754;
                _1196 = _755;
                _1197 = _756;
                _1198 = _757;
                _1199 = _758;
                break;
            }
            else
            {
                uint _764 = baseTet + _749;
                uint _766 = (_764 * 16u) + buf12_dword_off;
                uvec2 _772 = uvec2(ssbo_13_1.data[_766], ssbo_13_1.data[_766 + 1u]);
                uint _773 = _772.y;
                uint _778 = _772.x;
                vec4 _788 = vec4(vec4(uintBitsToFloat(uvec2(bitfieldExtract(_778, int(0u), int(16u)), bitfieldExtract(_778, int(16u), int(16u)))), uintBitsToFloat(uvec2(bitfieldExtract(_773, int(0u), int(16u)), bitfieldExtract(_773, int(16u), int(16u))))));
                vec4 _790 = vec4(_788.x, _788.y, _788.z, _788.w);
                _792 = floatBitsToUint(_790.x);
                _794 = floatBitsToUint(_790.y);
                _796 = floatBitsToUint(_790.z);
                _798 = floatBitsToUint(_790.w);
                uint _800 = (_764 * 16u) + buf13_dword_off;
                uvec4 _812 = uvec4(ssbo_14_1.data[_800], ssbo_14_1.data[_800 + 1u], ssbo_14_1.data[_800 + 2u], ssbo_14_1.data[_800 + 3u]);
                uint _813 = _812.x;
                uint _814 = _812.y;
                uint _815 = _812.z;
                uint _816 = _812.w;
                uint _819 = ((_764 * 16u) + 4u) + buf13_dword_off;
                uvec4 _831 = uvec4(ssbo_14_1.data[_819], ssbo_14_1.data[_819 + 1u], ssbo_14_1.data[_819 + 2u], ssbo_14_1.data[_819 + 3u]);
                uint _832 = _831.x;
                uint _833 = _831.y;
                uint _834 = _831.z;
                uint _835 = _831.w;
                uint _838 = ((_764 * 16u) + 8u) + buf13_dword_off;
                uvec4 _850 = uvec4(ssbo_14_1.data[_838], ssbo_14_1.data[_838 + 1u], ssbo_14_1.data[_838 + 2u], ssbo_14_1.data[_838 + 3u]);
                uint _851 = _850.x;
                uint _852 = _850.y;
                uint _853 = _850.z;
                // Boundary tetrahedra use a different extrapolation rule. Select them only by
                // following the original path from the seed.
                if (fromHint && _798 == 65535u) {
                    fromHint = false;
                    testingHint = false;
                    _749 = seed;
                    continue;
                }
                bool _856 = _762 && (65535u != _798);
                uint _898;
                uint _899;
                uint _900;
                uint _901;
                uint _902;
                uint _903;
                if (_856)
                {
                    precise float _859 = uintBitsToFloat(_813) * _740;
                    precise float _860 = _859 + uintBitsToFloat(_816);
                    precise float _863 = _740 * uintBitsToFloat(_832);
                    precise float _864 = _863 + uintBitsToFloat(_835);
                    precise float _866 = uintBitsToFloat(_833) * _743;
                    precise float _867 = _866 + _864;
                    precise float _869 = _743 * uintBitsToFloat(_814);
                    precise float _870 = _869 + _860;
                    precise float _873 = uintBitsToFloat(_851) * _740;
                    precise float _874 = _873 + uintBitsToFloat(_850.w);
                    precise float _876 = uintBitsToFloat(_815) * _746;
                    precise float _877 = _876 + _870;
                    precise float _880 = _746 * uintBitsToFloat(_834);
                    precise float _881 = _880 + _867;
                    precise float _884 = _743 * uintBitsToFloat(_852);
                    precise float _885 = _884 + _874;
                    precise float _889 = (-_877) + (-_881);
                    precise float _891 = uintBitsToFloat(_853) * _746;
                    precise float _892 = _891 + _885;
                    precise float _894 = _889 - _892;
                    precise float _896 = 1.0 + _894;
                    _898 = floatBitsToUint(_894);
                    _899 = floatBitsToUint(_885);
                    _900 = floatBitsToUint(_877);
                    _901 = floatBitsToUint(_881);
                    _902 = floatBitsToUint(_896);
                    _903 = floatBitsToUint(_892);
                }
                else
                {
                    _898 = _813;
                    _899 = _814;
                    _900 = _835;
                    _901 = _751;
                    _902 = _750;
                    _903 = _753;
                }
                bool _905 = _762 && (!_856);
                if (_905)
                {
                    precise float _907 = uintBitsToFloat(_898) * _740;
                    precise float _909 = uintBitsToFloat(_899) * _743;
                    precise float _910 = _909 + _907;
                    precise float _912 = _746 * uintBitsToFloat(_815);
                    precise float _913 = _912 + _910;
                    float _914 = uintBitsToFloat(_816);
                    precise float _915 = _913 - _914;
                    uint _1113;
                    uint _1114;
                    uint _1115;
                    uint _1116;
                    if (_905 && (_913 >= _914))
                    {
                        precise float _921 = _915 * uintBitsToFloat(_851);
                        precise float _922 = _921 + uintBitsToFloat(_852);
                        uint _923 = _711 + _792;
                        uint _924 = _711 + _796;
                        precise float _926 = _922 * _915;
                        precise float _927 = _926 + uintBitsToFloat(_853);
                        uint _928 = _711 + _794;
                        precise float _930 = uintBitsToFloat(_832) * _915;
                        precise float _932 = uintBitsToFloat(_834) * _915;
                        precise float _934 = uintBitsToFloat(_833) * _915;
                        float _935 = 1.0 / _927;
                        uint _937 = (_923 * 3u) + buf14_dword_off;
                        uvec3 _946 = uvec3(ssbo_15_1.data[_937], ssbo_15_1.data[_937 + 1u], ssbo_15_1.data[_937 + 2u]);
                        uint _951 = (_924 * 3u) + buf14_dword_off;
                        uvec3 _960 = uvec3(ssbo_15_1.data[_951], ssbo_15_1.data[_951 + 1u], ssbo_15_1.data[_951 + 2u]);
                        uint _965 = (_928 * 3u) + buf14_dword_off;
                        uvec3 _974 = uvec3(ssbo_15_1.data[_965], ssbo_15_1.data[_965 + 1u], ssbo_15_1.data[_965 + 2u]);
                        uint _979 = (_923 * 3u) + buf15_dword_off;
                        uvec3 _988 = uvec3(ssbo_16_1.data[_979], ssbo_16_1.data[_979 + 1u], ssbo_16_1.data[_979 + 2u]);
                        uint _993 = (_924 * 3u) + buf15_dword_off;
                        uvec3 _1002 = uvec3(ssbo_16_1.data[_993], ssbo_16_1.data[_993 + 1u], ssbo_16_1.data[_993 + 2u]);
                        uint _1007 = (_928 * 3u) + buf15_dword_off;
                        uvec3 _1016 = uvec3(ssbo_16_1.data[_1007], ssbo_16_1.data[_1007 + 1u], ssbo_16_1.data[_1007 + 2u]);
                        precise float _1022 = uintBitsToFloat(_988.y) * _930;
                        precise float _1023 = _1022 + uintBitsToFloat(_946.y);
                        precise float _1026 = uintBitsToFloat(_988.z) * _930;
                        precise float _1027 = _1026 + uintBitsToFloat(_946.z);
                        precise float _1030 = uintBitsToFloat(_1002.z) * _932;
                        precise float _1031 = _1030 + uintBitsToFloat(_960.z);
                        precise float _1032 = _743 - _1023;
                        precise float _1033 = _1031 - _1027;
                        precise float _1036 = uintBitsToFloat(_1002.y) * _932;
                        precise float _1037 = _1036 + uintBitsToFloat(_960.y);
                        precise float _1040 = uintBitsToFloat(_988.x) * _930;
                        precise float _1041 = _1040 + uintBitsToFloat(_946.x);
                        precise float _1044 = uintBitsToFloat(_1016.y) * _934;
                        precise float _1045 = _1044 + uintBitsToFloat(_974.y);
                        precise float _1048 = _932 * uintBitsToFloat(_1002.x);
                        precise float _1049 = _1048 + uintBitsToFloat(_960.x);
                        precise float _1050 = _1033 * _1032;
                        precise float _1051 = _746 - _1027;
                        precise float _1052 = _1037 - _1023;
                        precise float _1053 = _1049 - _1041;
                        precise float _1054 = _1045 - _1023;
                        precise float _1057 = uintBitsToFloat(_1016.z) * _934;
                        precise float _1058 = _1057 + uintBitsToFloat(_974.z);
                        precise float _1059 = _1053 * _1051;
                        precise float _1060 = _740 - _1041;
                        precise float _1061 = _1054 * _1051;
                        precise float _1062 = _1058 - _1027;
                        precise float _1064 = _1051 * (-_1052);
                        precise float _1065 = _1064 + _1050;
                        precise float _1068 = _934 * uintBitsToFloat(_1016.x);
                        precise float _1069 = _1068 + uintBitsToFloat(_974.x);
                        float _1070 = uintBitsToFloat(_898);
                        precise float _1071 = _1070 * _1065;
                        precise float _1072 = _1052 * _1060;
                        precise float _1073 = _1069 - _1041;
                        precise float _1075 = _1060 * (-_1033);
                        precise float _1076 = _1075 + _1059;
                        precise float _1078 = _1032 * (-_1062);
                        precise float _1079 = _1078 + _1061;
                        precise float _1080 = _1062 * _1060;
                        precise float _1081 = _1070 * _1079;
                        float _1082 = uintBitsToFloat(_899);
                        precise float _1083 = _1076 * _1082;
                        precise float _1084 = _1083 + _1071;
                        precise float _1086 = _1032 * (-_1053);
                        precise float _1087 = _1086 + _1072;
                        precise float _1089 = _1051 * (-_1073);
                        precise float _1090 = _1089 + _1080;
                        precise float _1091 = _1073 * _1032;
                        precise float _1092 = _1082 * _1090;
                        precise float _1093 = _1092 + _1081;
                        float _1094 = uintBitsToFloat(_815);
                        precise float _1095 = _1087 * _1094;
                        precise float _1096 = _1095 + _1084;
                        precise float _1098 = _1060 * (-_1054);
                        precise float _1099 = _1098 + _1091;
                        precise float _1101 = (-_935) * _1096;
                        precise float _1102 = _1101 + 1.0;
                        precise float _1103 = _1099 * _1094;
                        precise float _1104 = _1103 + _1093;
                        precise float _1105 = _935 * _1096;
                        precise float _1107 = _935 * _1104;
                        precise float _1110 = _1104 * (-_935);
                        precise float _1111 = _1110 + _1102;
                        _1113 = floatBitsToUint(_1111);
                        _1114 = floatBitsToUint(_1105);
                        _1115 = 0u;
                        _1116 = floatBitsToUint(_1107);
                    }
                    else
                    {
                        _1113 = 1065353216u;
                        _1114 = 1065353216u;
                        _1115 = 3221225472u;
                        _1116 = 1065353216u;
                    }
                    _1117 = _1113;
                    _1118 = _1114;
                    _1119 = _1115;
                    _1120 = _1116;
                    _1121 = floatBitsToUint(_915);
                }
                else
                {
                    _1117 = _900;
                    _1118 = _901;
                    _1119 = _902;
                    _1120 = _903;
                    _1121 = _758;
                }
                const vec4 weights = uintBitsToFloat(uvec4(_1117, _1118, _1119, _1120));
                // At a shared face the original walk accepts a small negative weight. Preserve
                // its choice there instead of letting the most recent cache writer decide.
                const bool interior = _798 != 65535u &&
                                      all(greaterThan(weights, vec4(0.01))) &&
                                      all(lessThan(weights, vec4(1.0)));
                if (testingHint && !interior) {
                    diagRejects++;
                    testingHint = false;
                    if (diagCtrl == 2u) {
                        fromHint = false;
                        _749 = seed;
                        continue;
                    }
                }
                if (!testingHint && interior && _749 != seed && _749 < min(_712, 65535u)) {
                    atomicExchange(cache.entries[slot], tag | _749);
                }
                _1133 = _762 && (!((-0.00999999977648258209228515625) <= min(uintBitsToFloat(_1119), min(min(uintBitsToFloat(_1117), uintBitsToFloat(_1118)), uintBitsToFloat(_1120)))));
                if (!_1133)
                {
                    _1191 = _1119;
                    _1192 = _1118;
                    _1193 = _1117;
                    _1194 = _1120;
                    _1195 = _792;
                    _1196 = _794;
                    _1197 = _796;
                    _1198 = _798;
                    _1199 = _1121;
                    break;
                }
                else
                {
                    float _1135 = uintBitsToFloat(_1119);
                    float _1136 = uintBitsToFloat(_1118);
                    float _1137 = uintBitsToFloat(_1120);
                    uint _1146 = (_764 * 16u) + buf16_dword_off;
                    uvec2 _1152 = uvec2(ssbo_17_1.data[_1146], ssbo_17_1.data[_1146 + 1u]);
                    uint _1153 = _1152.y;
                    uint _1158 = _1152.x;
                    vec4 _1168 = vec4(vec4(uintBitsToFloat(uvec2(bitfieldExtract(_1158, int(0u), int(16u)), bitfieldExtract(_1158, int(16u), int(16u)))), uintBitsToFloat(uvec2(bitfieldExtract(_1153, int(0u), int(16u)), bitfieldExtract(_1153, int(16u), int(16u))))));
                    vec4 _1169 = vec4(_1168.x, _1168.y, _1168.z, _1168.w);
                    uint _1171 = floatBitsToUint(_1169.x);
                    bool _1175 = _1133 && (uintBitsToFloat(_1117) >= min(_1135, min(_1136, _1137)));
                    if (_1175)
                    {
                        bool _1176 = _1175 && (_1136 < min(_1137, _1135));
                        uint _1178;
                        if (_1176)
                        {
                            _1178 = floatBitsToUint(_1169.y);
                        }
                        else
                        {
                            _1178 = _1171;
                        }
                        bool _1180 = _1175 && (!_1176);
                        uint _1188;
                        if (_1180)
                        {
                            bool _1181 = _1180 && (_1137 < _1135);
                            uint _1183;
                            if (_1181)
                            {
                                _1183 = floatBitsToUint(_1169.z);
                            }
                            else
                            {
                                _1183 = _1178;
                            }
                            uint _1187;
                            if (_1180 && (!_1181))
                            {
                                _1187 = floatBitsToUint(_1169.w);
                            }
                            else
                            {
                                _1187 = _1183;
                            }
                            _1188 = _1187;
                        }
                        else
                        {
                            _1188 = _1178;
                        }
                        _1189 = _1188;
                    }
                    else
                    {
                        _1189 = _1171;
                    }
                    _1190 = _747 + 1u;
                    if (true)
                    {
                        _747 = _1190;
                        _748 = _1133;
                        _749 = _1189;
                        _750 = _1119;
                        _751 = _1118;
                        _752 = _1117;
                        _753 = _1120;
                        _754 = _792;
                        _755 = _794;
                        _756 = _796;
                        _757 = _798;
                        _758 = _1121;
                        continue;
                    }
                    else
                    {
                        _1191 = _1119;
                        _1192 = _1118;
                        _1193 = _1117;
                        _1194 = _1120;
                        _1195 = _792;
                        _1196 = _794;
                        _1197 = _796;
                        _1198 = _798;
                        _1199 = _1121;
                        break;
                    }
                }
            }
        }
        if (cache.entries[2097152u + 9u] != 0u) { // DIAG counters
            atomicAdd(cache.entries[2097152u + 0u], 1u);
            atomicAdd(cache.entries[2097152u + 1u], _747);
            atomicAdd(cache.entries[2097152u + 2u], testingHint ? 1u : 0u);
            atomicAdd(cache.entries[2097152u + 3u], diagRejects);
            atomicAdd(cache.entries[2097152u + 4u], _747 >= 8u ? 1u : 0u);
            atomicAdd(cache.entries[2097152u + 5u], _747 >= 32u ? 1u : 0u);
            atomicAdd(cache.entries[2097152u + 6u], _747 >= _712 ? 1u : 0u);
            atomicMax(cache.entries[2097152u + 7u], _747);
        }
        float _1202 = clamp(max(0.0, uintBitsToFloat(_1191)), 0.0, 1.0);
        float _1205 = clamp(max(0.0, uintBitsToFloat(_1192)), 0.0, 1.0);
        float _1208 = clamp(max(0.0, uintBitsToFloat(_1193)), 0.0, 1.0);
        precise float _1209 = _1208 + _1205;
        float _1212 = clamp(max(0.0, uintBitsToFloat(_1194)), 0.0, 1.0);
        precise float _1213 = _1209 + _1212;
        precise float _1214 = _1213 + _1202;
        float _1215 = 1.0 / _1214;
        precise float _1216 = _1215 * _1208;
        precise float _1217 = _1215 * _1205;
        precise float _1218 = _1215 * _1212;
        precise float _1219 = _1215 * _1202;
        uint _1223 = ((ssbo_11_1.data[_634] * 20u) + 17u) + buf11_dword_off;
        uint _1226 = ssbo_12_1.data[_1223] + _1195;
        uint _1228 = _1226 * 7u;
        uint _1229 = ssbo_12_1.data[_1223] + _1196;
        uint _1230 = _1229 * 7u;
        uint _1231 = ssbo_12_1.data[_1223] + _1197;
        uint _1236 = (_1226 * 14u) + buf17_dword_off;
        uvec2 _1242 = uvec2(ssbo_18_1.data[_1236], ssbo_18_1.data[_1236 + 1u]);
        vec4 _1252 = vec4(vec4(unpackHalf2x16(_1242.x), unpackHalf2x16(_1242.y)));
        uint _1256 = ((_1228 + 1u) * 2u) + buf17_dword_off;
        uvec2 _1262 = uvec2(ssbo_18_1.data[_1256], ssbo_18_1.data[_1256 + 1u]);
        vec4 _1272 = vec4(vec4(unpackHalf2x16(_1262.x), unpackHalf2x16(_1262.y)));
        uint _1276 = ((_1228 + 2u) * 2u) + buf17_dword_off;
        uvec2 _1282 = uvec2(ssbo_18_1.data[_1276], ssbo_18_1.data[_1276 + 1u]);
        vec4 _1292 = vec4(vec4(unpackHalf2x16(_1282.x), unpackHalf2x16(_1282.y)));
        uint _1296 = (_1229 * 14u) + buf17_dword_off;
        uvec2 _1302 = uvec2(ssbo_18_1.data[_1296], ssbo_18_1.data[_1296 + 1u]);
        vec4 _1312 = vec4(vec4(unpackHalf2x16(_1302.x), unpackHalf2x16(_1302.y)));
        vec4 _1313 = vec4(_1312.x, _1312.y, _1312.z, _1312.w);
        float _1314 = _1313.x;
        uint _1316 = _1231 * 7u;
        uint _1317 = ssbo_12_1.data[_1223] + _1198;
        uint _1320 = _1317 * 7u;
        uint _1322 = ((_1230 + 1u) * 2u) + buf17_dword_off;
        uvec2 _1328 = uvec2(ssbo_18_1.data[_1322], ssbo_18_1.data[_1322 + 1u]);
        vec4 _1338 = vec4(vec4(unpackHalf2x16(_1328.x), unpackHalf2x16(_1328.y)));
        uint _1342 = ((_1230 + 2u) * 2u) + buf17_dword_off;
        uvec2 _1348 = uvec2(ssbo_18_1.data[_1342], ssbo_18_1.data[_1342 + 1u]);
        vec4 _1358 = vec4(vec4(unpackHalf2x16(_1348.x), unpackHalf2x16(_1348.y)));
        uint _1362 = (_1231 * 14u) + buf17_dword_off;
        uvec2 _1368 = uvec2(ssbo_18_1.data[_1362], ssbo_18_1.data[_1362 + 1u]);
        vec4 _1378 = vec4(vec4(unpackHalf2x16(_1368.x), unpackHalf2x16(_1368.y)));
        uint _1382 = (_1317 * 14u) + buf17_dword_off;
        uvec2 _1388 = uvec2(ssbo_18_1.data[_1382], ssbo_18_1.data[_1382 + 1u]);
        vec4 _1398 = vec4(vec4(unpackHalf2x16(_1388.x), unpackHalf2x16(_1388.y)));
        uint _1406 = ((_1316 + 1u) * 2u) + buf17_dword_off;
        uvec2 _1412 = uvec2(ssbo_18_1.data[_1406], ssbo_18_1.data[_1406 + 1u]);
        vec4 _1422 = vec4(vec4(unpackHalf2x16(_1412.x), unpackHalf2x16(_1412.y)));
        uint _1426 = ((_1316 + 2u) * 2u) + buf17_dword_off;
        uvec2 _1432 = uvec2(ssbo_18_1.data[_1426], ssbo_18_1.data[_1426 + 1u]);
        vec4 _1442 = vec4(vec4(unpackHalf2x16(_1432.x), unpackHalf2x16(_1432.y)));
        uint _1446 = ((_1320 + 1u) * 2u) + buf17_dword_off;
        uvec2 _1452 = uvec2(ssbo_18_1.data[_1446], ssbo_18_1.data[_1446 + 1u]);
        vec4 _1462 = vec4(vec4(unpackHalf2x16(_1452.x), unpackHalf2x16(_1452.y)));
        uint _1466 = ((_1320 + 2u) * 2u) + buf17_dword_off;
        uvec2 _1472 = uvec2(ssbo_18_1.data[_1466], ssbo_18_1.data[_1466 + 1u]);
        vec4 _1482 = vec4(vec4(unpackHalf2x16(_1472.x), unpackHalf2x16(_1472.y)));
        precise float _1489 = (-0.001000000047497451305389404296875) * ((65535u == _1198) ? uintBitsToFloat(_1199) : 0.0);
        precise float _1491 = _1489 + 2.0;
        precise float _1494 = vec4(_1252.x, _1252.y, _1252.z, _1252.w).x * _1216;
        precise float _1495 = vec4(_1272.x, _1272.y, _1272.z, _1272.w).x * _1216;
        precise float _1496 = vec4(_1292.x, _1292.y, _1292.z, _1292.w).x * _1216;
        precise float _1497 = _1217 * _1314;
        precise float _1498 = _1497 + _1494;
        precise float _1499 = _1217 * vec4(_1338.x, _1338.y, _1338.z, _1338.w).x;
        precise float _1500 = _1499 + _1495;
        precise float _1501 = _1217 * vec4(_1358.x, _1358.y, _1358.z, _1358.w).x;
        precise float _1502 = _1501 + _1496;
        precise float _1503 = _1218 * vec4(_1378.x, _1378.y, _1378.z, _1378.w).x;
        precise float _1504 = _1503 + _1498;
        precise float _1505 = vec4(_1398.x, _1398.y, _1398.z, _1398.w).x * _1219;
        precise float _1506 = _1505 + _1504;
        precise float _1508 = _1218 * vec4(_1422.x, _1422.y, _1422.z, _1422.w).x;
        precise float _1509 = _1508 + _1500;
        precise float _1510 = _1218 * vec4(_1442.x, _1442.y, _1442.z, _1442.w).x;
        precise float _1511 = _1510 + _1502;
        precise float _1512 = vec4(_1462.x, _1462.y, _1462.z, _1462.w).x * _1219;
        precise float _1513 = _1512 + _1509;
        precise float _1515 = vec4(_1482.x, _1482.y, _1482.z, _1482.w).x * _1219;
        precise float _1516 = _1515 + _1511;
        _1518 = floatBitsToUint(_1314);
        _1519 = floatBitsToUint(clamp(_1491, 0.0, 1.0));
        _1520 = floatBitsToUint(_1506);
        _1521 = floatBitsToUint(_1513);
        _1522 = floatBitsToUint(_1516);
    }
    else
    {
        _1518 = _155;
        _1519 = 0u;
        _1520 = 0u;
        _1521 = 0u;
        _1522 = 0u;
    }
    precise float _1540 = uintBitsToFloat(_621) - uintBitsToFloat(ssbo_19_1.data[32u + buf18_dword_off]);
    precise float _1541 = _1540 * _1540;
    precise float _1544 = uintBitsToFloat(_620) - uintBitsToFloat(ssbo_19_1.data[33u + buf18_dword_off]);
    precise float _1545 = _1544 * _1544;
    precise float _1546 = _1545 + _1541;
    precise float _1549 = uintBitsToFloat(_619) - uintBitsToFloat(ssbo_19_1.data[34u + buf18_dword_off]);
    precise float _1550 = _1549 * _1549;
    precise float _1551 = _1550 + _1546;
    float _1554 = min(3.4028234663852885981170418348452e+38, inversesqrt(_1551));
    precise float _1555 = _1549 * _1554;
    float _1556 = sqrt(_1551);
    bool _1559 = abs(_1555) > 9.9999997473787516355514526367188e-05;
    precise float _1561 = _1556 - uintBitsToFloat(ssbo_20_1.data[2u + buf19_dword_off]);
    float _1562 = max(0.0, _1561);
    uint _1596;
    if (_1559)
    {
        precise float _1581 = _1555 * _1562;
        precise float _1582 = _1581 + uintBitsToFloat(ssbo_20_1.data[9u + buf19_dword_off]);
        precise float _1584 = _1582 * _1582;
        precise float _1585 = _1584 + uintBitsToFloat(ssbo_20_1.data[10u + buf19_dword_off]);
        precise float _1588 = uintBitsToFloat(ssbo_20_1.data[12u + buf19_dword_off]) + sqrt(_1585);
        precise float _1589 = (1.0 / _1555) * _1588;
        precise float _1591 = uintBitsToFloat(ssbo_20_1.data[7u + buf19_dword_off]) * _1562;
        precise float _1593 = uintBitsToFloat(ssbo_20_1.data[11u + buf19_dword_off]) * _1589;
        precise float _1594 = _1593 + _1591;
        _1596 = floatBitsToUint(_1594);
    }
    else
    {
        _1596 = _1518;
    }
    uint _1604;
    if (!_1559)
    {
        precise float _1602 = uintBitsToFloat(ssbo_20_1.data[8u + buf19_dword_off]) * _1562;
        _1604 = floatBitsToUint(_1602);
    }
    else
    {
        _1604 = _1596;
    }
    precise float _1607 = (-1.44269502162933349609375) * uintBitsToFloat(_1604);
    float _1608 = uintBitsToFloat(_554);
    precise float _1609 = _1608 * _1608;
    float _1610 = uintBitsToFloat(_561.x);
    precise float _1611 = _1610 * _1610;
    float _1612 = uintBitsToFloat(_555);
    precise float _1613 = _1612 * _1612;
    precise float _1614 = _1613 + _1609;
    float _1615 = uintBitsToFloat(_561.y);
    precise float _1616 = _1615 * _1615;
    precise float _1617 = _1616 + _1611;
    float _1618 = uintBitsToFloat(_556);
    precise float _1619 = _1618 * _1618;
    precise float _1620 = _1619 + _1614;
    float _1621 = uintBitsToFloat(_561.z);
    precise float _1622 = _1621 * _1621;
    precise float _1623 = _1622 + _1617;
    precise float _1626 = _1540 * _1554;
    precise float _1627 = _1544 * _1554;
    float _1631 = abs(_1626);
    float _1632 = abs(_1627);
    float _1633 = abs(_1555);
    float _1641 = 1.0 / abs(((_1633 >= _1631) && (_1633 >= _1632)) ? (_1555 * 2.0) : ((_1632 >= _1631) ? (_1627 * 2.0) : (_1626 * 2.0)));
    float _1648 = abs(_1626);
    float _1649 = abs(_1627);
    float _1650 = abs(_1555);
    float _1658 = -_1627;
    float _1661 = abs(_1626);
    float _1662 = abs(_1627);
    float _1663 = abs(_1555);
    float _1682 = abs(_1626);
    float _1683 = abs(_1627);
    float _1684 = abs(_1555);
    vec3 _1707 = vec3(fma(((_1650 >= _1648) && (_1650 >= _1649)) ? ((_1555 < 0.0) ? (-_1626) : _1626) : ((_1649 >= _1648) ? _1626 : ((_1626 < 0.0) ? _1555 : (-_1555))), _1641, 1.5), fma(((_1663 >= _1661) && (_1663 >= _1662)) ? _1658 : ((_1662 >= _1661) ? ((_1627 < 0.0) ? (-_1555) : _1555) : _1658), _1641, 1.5), ((_1684 >= _1682) && (_1684 >= _1683)) ? ((_1555 < 0.0) ? 5.0 : 4.0) : ((_1683 >= _1682) ? ((_1627 < 0.0) ? 3.0 : 2.0) : float(_1626 < 0.0)));
    float _1713 = _1707.z;
    vec4 _1722 = textureLod(sampler2DArray(vs_img0, vs_samp0), vec3(_1707.x - 1.0, _1707.y - 1.0, fma(floor(_1713 / 8.0), -2.0, _1713)), 0.0);
    float _1726 = min(3.4028234663852885981170418348452e+38, inversesqrt(_1620));
    float _1727 = min(3.4028234663852885981170418348452e+38, inversesqrt(_1623));
    uint _1735 = ((_424 * 13u) + 4u) + buf9_dword_off;
    uvec2 _1741 = uvec2(ssbo_10_1.data[_1735], ssbo_10_1.data[_1735 + 1u]);
    precise float _1794 = _1612 * _1726;
    precise float _1795 = _1621 * _1727;
    precise float _1796 = _1794 * _1795;
    precise float _1797 = _1618 * _1726;
    precise float _1798 = _1615 * _1727;
    precise float _1799 = _1612 + _1615;
    precise float _1800 = _1610 * _1727;
    precise float _1801 = _1608 + _1610;
    precise float _1802 = _1801 * _1801;
    precise float _1803 = _1797 * _1800;
    precise float _1804 = _1799 * _1799;
    precise float _1805 = _1804 + _1802;
    precise float _1806 = _1618 + _1621;
    precise float _1807 = _1608 * _1726;
    precise float _1809 = _1798 * (-_1797);
    precise float _1810 = _1809 + _1796;
    precise float _1811 = _1807 * _1798;
    precise float _1813 = _1795 * (-_1807);
    precise float _1814 = _1813 + _1803;
    precise float _1815 = _1806 * _1806;
    precise float _1816 = _1815 + _1805;
    uint _1819 = ((ssbo_7_1.data[_301] * 12u) + 4u) + buf8_dword_off;
    uvec3 _1828 = uvec3(ssbo_9_1.data[_1819], ssbo_9_1.data[_1819 + 1u], ssbo_9_1.data[_1819 + 2u]);
    precise float _1833 = _1800 * (-_1794);
    precise float _1834 = _1833 + _1811;
    float _1838 = uintBitsToFloat(_619);
    precise float _1839 = uintBitsToFloat(ssbo_19_1.data[8u + buf18_dword_off]) * _1838;
    precise float _1840 = _1839 + uintBitsToFloat(ssbo_19_1.data[12u + buf18_dword_off]);
    precise float _1842 = uintBitsToFloat(ssbo_19_1.data[9u + buf18_dword_off]) * _1838;
    precise float _1843 = _1842 + uintBitsToFloat(ssbo_19_1.data[13u + buf18_dword_off]);
    float _1845 = uintBitsToFloat(_620);
    precise float _1846 = uintBitsToFloat(ssbo_19_1.data[4u + buf18_dword_off]) * _1845;
    precise float _1847 = _1846 + _1840;
    float _1849 = uintBitsToFloat(_621);
    precise float _1850 = uintBitsToFloat(ssbo_19_1.data[0u + buf18_dword_off]) * _1849;
    precise float _1851 = _1850 + _1847;
    precise float _1854 = _1838 * uintBitsToFloat(ssbo_19_1.data[10u + buf18_dword_off]);
    precise float _1855 = _1854 + uintBitsToFloat(ssbo_19_1.data[14u + buf18_dword_off]);
    precise float _1857 = uintBitsToFloat(ssbo_19_1.data[6u + buf18_dword_off]) * _1845;
    precise float _1858 = _1857 + _1855;
    float _1976 = inversesqrt(_1816);
    precise float _1979 = sqrt(_1816) * 0.5;
    precise float _1984 = uintBitsToFloat(ssbo_19_1.data[11u + buf18_dword_off]) * _1838;
    precise float _1985 = _1984 + uintBitsToFloat(ssbo_19_1.data[15u + buf18_dword_off]);
    precise float _1987 = _1845 * uintBitsToFloat(ssbo_19_1.data[7u + buf18_dword_off]);
    precise float _1988 = _1987 + _1985;
    precise float _1990 = uintBitsToFloat(ssbo_19_1.data[3u + buf18_dword_off]) * _1849;
    precise float _1991 = _1990 + _1988;
    precise float _1993 = _1845 * uintBitsToFloat(ssbo_19_1.data[5u + buf18_dword_off]);
    precise float _1994 = _1993 + _1843;
    float _1995 = 1.0 / _1991;
    precise float _1997 = uintBitsToFloat(ssbo_19_1.data[36u + buf18_dword_off]) * _1995;
    precise float _1999 = uintBitsToFloat(ssbo_19_1.data[37u + buf18_dword_off]) * _1995;
    precise float _2001 = uintBitsToFloat(ssbo_19_1.data[1u + buf18_dword_off]) * _1849;
    precise float _2002 = _2001 + _1994;
    precise float _2004 = _1997 * _1851;
    precise float _2005 = _2004 + uintBitsToFloat(ssbo_19_1.data[38u + buf18_dword_off]);
    precise float _2007 = _1999 * _2002;
    precise float _2008 = _2007 + uintBitsToFloat(ssbo_19_1.data[39u + buf18_dword_off]);
    vec4 _2013 = textureLod(sampler2D(vs_img1, vs_samp0), vec2(_2005, _2008), 0.0);
    float _2014 = _2013.x;
    precise float _2016 = _1849 * uintBitsToFloat(ssbo_19_1.data[2u + buf18_dword_off]);
    precise float _2017 = _2016 + _1858;
    gl_Position.x = _1851;
    gl_Position.y = _2002;
    gl_Position.z = _2017;
    gl_Position.w = _1991;
    precise float _2023 = uintBitsToFloat(ssbo_20_1.data[20u + buf19_dword_off]) * _1626;
    precise float _2025 = uintBitsToFloat(ssbo_20_1.data[21u + buf19_dword_off]) * _1627;
    precise float _2026 = _2025 + _2023;
    precise float _2028 = uintBitsToFloat(ssbo_20_1.data[22u + buf19_dword_off]) * _1555;
    precise float _2029 = _2028 + _2026;
    float _2030 = uintBitsToFloat(ssbo_20_1.data[16u + buf19_dword_off]);
    precise float _2031 = _2030 * _2029;
    precise float _2032 = _2030 * _2030;
    precise float _2033 = 2.0 * _2031;
    precise float _2034 = _2033 + _2032;
    precise float _2035 = 1.0 + _2034;
    precise float _2037 = _1556 - uintBitsToFloat(ssbo_20_1.data[6u + buf19_dword_off]);
    precise float _2038 = _1995 * _2017;
    float _2042 = uintBitsToFloat(ssbo_20_1.data[24u + buf19_dword_off]);
    precise float _2043 = _2042 * _1556;
    precise float _2046 = uintBitsToFloat(ssbo_5_1.data[9u + buf4_dword_off]) * _2038;
    precise float _2047 = _2046 + uintBitsToFloat(ssbo_5_1.data[8u + buf4_dword_off]);
    precise float _2049 = (-1.5) * log2(abs(_2035));
    precise float _2052 = (-uintBitsToFloat(ssbo_20_1.data[3u + buf19_dword_off])) * max(0.0, _2037);
    precise float _2056 = (-uintBitsToFloat(ssbo_20_1.data[23u + buf19_dword_off])) * _2042;
    precise float _2057 = _2056 + _2043;
    float _2058 = clamp(_2057, 0.0, 1.0);
    float _2059 = exp2(_2049);
    precise float _2061 = 1.44269502162933349609375 * _2052;
    precise float _2063 = uintBitsToFloat(ssbo_21_1.data[12u + buf20_dword_off]) * _1991;
    precise float _2065 = uintBitsToFloat(ssbo_21_1.data[13u + buf20_dword_off]) * _1991;
    precise float _2067 = uintBitsToFloat(ssbo_21_1.data[14u + buf20_dword_off]) * _1991;
    precise float _2069 = uintBitsToFloat(ssbo_21_1.data[15u + buf20_dword_off]) * _1991;
    precise float _2070 = (1.0 / _2047) * _1976;
    float _2071 = uintBitsToFloat(ssbo_20_1.data[5u + buf19_dword_off]);
    float _2072 = uintBitsToFloat(_1519);
    precise float _2074 = uintBitsToFloat(ssbo_22_1.data[7u + buf21_dword_off]) * _2072;
    precise float _2076 = uintBitsToFloat(ssbo_20_1.data[13u + buf19_dword_off]) * _2059;
    precise float _2079 = uintBitsToFloat(ssbo_20_1.data[4u + buf19_dword_off]) - _2071;
    precise float _2081 = uintBitsToFloat(ssbo_20_1.data[14u + buf19_dword_off]) * _2059;
    precise float _2083 = uintBitsToFloat(ssbo_20_1.data[15u + buf19_dword_off]) * _2059;
    precise float _2085 = uintBitsToFloat(ssbo_21_1.data[9u + buf20_dword_off]) * _2017;
    precise float _2086 = _2085 + _2065;
    precise float _2088 = uintBitsToFloat(ssbo_21_1.data[10u + buf20_dword_off]) * _2017;
    precise float _2089 = _2088 + _2067;
    precise float _2090 = 8.0 * _2070;
    precise float _2092 = uintBitsToFloat(ssbo_5_1.data[10u + buf4_dword_off]) * _1976;
    float _2093 = uintBitsToFloat(ssbo_20_1.data[1u + buf19_dword_off]);
    precise float _2095 = uintBitsToFloat(ssbo_21_1.data[8u + buf20_dword_off]) * _2017;
    precise float _2096 = _2095 + _2063;
    precise float _2098 = uintBitsToFloat(ssbo_21_1.data[11u + buf20_dword_off]) * _2017;
    precise float _2099 = _2098 + _2069;
    float _2101 = uintBitsToFloat(ssbo_22_1.data[12u + buf21_dword_off]);
    precise float _2102 = _2074 * uintBitsToFloat(_1520);
    precise float _2103 = _2102 + _2101;
    float _2105 = uintBitsToFloat(ssbo_22_1.data[13u + buf21_dword_off]);
    precise float _2106 = _2074 * uintBitsToFloat(_1521);
    precise float _2107 = _2106 + _2105;
    float _2109 = uintBitsToFloat(ssbo_22_1.data[14u + buf21_dword_off]);
    precise float _2110 = _2074 * uintBitsToFloat(_1522);
    precise float _2111 = _2110 + _2109;
    precise float _2112 = _2079 * exp2(_2061);
    precise float _2113 = _2112 + _2071;
    precise float _2115 = uintBitsToFloat(ssbo_20_1.data[0u + buf19_dword_off]) - _2093;
    precise float _2118 = uintBitsToFloat(ssbo_21_1.data[4u + buf20_dword_off]) * _2002;
    precise float _2119 = _2118 + _2096;
    precise float _2121 = uintBitsToFloat(ssbo_21_1.data[5u + buf20_dword_off]) * _2002;
    precise float _2122 = _2121 + _2086;
    precise float _2124 = uintBitsToFloat(ssbo_21_1.data[6u + buf20_dword_off]) * _2002;
    precise float _2125 = _2124 + _2089;
    precise float _2127 = uintBitsToFloat(ssbo_21_1.data[7u + buf20_dword_off]) * _2002;
    precise float _2128 = _2127 + _2099;
    precise float _2130 = 8.0 * (-_2092);
    precise float _2131 = _2130 + _2090;
    precise float _2133 = _2115 * exp2(_1607);
    precise float _2134 = _2133 + _2093;
    precise float _2136 = uintBitsToFloat(_565.w) * clamp(_2131, 0.0, 1.0);
    precise float _2138 = (-_2101) * _2072;
    precise float _2139 = _2138 + _2103;
    precise float _2141 = _2105 * (-_2072);
    precise float _2142 = _2141 + _2107;
    precise float _2144 = _2109 * (-_2072);
    precise float _2145 = _2144 + _2111;
    precise float _2147 = uintBitsToFloat(ssbo_21_1.data[0u + buf20_dword_off]) * _1851;
    precise float _2148 = _2147 + _2119;
    precise float _2150 = uintBitsToFloat(ssbo_21_1.data[1u + buf20_dword_off]) * _1851;
    precise float _2151 = _2150 + _2122;
    precise float _2153 = uintBitsToFloat(ssbo_21_1.data[2u + buf20_dword_off]) * _1851;
    precise float _2154 = _2153 + _2125;
    precise float _2156 = uintBitsToFloat(ssbo_21_1.data[3u + buf20_dword_off]) * _1851;
    precise float _2157 = _2156 + _2128;
    float _2163 = uintBitsToFloat(_1828.z);
    precise float _2164 = _1810 * _2163;
    float _2165 = uintBitsToFloat(_1828.y);
    precise float _2166 = _2165 * _1800;
    precise float _2167 = _2166 + _2164;
    precise float _2168 = _1814 * _2163;
    precise float _2169 = _1834 * _2163;
    float _2170 = uintBitsToFloat(_1828.x);
    precise float _2171 = _1807 * _2170;
    precise float _2172 = _2171 + _2167;
    precise float _2173 = _1798 * _2165;
    precise float _2174 = _2173 + _2168;
    precise float _2175 = _2172 * _2172;
    precise float _2176 = _1794 * _2170;
    precise float _2177 = _2176 + _2174;
    precise float _2178 = _1795 * _2165;
    precise float _2179 = _2178 + _2169;
    precise float _2180 = _2177 * _2177;
    precise float _2181 = _2180 + _2175;
    precise float _2182 = _1797 * _2170;
    precise float _2183 = _2182 + _2179;
    precise float _2184 = _2183 * _2183;
    precise float _2185 = _2184 + _2181;
    float _2187 = min(3.4028234663852885981170418348452e+38, inversesqrt(_2185));
    precise float _2188 = _2172 * _2187;
    precise float _2189 = _2177 * _2187;
    precise float _2190 = _2183 * _2187;
    precise float _2192 = _2014 + _2058;
    precise float _2194 = _2058 * (-_2014);
    precise float _2195 = _2194 + _2192;
    precise float _2196 = _2195 * _2076;
    precise float _2197 = _2196 + _1722.x;
    precise float _2198 = _2195 * _2081;
    precise float _2199 = _2198 + _1722.y;
    precise float _2200 = _2195 * _2083;
    precise float _2201 = _2200 + _1722.z;
    precise float _2202 = _2197 * _2113;
    precise float _2203 = _2199 * _2113;
    precise float _2204 = _2201 * _2113;
    out_attr9.x = _2139;
    out_attr9.y = _2142;
    out_attr9.z = _2145;
    // Not the game's (it writes 0): the world position, for particle_effects.frag.
    out_attr9.w = _1838;
    out_attr8.x = _2202;
    out_attr8.y = _2203;
    out_attr8.z = _2204;
    out_attr8.w = _2134;
    out_attr7.x = uintBitsToFloat(_424);
    out_attr7.y = uintBitsToFloat(bitfieldExtract(_561.w, int(8u), int(8u)) + ssbo_10_1.data[((_424 * 13u) + 12u) + buf9_dword_off]);
    // A random number of the particle's own, for its noise.
    // By material: a sprite's place in the list changes every frame, and noise seeded by it
    // jumped with it.
    out_attr7.z = float((_424 * 2654435761u) >> 8u) * (1.0 / 16777216.0);
    out_attr7.w = 0.0;
    out_attr6.x = uintBitsToFloat(_562);
    out_attr6.y = uintBitsToFloat(_563.y);
    out_attr6.z = uintBitsToFloat(_563.z);
    out_attr6.w = uintBitsToFloat(_563.w);
    out_attr5.x = _2188;
    out_attr5.y = _2189;
    out_attr5.z = _2190;
    out_attr5.w = _1845;
    out_attr4.x = _2148;
    out_attr4.y = _2151;
    out_attr4.z = _2154;
    out_attr4.w = _2157;
    out_attr3.x = uintBitsToFloat(_567.x);
    out_attr3.y = uintBitsToFloat(_567.y);
    out_attr3.z = uintBitsToFloat(_567.z);
    out_attr3.w = uintBitsToFloat(_623);
    out_attr2.x = uintBitsToFloat(_565.x);
    out_attr2.y = uintBitsToFloat(_565.y);
    out_attr2.z = uintBitsToFloat(_565.z);
    out_attr2.w = _2136;
    out_attr1.x = _2005;
    out_attr1.y = _2008;
    out_attr1.z = _2038;
    out_attr1.w = _1849;
    out_attr0.x = uintBitsToFloat(_420.x);
    out_attr0.y = uintBitsToFloat(_566);
    out_attr0.z = uintBitsToFloat(_567.w);
    out_attr0.w = 1.0 / max(uintBitsToFloat(_1741.x), min(uintBitsToFloat(_1741.y), max(1.0, _1979)));
}

