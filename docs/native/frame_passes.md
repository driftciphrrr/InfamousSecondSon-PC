# Passes of frame 1

From `C:/Users/avish/AppData/Local/InfamousSecondSon/Logs/frame_trace_1794836625.txt`.

Draw passes: consecutive draws to the same targets. Compute runs merged.

## P0-P397 compute: C7574..C8179 (606 items)
- cs: 0x5b1e2375 x117, 0x2d89965d x33, 0xa4edc92b x31, 0x19100b24 x31, 0xb3a2ea03 x25, 0x929b8015 x16, +78 more
- reads: `0x2e0d5fd00` 256x1 Bc1RgbaSrgbBlock; `0x2ed277800` 1024x1 Bc1RgbaSrgbBlock

## P398 draw: D8180..D8180 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P399 draw: D8181..D8182 (2 items)
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xfa2ea78e, 0xebb91ff5
- vs: 0xfd2a358b, 0x3279e8b8

## P400 draw: D8183..D8183 (1 items)
- writes rt0 `0x3061d8000` 1920x1080 R8G8B8A8Unorm
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P401 draw: D(indexed)8184..D(indexed)8191 (8 items)
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x1318ddd4 x8
- vs: 0x3fa276cf x8

## P402 draw: D8192..D(indexed)8804 (613 items)
- writes depth `0x304a20000` 1024x1024 D32Sfloat
- ps: 0x1318ddd4 x560, 0x9ddf3a70 x34, 0x9e3f3a71 x8, 0x5b6d5437 x4, 0x53886871 x4, 0xebb91ff5 x2, +1 more
- vs: 0x47b0694b x312, 0xc01162f7 x204, 0x10d037fb x34, 0x441bc3fd x32, +10 more
- reads: `0x2e97e8000` 512x512 Bc3UnormBlock; `0x2e8c30800` 512x512 Bc3UnormBlock; `0x2e80eb800` 512x512 Bc3UnormBlock; `0x2e231d800` 256x256 Bc3UnormBlock; `0x2a45b6000` 256x256 Bc3UnormBlock; `0x2e79ef000` 512x512 Bc3UnormBlock; `0x2e29b4800` 128x256 Bc3UnormBlock; `0x2e2cc9000` 256x256 Bc3UnormBlock; `0x2d84f0000` 256x512 Bc1RgbaUnormBlock; `0x2daf3b000` 512x512 Bc3UnormBlock; `0x2e54e8000` 256x512 Bc3UnormBlock; `0x2e1915b00` 128x128 Bc3UnormBlock; +8 more

## P403 draw: D8805..D8805 (1 items)
- ps: 0x1318ddd4
- vs: 0x64c4e883

## P404 draw: D(indexed)8806..DI(indexed)9789 (984 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes rt3 `0x2fb600000` 1920x1080 R8G8B8A8Unorm
- writes rt4 `0x2fbe00000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xb57e3811 x104, 0xd1c5029 x84, 0x329220c6 x63, 0x77498a36 x38, 0x4dc27550 x37, 0xb3535ff3 x36, +175 more
- vs: 0x40b18d54 x126, 0x6042bbde x121, 0x5e6e49c1 x104, 0x4c32886c x89, +47 more
- reads: `0x24bf9d000` 64x64 R8Unorm; `0x2a47ff000` 256x256 Bc3UnormBlock; `0x2a47e8800` 256x256 Bc5UnormBlock; `0x2a4029000` 64x64 Bc4UnormBlock; `0x2a4027c00` 64x64 Bc4UnormBlock; `0x2a47d2000` 256x256 Bc3UnormBlock; `0x2a4778000` 256x256 Bc5UnormBlock; `0x2a4025400` 64x64 Bc4UnormBlock; `0x2a4020400` 64x64 Bc4UnormBlock; `0x2a452f000` 256x256 Bc3UnormBlock; `0x2a471e000` 256x256 Bc5UnormBlock; `0x2a4022c00` 64x64 Bc4UnormBlock; +940 more

## P405 draw: DI(indexed)9790..D(indexed)9879 (90 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes rt3 `0x2fb600000` 1920x1080 R8G8B8A8Unorm
- writes rt4 `0x2fbe00000` 1920x1080 R16G16B16A16Sfloat
- writes rt5 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xf123a9f x16, 0xb85fc785 x14, 0x82169df5 x8, 0xef23c0cf x5, 0x439c5fed x3, 0x8fce668 x3, +27 more
- vs: 0x517be4a7 x17, 0x3ab1ca58 x16, 0xd06eba4d x11, 0x9ffe7dd9 x10, +10 more
- reads: `0x24bf9d000` 64x64 R8Unorm; `0x2e1f43000` 256x256 Bc1RgbaUnormBlock; `0x2e0c69600` 128x32 Bc3UnormBlock; `0x2db730800` 512x512 Bc5UnormBlock; `0x2db52d000` 1024x1024 Bc1RgbaUnormBlock; `0x2db481c00` 1024x1024 Bc1RgbaSrgbBlock; `0x2d9916c00` 512x512 Bc4UnormBlock; `0x2d98c0400` 512x512 Bc4UnormBlock; `0x2a44eb800` 256x256 Bc5UnormBlock; `0x2a50f1800` 512x512 Bc1RgbaUnormBlock; `0x2a4518800` 256x256 Bc6HUfloatBlock; `0x2a3ac4400` 256x256 Bc4UnormBlock; +148 more

## P406 draw: D9880..D9880 (1 items)
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P407 draw: D(indexed)9881..D(indexed)9892 (12 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xeb713065 x9, 0xa447d57f x3
- vs: 0x13696389 x9, 0x3ad81ccb x3
- reads: `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2da3da000` 512x512 Bc3UnormBlock; `0x2d89b0000` 256x256 Bc4UnormBlock; `0x2d89bb400` 256x256 Bc4UnormBlock; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2da73b000` 512x512 Bc3UnormBlock; `0x2a3ffb000` 128x128 Bc4UnormBlock; `0x2a3ff7c00` 128x128 Bc4UnormBlock; `0x2ed260800` 128x512 Bc3UnormBlock; `0x2dfd26f00` 1x1 Bc4UnormBlock; `0x2dfd24d00` 1x1 Bc4UnormBlock; `0x2a4572800` 256x256 Bc3UnormBlock; +8 more

## P408 draw: D(indexed)9893..D(indexed)9913 (21 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x27f242c2 x11, 0xb4565337 x10
- vs: 0xf163e51a x21
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P405; `0x2e338f000` 512x128 Bc5UnormBlock; `0x2fb600000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2e3378000` 512x128 Bc3UnormBlock; `0x2e1ae7800` 512x128 Bc4UnormBlock; `0x2e1afe800` 512x128 Bc4UnormBlock; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P407; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P407; `0x2d83bb000` 256x256 Bc5UnormBlock; `0x2d834a800` 256x256 Bc3UnormBlock; `0x2d8794000` 256x256 Bc4UnormBlock; `0x2d877d800` 256x256 Bc4UnormBlock; +16 more

## P409 draw: D(indexed)9914..D(indexed)9914 (1 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x4d9ca7a1
- vs: 0x3ad81ccb
- reads: `0x2e4a70c00` 256x128 Bc3UnormBlock; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P408; `0x2e05fb800` 64x32 Bc4UnormBlock; `0x2e2a7f000` 64x32 Bc4UnormBlock; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P408

## P410 draw: D(indexed)9915..D(indexed)9918 (4 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xbfe1af9 x3, 0xc2c41c
- vs: 0xd1426c5f x3, 0xf163e51a
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P408; `0x2a401a400` 32x32 Bc5UnormBlock; `0x2fb600000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2a401d400` 32x32 Bc3UnormBlock; `0x2a527f400` 32x32 Bc4UnormBlock; `0x2a402f800` 32x32 Bc4UnormBlock; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P409; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P409; `0x2d838e000` 256x256 Bc5UnormBlock; `0x2db095000` 512x512 Bc3UnormBlock; `0x2d89d1c00` 256x256 Bc4UnormBlock; `0x2d89e8400` 256x256 Bc4UnormBlock; +8 more

## P411 draw: D(indexed)9919..D(indexed)9919 (1 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x35ca94f
- vs: 0x13696389
- reads: `0x2daa43800` 512x256 Bc3UnormBlock; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P410; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P410

## P412 draw: D(indexed)9920..D(indexed)9921 (2 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x9ce8b6db x2
- vs: 0xd1426c5f x2
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P410; `0x2fb600000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2e338f000` 512x128 Bc5UnormBlock; `0x2e3378000` 512x128 Bc3UnormBlock; `0x2e1ae7800` 512x128 Bc4UnormBlock; `0x2e1afe800` 512x128 Bc4UnormBlock; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P411; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P411; `0x2a4a0f000` 256x128 Bc5UnormBlock; `0x2a5a3d800` 512x256 Bc3UnormBlock; `0x2a3f71000` 256x128 Bc4UnormBlock; `0x2a3f7d000` 256x128 Bc4UnormBlock

## P413 draw: D(indexed)9922..D(indexed)9922 (1 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x99d80f73
- vs: 0x3ad81ccb
- reads: `0x2a46ad800` 256x256 Bc3UnormBlock

## P414 draw: D(indexed)9923..D(indexed)9924 (2 items)
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xc3c8ab25 x2
- vs: 0xcc816648 x2
- reads: `0x2e8142000` 512x512 Bc3UnormBlock

## P415 draw: D(indexed)9925..D(indexed)9936 (12 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x9ce8b6db x4, 0x50f556f4 x3, 0x255052df x2, 0x73063e29, 0xbfe1af9, 0xb4565337
- vs: 0xd1426c5f x10, 0xf163e51a x2
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P412; `0x2e3378000` 512x128 Bc3UnormBlock; `0x2e338f000` 512x128 Bc5UnormBlock; `0x2fb600000` 1920x1080 R8G8B8A8Unorm <- P405; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P414; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P413; `0x2d838e000` 256x256 Bc5UnormBlock; `0x2db095000` 512x512 Bc3UnormBlock; `0x2d89d1c00` 256x256 Bc4UnormBlock; `0x2d89e8400` 256x256 Bc4UnormBlock; `0x2a4653800` 256x256 Bc5UnormBlock; `0x2a466a000` 256x256 Bc3UnormBlock; +8 more

## P416 draw: D(indexed)9937..D(indexed)9941 (5 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x349ff96 x4, 0x1247b1fe
- vs: 0x13696389 x4, 0x3ad81ccb
- reads: `0x2a3ff7c00` 128x128 Bc4UnormBlock; `0x2da73b000` 512x512 Bc3UnormBlock; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P415; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P415; `0x2a3ffb000` 128x128 Bc4UnormBlock; `0x2e4869c00` 512x512 Bc4UnormBlock; `0x2e4487000` 512x512 Bc1RgbaUnormBlock; `0x2e44b2400` 512x512 Bc4UnormBlock; `0x2a49c7000` 128x256 Bc3UnormBlock; `0x2a3f83000` 128x256 Bc4UnormBlock

## P417 draw: D(indexed)9942..D(indexed)9942 (1 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xbfe1af9
- vs: 0xd1426c5f
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P415; `0x2e338f000` 512x128 Bc5UnormBlock; `0x2fb600000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2e3378000` 512x128 Bc3UnormBlock; `0x2e1ae7800` 512x128 Bc4UnormBlock; `0x2e1afe800` 512x128 Bc4UnormBlock; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P416; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P416

## P418 draw: D9943..D9943 (1 items)
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P419-P420 compute: C9944..C9953 (10 items)
- cs: 0xc6e8de8c x9, 0x64ad2129
- reads: `0x2f9522000` 512x512 R16G16B16A16Sfloat <- P419

## P421 draw: D9954..D9954 (1 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x2fa610000` 1920x1080 R16G16B16A16Unorm
- writes rt2 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x9215a6e8
- vs: 0xc9640a36
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P417; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P417; `0x304a20000` 1024x1024 D32Sfloat <- P402; `0x2fb600000` 1920x1080 R8G8B8A8Unorm <- P405; `0x2d6632d00` 7x2 R16G16B16A16Sfloat; `0x2e732d000` 512x512 Bc3UnormBlock; `0x2e72d6800` 512x512 Bc5UnormBlock; `0x2f9522000` 512x512 R16G16B16A16Sfloat <- P420; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P417; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P417

## P422 draw: D9955..D9955 (1 items)
- writes rt0 `0x305630000` 960x540 R32Sfloat
- ps: 0xc5589edb
- vs: 0xe7376f3c
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P421

## P423 draw: D9956..D9956 (1 items)
- writes rt0 `0x305870000` 960x540 R8Unorm
- ps: 0xa43fe5bd
- vs: 0x3f94c5dc
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x305630000` 960x540 R32Sfloat <- P422

## P424 draw: D9957..D9957 (1 items)
- writes rt0 `0x305910000` 960x540 R8Unorm
- ps: 0x4b2aa69c
- vs: 0xb94242a8
- reads: `0x305630000` 960x540 R32Sfloat <- P422; `0x305870000` 960x540 R8Unorm <- P423

## P425 draw: D9958..D9958 (1 items)
- writes rt0 `0x305870000` 960x540 R8Unorm
- ps: 0x4b2aa69c
- vs: 0xb94242a8
- reads: `0x305630000` 960x540 R32Sfloat <- P422; `0x305910000` 960x540 R8Unorm <- P424

## P426 draw: D9959..D(indexed)9981 (23 items)
- writes rt0 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x85940765 x16, 0x3539184e x6, 0xb27f3103
- vs: 0x1af7c4f5 x16, 0x3e70b576 x6, 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P421; `0x305630000` 960x540 R32Sfloat <- P422; `0x305870000` 960x540 R8Unorm <- P425; `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x2b1391b00` 8x8 R8G8B8A8Unorm; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P421; `0x2d7e4a000` 8x8 R8G8B8A8Unorm

## P427 draw: D9982..D(indexed)9983 (2 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x6c643e7d, 0xef919247
- vs: 0xcfafd166, 0x3e70b576
- reads: `0x2d1a80000` 4096x512 Bc6HUfloatBlock; `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P421; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P426; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P426; `0x2e1d1bc00` 256x256 Bc1RgbaSrgbBlock

## P428 draw: D9984..D9984 (1 items)
- writes rt0 `0x3081e0000` 1920x1080 R8Unorm
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P429 draw: D9985..D(indexed)10306 (322 items)
- writes depth `0x2ff4d0000` 2048x2048 D32Sfloat
- ps: 0x1318ddd4 x144, 0x34a07399 x120, 0x9e3f3a71 x28, 0x9ddf3a70 x10, 0x586682de x7, 0x5b52b78 x6, +4 more
- vs: 0x6df3789c x127, 0x47b0694b x79, 0xa059403b x28, 0xc01162f7 x25, +16 more
- reads: `0x2e9245800` 256x512 Bc3UnormBlock; `0x2e2b61000` 256x256 Bc3UnormBlock; `0x2e8c30800` 512x512 Bc3UnormBlock; `0x2e90eb800` 512x512 Bc3UnormBlock; `0x2e9095000` 512x512 Bc3UnormBlock; `0x2e29b4800` 128x256 Bc3UnormBlock; `0x2e79ef000` 512x512 Bc3UnormBlock; `0x2e185e300` 256x64 Bc3UnormBlock; `0x2e30ea800` 256x256 Bc3UnormBlock; `0x2e82d6800` 512x512 Bc3UnormBlock; `0x2e9b2b400` 1024x1024 Bc1RgbaUnormBlock; `0x24bf9d000` 64x64 R8Unorm; +13 more

## P430 draw: D10307..D10307 (1 items)
- ps: 0x1318ddd4
- vs: 0x64c4e883

## P431 draw: D10308..D10308 (1 items)
- writes rt0 `0x3081e0000` 1920x1080 R8Unorm
- ps: 0x9dc08a71
- vs: 0xc9640a36
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P427; `0x2ff4d0000` 2048x2048 D32Sfloat <- P429

## P432 draw: D(indexed)10309..D(indexed)10311 (3 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xe59a987f x2, 0xb585d534
- vs: 0xc850f1cb x2, 0x4ada9d63
- reads: `0x2e9b2b400` 1024x1024 Bc1RgbaUnormBlock; `0x2ff4d0000` 2048x2048 D32Sfloat <- P429; `0x258a42000` 64x64 R16G16Unorm; `0x258a2bc00` 64x64 R16G16Unorm; `0x2d3fda000` 1024x1024 Bc1RgbaUnormBlock

## P433 draw: D10312..D(indexed)10809 (498 items)
- writes depth `0x2ff4d0000` 2048x2048 D32Sfloat
- ps: 0x1318ddd4 x249, 0x34a07399 x120, 0x9e3f3a71 x57, 0x9ddf3a70 x42, 0x5b6d5437 x19, 0x586682de x7, +3 more
- vs: 0x47b0694b x132, 0x6df3789c x127, 0xc01162f7 x89, 0xa059403b x57, +12 more
- reads: `0x2a47ff000` 256x256 Bc3UnormBlock; `0x2a47d2000` 256x256 Bc3UnormBlock; `0x2a452f000` 256x256 Bc3UnormBlock; `0x2e9245800` 256x512 Bc3UnormBlock; `0x2a4d8e800` 512x256 Bc3UnormBlock; `0x2a4436000` 128x512 Bc3UnormBlock; `0x2e97e8000` 512x512 Bc3UnormBlock; `0x2e2b61000` 256x256 Bc3UnormBlock; `0x2e2f55800` 256x256 Bc3UnormBlock; `0x2e8c30800` 512x512 Bc3UnormBlock; `0x2a5789800` 512x512 Bc3UnormBlock; `0x2e90eb800` 512x512 Bc3UnormBlock; +23 more

## P434 draw: D10810..D10810 (1 items)
- ps: 0x1318ddd4
- vs: 0x64c4e883

## P435 draw: D10811..D10811 (1 items)
- writes rt0 `0x3081e0000` 1920x1080 R8Unorm
- ps: 0x9dc08a71
- vs: 0xc9640a36
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P432; `0x2ff4d0000` 2048x2048 D32Sfloat <- P433

## P436 draw: D(indexed)10812..D(indexed)10814 (3 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xe59a987f x2, 0xb585d534
- vs: 0xc850f1cb x2, 0x4ada9d63
- reads: `0x2e9b2b400` 1024x1024 Bc1RgbaUnormBlock; `0x2ff4d0000` 2048x2048 D32Sfloat <- P433; `0x258a42000` 64x64 R16G16Unorm; `0x258a2bc00` 64x64 R16G16Unorm; `0x2d3fda000` 1024x1024 Bc1RgbaUnormBlock

## P437 draw: D10815..D(indexed)11856 (1042 items)
- writes depth `0x2ff4d0000` 2048x2048 D32Sfloat
- ps: 0x1318ddd4 x906, 0x9e3f3a71 x64, 0x9ddf3a70 x50, 0x5b6d5437 x17, 0x53886871 x3, 0xfa2ea78e, +1 more
- vs: 0x47b0694b x396, 0x4ada9d63 x255, 0xc01162f7 x210, 0xa059403b x64, +10 more
- reads: `0x2a47ff000` 256x256 Bc3UnormBlock; `0x2a47d2000` 256x256 Bc3UnormBlock; `0x2a452f000` 256x256 Bc3UnormBlock; `0x2e9245800` 256x512 Bc3UnormBlock; `0x2a4d8e800` 512x256 Bc3UnormBlock; `0x2a5dc0000` 256x256 Bc3UnormBlock; `0x2a5d66000` 256x256 Bc3UnormBlock; `0x2e32ee000` 512x128 Bc3UnormBlock; `0x2a4436000` 128x512 Bc3UnormBlock; `0x2e97e8000` 512x512 Bc3UnormBlock; `0x2e8c30800` 512x512 Bc3UnormBlock; `0x2e8430800` 512x512 Bc3UnormBlock; +22 more

## P438 draw: D11857..D11857 (1 items)
- ps: 0x1318ddd4
- vs: 0x64c4e883

## P439 draw: D11858..D11858 (1 items)
- writes rt0 `0x3081e0000` 1920x1080 R8Unorm
- ps: 0x624af48a
- vs: 0xc9640a36
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P436; `0x2ff4d0000` 2048x2048 D32Sfloat <- P437

## P440 draw: D(indexed)11859..D(indexed)11861 (3 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xe59a987f x2, 0xb585d534
- vs: 0xc850f1cb x2, 0x4ada9d63
- reads: `0x2e9b2b400` 1024x1024 Bc1RgbaUnormBlock; `0x2ff4d0000` 2048x2048 D32Sfloat <- P437; `0x258a42000` 64x64 R16G16Unorm; `0x258a2bc00` 64x64 R16G16Unorm; `0x2d3fda000` 1024x1024 Bc1RgbaUnormBlock

## P441 draw: D11862..DI11863 (2 items)
- writes rt0 `0x304eb0000` 512x512 R16Sfloat
- ps: 0xfa2ea78e, 0x872a8528
- vs: 0xfd2a358b, 0x6907fa82
- reads: `0x2ff4d0000` 2048x2048 D32Sfloat <- P437

## P442 draw: D11864..D11864 (1 items)
- writes rt0 `0x3081e0000` 1920x1080 R8Unorm
- ps: 0x3f0d3b6
- vs: 0x27f5da3d
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P440; `0x304eb0000` 512x512 R16Sfloat <- P441

## P443 compute: C11865..C11865 (1 items)
- cs: 0xce1675e0
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P440; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P440; `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x3081e0000` 1920x1080 R8Unorm <- P442; `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P426; `0x308420000` 1920x1080 R8Unorm; `0x273279100` 8x8 R16G16B16A16Sfloat; `0x2fbe00000` 1920x1080 R16G16B16A16Sfloat <- P405; `0x2edac1100` 32x32 R16G16Unorm; `0x2ee252000` 256x256 Bc6HUfloatBlock; `0x2d1d80000` 256x256 Bc6HUfloatBlock; `0x2f948a000` 512x1 Bc1RgbaSrgbBlock; +3 more

## P444 draw: D11866..D11866 (1 items)
- writes rt0 `0x304f30000` 960x540 R16G16B16A16Sfloat
- ps: 0xc0edcaf3
- vs: 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P440; `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat <- P443

## P445 draw: D11867..D11867 (1 items)
- writes rt0 `0x2ff050000` 480x270 R16G16B16A16Sfloat
- ps: 0x1bb30935
- vs: 0xb94242a8
- reads: `0x304f30000` 960x540 R16G16B16A16Sfloat <- P444

## P446 draw: D11868..D11868 (1 items)
- writes rt0 `0x2fef10000` 480x270 R16G16B16A16Sfloat
- ps: 0x204f45fe
- vs: 0xb94242a8
- reads: `0x2ff050000` 480x270 R16G16B16A16Sfloat <- P445; `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x3080a0000` 480x270 R16G16B16A16Sfloat

## P447 draw: D11869..D11869 (1 items)
- writes rt0 `0x3080a0000` 480x270 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2fef10000` 480x270 R16G16B16A16Sfloat <- P446

## P448 draw: D11870..D11870 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0xdac9874d
- vs: 0xb94242a8
- reads: `0x2ff050000` 480x270 R16G16B16A16Sfloat <- P445; `0x2fef10000` 480x270 R16G16B16A16Sfloat <- P446

## P449 draw: D11871..D11871 (1 items)
- writes rt0 `0x2fef10000` 480x270 R16G16B16A16Sfloat
- ps: 0xd5da1f3b
- vs: 0xb94242a8
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P448

## P450 draw: D11872..D11872 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0xd5da1f3b
- vs: 0xb94242a8
- reads: `0x2fef10000` 480x270 R16G16B16A16Sfloat <- P449

## P451 draw: D11873..D(indexed)14717 (2845 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x6353e48b x2810, 0x6f3cd2c9 x11, 0xfbc52168 x4, 0x53c1bb7f x4, 0x1325321e x3, 0xaf973bc0 x2, +8 more
- vs: 0xbeb7156 x2810, 0x44248dd8 x14, 0xdd6806a1 x11, 0xf43759e5 x4, +3 more
- reads: `0x2fa610000` 1920x1080 R16G16B16A16Unorm <- P421; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P440; `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P450; `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat <- P443; `0x2e9b2b400` 1024x1024 Bc1RgbaUnormBlock; `0x2e0c11d00` 128x128 Bc1RgbaUnormBlock; `0x2ee252000` 256x256 Bc6HUfloatBlock; `0x2d1d80000` 256x256 Bc6HUfloatBlock; `0x2f9052000` 256x256 Bc6HUfloatBlock; `0x2f9322000` 256x256 Bc1RgbaSrgbBlock; `0x2f948a000` 512x1 Bc1RgbaSrgbBlock; `0x273279100` 8x8 R16G16B16A16Sfloat; +218 more

## P452 draw: D14718..D14718 (1 items)
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P453 draw: D14719..DI(indexed)14774 (56 items)
- writes rt0 `0x2ff2d0000` 480x270 R16G16B16A16Sfloat
- ps: 0x57c0c46b x55, 0xfa2ea78e
- vs: 0xe90701f9 x55, 0xfd2a358b
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P451; `0x2e246f000` 256x256 Bc5UnormBlock; `0x2e7c87000` 512x512 Bc5UnormBlock

## P454 draw: D14775..D14775 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0x4aa7c29f
- vs: 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P451

## P455 draw: D14776..D14776 (1 items)
- writes rt0 `0x308090000` 240x135 R8Unorm
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P454

## P456 draw: D14777..D14777 (1 items)
- writes rt0 `0x2ff190000` 240x135 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x308090000` 240x135 R8Unorm <- P455

## P457 draw: D14778..D14778 (1 items)
- writes rt0 `0x308090000` 240x135 R8Unorm
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff190000` 240x135 R16G16B16A16Sfloat <- P456

## P458 draw: D14779..D14779 (1 items)
- writes rt0 `0x307980000` 480x270 R16G16B16A16Sfloat
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P459 draw: D14780..D(indexed)14810 (31 items)
- writes depth `0x307e00000` 480x270 D32Sfloat
- ps: 0x1318ddd4 x17, 0x9e3f3a71 x7, 0x9ddf3a70 x6, 0xfa2ea78e
- vs: 0xc01162f7 x9, 0xa059403b x7, 0x10d037fb x6, 0x47b0694b x6, +3 more
- reads: `0x2e5de1000` 512x512 Bc3UnormBlock; `0x2eb3d6800` 1024x1024 Bc3UnormBlock; `0x2e84dd800` 512x512 Bc3UnormBlock

## P460 draw: D(indexed)14811..D15150 (340 items)
- writes rt0 `0x307980000` 480x270 R16G16B16A16Sfloat
- writes depth `0x307e00000` 480x270 D32Sfloat
- ps: 0xc8034cb3 x339, 0x6c643e7d
- vs: 0xfc0b59e x339, 0xcfafd166
- reads: `0x2c19d2000` 512x1024 Bc6HUfloatBlock; `0x2cdbd0000` 1024x1024 Bc6HUfloatBlock; `0x2c9520000` 1024x1024 Bc6HUfloatBlock; `0x2ca670000` 1024x1024 Bc6HUfloatBlock; `0x2be72e000` 512x512 Bc6HUfloatBlock; `0x2c03d0000` 512x1024 Bc6HUfloatBlock; `0x2be7d6000` 512x512 Bc6HUfloatBlock; `0x2c192a000` 512x1024 Bc6HUfloatBlock; `0x2c9110000` 1024x1024 Bc6HUfloatBlock; `0x2c8d20000` 1024x1024 Bc6HUfloatBlock; `0x2cb670000` 1024x1024 Bc6HUfloatBlock; `0x2cebd0000` 1024x1024 Bc6HUfloatBlock; +63 more

## P461 draw: D15151..D15151 (1 items)
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P462 draw: D15152..D15152 (1 items)
- writes rt0 `0x307980000` 480x270 R16G16B16A16Sfloat
- ps: 0x2b2522ff
- vs: 0xa743d220
- reads: `0x307e00000` 480x270 D32Sfloat <- P460; `0x2d1eae000` 32x32 Bc6HUfloatBlock; `0x307980000` 480x270 R16G16B16A16Sfloat <- P460

## P463 draw: D15153..D15153 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x307980000` 480x270 R16G16B16A16Sfloat <- P462

## P464 draw: D15154..D15154 (1 items)
- writes rt0 `0x307980000` 480x270 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P463

## P465 draw: D(indexed)15155..D(indexed)15155 (1 items)
- writes rt0 `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x29c851e0
- vs: 0x74c1d309
- reads: `0x258a2bc00` 64x64 R16G16Unorm; `0x2ff2d0000` 480x270 R16G16B16A16Sfloat <- P453; `0x258a42000` 64x64 R16G16Unorm; `0x2f9522000` 512x512 R16G16B16A16Sfloat <- P420; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P451; `0x273278500` 8x8 R16G16B16A16Sfloat; `0x307980000` 480x270 R16G16B16A16Sfloat <- P464; `0x2edac1100` 32x32 R16G16Unorm; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P440; `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P451

## P466 draw: D(indexed)15156..D(indexed)15156 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xa310f0fe
- vs: 0x4ada9d63
- reads: `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat <- P465

## P467 draw: D15157..D15157 (1 items)
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P468 draw: D15158..D15158 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0xf3ce73fa
- vs: 0x36d2821f
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P466; `0x308090000` 240x135 R8Unorm <- P457; `0x2d1eae000` 32x32 Bc6HUfloatBlock; `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P466

## P469 draw: D(indexed)15159..D(indexed)15260 (102 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x96f2b35d x38, 0x9274062c x30, 0xdc01c60a x28, 0x55ca89d x2, 0x7d9e9869 x2, 0xf3b3de27, +1 more
- vs: 0x24696f08 x38, 0x390e612d x33, 0x1e5c4892 x28, 0xcedecbb0 x3
- reads: `0x2d6634e00` 1x1 R8G8B8A8Unorm; `0x2e6ee4800` 512x512 Bc5UnormBlock; `0x2dfd25f00` 1x1 Bc1RgbaUnormBlock; `0x2ee252000` 256x256 Bc6HUfloatBlock; `0x2d1d80000` 256x256 Bc6HUfloatBlock; `0x2f9052000` 256x256 Bc6HUfloatBlock; `0x2f9322000` 256x256 Bc1RgbaSrgbBlock; `0x2f948a000` 512x1 Bc1RgbaSrgbBlock; `0x2ff4d0000` 2048x2048 D32Sfloat <- P437; `0x2edac1100` 32x32 R16G16Unorm; `0x2dfd62800` 1x1 R8G8B8A8Unorm; `0x273278500` 8x8 R16G16B16A16Sfloat; +34 more

## P470 draw: D15261..D15261 (1 items)
- writes rt0 `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P471 draw: D(indexed)15262..D(indexed)15265 (4 items)
- writes rt0 `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xcc6d8104 x2, 0x1540dfa9 x2
- vs: 0xf43759e5 x2, 0x655537ec x2
- reads: `0x2e9b2b400` 1024x1024 Bc1RgbaUnormBlock; `0x2e0c11d00` 128x128 Bc1RgbaUnormBlock; `0x2ee252000` 256x256 Bc6HUfloatBlock; `0x2d1d80000` 256x256 Bc6HUfloatBlock; `0x2f9052000` 256x256 Bc6HUfloatBlock; `0x2f9322000` 256x256 Bc1RgbaSrgbBlock; `0x2f948a000` 512x1 Bc1RgbaSrgbBlock; `0x2e1c24400` 256x256 Bc1RgbaUnormBlock; `0x273279100` 8x8 R16G16B16A16Sfloat; `0x2e4b83800` 512x512 Bc4UnormBlock; `0x2d6632d00` 7x2 R16G16B16A16Sfloat; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P440; +6 more

## P472 draw: D(indexed)15266..D(indexed)15267 (2 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x86bb04f5 x2
- vs: 0x60ae19ac x2
- reads: `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat <- P471; `0x2d1eae000` 32x32 Bc6HUfloatBlock; `0x308090000` 240x135 R8Unorm <- P457

## P473 draw: D(indexed)15268..D(indexed)15269 (2 items)
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x82e918c2 x2
- vs: 0x4bac456a x2
- reads: `0x2fdde0000` 1920x1080 R16G16B16A16Sfloat <- P471

## P474 draw: D(indexed)15270..D(indexed)15272 (3 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0x5088f013 x3
- vs: 0xae048070 x3
- reads: `0x2d7bbb800` 128x128 Bc1RgbaSrgbBlock; `0x26b200000` 1920x1080 D32SfloatS8Uint <- P473; `0x2d7bb7800` 128x128 Bc1RgbaSrgbBlock

## P475 draw: DI15273..DI15273 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0x24dad4be
- vs: 0xbbd2d927
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P474; `0x272304500` 64x64 R8G8B8A8Unorm; `0x271278500` 512x512 Bc3UnormBlock; `0x2717d4500` 256x256 Bc3UnormBlock; `0x271d44500` 128x128 Bc3UnormBlock; `0x2ff4d0000` 2048x2048 D32Sfloat <- P437; `0x2d1eae000` 32x32 Bc6HUfloatBlock; `0x308090000` 240x135 R8Unorm <- P457

## P476 draw: D15274..D(indexed)15305 (32 items)
- writes depth `0x304a20000` 1024x1024 D32Sfloat
- ps: 0x1318ddd4 x29, 0x9ddf3a70 x2, 0xebb91ff5
- vs: 0x5308c1ea x15, 0xc01162f7 x10, 0x10d037fb x2, 0x47b0694b x2, +2 more
- reads: `0x2e1a6e300` 128x128 Bc3UnormBlock

## P477 draw: D15306..D15306 (1 items)
- ps: 0x1318ddd4
- vs: 0x64c4e883

## P478 draw: D15307..D15307 (1 items)
- writes rt0 `0x3059b0000` 1920x1080 R16G16Sfloat
- ps: 0x2bb2320e
- vs: 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P474

## P479 draw: D(indexed)15308..D(indexed)15425 (118 items)
- writes rt0 `0x3059b0000` 1920x1080 R16G16Sfloat
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xc0f320ff x118
- vs: 0x4e5c89c3 x43, 0x4630058a x40, 0xc6da4d56 x14, 0x48fa2c3b x11, +4 more

## P480 draw: D15426..D15426 (1 items)
- writes rt0 `0x304f30000` 960x540 R16G16B16A16Sfloat
- ps: 0x3bc5b0b1
- vs: 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P479; `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P475

## P481 draw: D15427..D15427 (1 items)
- writes rt0 `0x2fdde0000` 960x540 R16G16B16A16Sfloat
- ps: 0x6ad2f056
- vs: 0xb94242a8
- reads: `0x304f30000` 960x540 R16G16B16A16Sfloat <- P480

## P482 draw: D15428..D15428 (1 items)
- writes rt0 `0x304f30000` 960x540 R16G16B16A16Sfloat
- ps: 0x6ad2f056
- vs: 0xb94242a8
- reads: `0x2fdde0000` 960x540 R16G16B16A16Sfloat <- P481

## P483 draw: D15429..D15429 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0xf47f183e
- vs: 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P479; `0x304f30000` 960x540 R16G16B16A16Sfloat <- P482

## P484 draw: D15430..D15430 (1 items)
- writes rt0 `0x304f30000` 960x540 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P483

## P485 draw: D15431..D15431 (1 items)
- writes rt0 `0x2fdde0000` 960x540 R16G16B16A16Sfloat
- ps: 0xa0b195ed
- vs: 0xb94242a8
- reads: `0x3059b0000` 1920x1080 R16G16Sfloat <- P479

## P486 draw: D15432..D15432 (1 items)
- writes depth `0x3053b0000` 960x540 D32Sfloat
- ps: 0x9f350c18
- vs: 0xb94242a8
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P479

## P487 draw: D15433..D15433 (1 items)
- writes rt0 `0x2fa608000` 48x27 R16G16Sfloat
- ps: 0x57128c6d
- vs: 0xb94242a8
- reads: `0x2fdde0000` 960x540 R16G16B16A16Sfloat <- P485

## P488 draw: D15434..D15434 (1 items)
- writes rt0 `0x307980000` 960x540 R16G16B16A16Sfloat
- ps: 0xae9a2520
- vs: 0xb94242a8
- reads: `0x2fa608000` 48x27 R16G16Sfloat <- P487; `0x304f30000` 960x540 R16G16B16A16Sfloat <- P484; `0x2fdde0000` 960x540 R16G16B16A16Sfloat <- P485; `0x24bf9d000` 64x64 R8Unorm; `0x3053b0000` 960x540 D32Sfloat <- P486

## P489 draw: D15435..D15435 (1 items)
- writes rt0 `0x304f30000` 960x540 R16G16B16A16Sfloat
- ps: 0xae9a2520
- vs: 0xb94242a8
- reads: `0x2fa608000` 48x27 R16G16Sfloat <- P487; `0x307980000` 960x540 R16G16B16A16Sfloat <- P488; `0x2fdde0000` 960x540 R16G16B16A16Sfloat <- P485; `0x24bf9d000` 64x64 R8Unorm; `0x3053b0000` 960x540 D32Sfloat <- P486

## P490 draw: D15436..D15436 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0x5acb9dad
- vs: 0xb94242a8
- reads: `0x3059b0000` 1920x1080 R16G16Sfloat <- P479; `0x304f30000` 960x540 R16G16B16A16Sfloat <- P489

## P491 draw: D15437..D15437 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0x87ad72dc
- vs: 0x102f9b6b
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P479; `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P490

## P492 draw: D15438..D15438 (1 items)
- writes rt0 `0x2fef10000` 480x270 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P491

## P493 draw: D15439..D15439 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2fef10000` 480x270 R16G16B16A16Sfloat <- P492

## P494 draw: D15440..D15440 (1 items)
- writes rt0 `0x2ff190000` 240x135 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P493

## P495 draw: D15441..D15441 (1 items)
- writes rt0 `0x2ff1f0000` 240x135 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff190000` 240x135 R16G16B16A16Sfloat <- P494

## P496 draw: D15442..D15442 (1 items)
- writes rt0 `0x2ff190000` 240x135 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff1f0000` 240x135 R16G16B16A16Sfloat <- P495

## P497 draw: D15443..D15443 (1 items)
- writes rt0 `0x2ff250000` 120x67 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2ff190000` 240x135 R16G16B16A16Sfloat <- P496

## P498 draw: D15444..D15444 (1 items)
- writes rt0 `0x2ff270000` 120x67 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff250000` 120x67 R16G16B16A16Sfloat <- P497

## P499 draw: D15445..D15445 (1 items)
- writes rt0 `0x2ff250000` 120x67 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff270000` 120x67 R16G16B16A16Sfloat <- P498

## P500 draw: D15446..D15446 (1 items)
- writes rt0 `0x2ff290000` 60x33 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2ff250000` 120x67 R16G16B16A16Sfloat <- P499

## P501 draw: D15447..D15447 (1 items)
- writes rt0 `0x2ff2a0000` 60x33 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff290000` 60x33 R16G16B16A16Sfloat <- P500

## P502 draw: D15448..D15448 (1 items)
- writes rt0 `0x2ff290000` 60x33 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff2a0000` 60x33 R16G16B16A16Sfloat <- P501

## P503 draw: D15449..D15449 (1 items)
- writes rt0 `0x2ff2b0000` 30x16 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2ff290000` 60x33 R16G16B16A16Sfloat <- P502

## P504 draw: D15450..D15450 (1 items)
- writes rt0 `0x2ff2c0000` 30x16 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff2b0000` 30x16 R16G16B16A16Sfloat <- P503

## P505 draw: D15451..D15451 (1 items)
- writes rt0 `0x2ff2b0000` 30x16 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff2c0000` 30x16 R16G16B16A16Sfloat <- P504

## P506 draw: D15452..D15452 (1 items)
- writes rt0 `0x2fedd0000` 480x270 R16G16B16A16Sfloat
- ps: 0xeadaa935
- vs: 0x4ab7830a
- reads: `0x2ff290000` 60x33 R16G16B16A16Sfloat <- P502; `0x2ff190000` 240x135 R16G16B16A16Sfloat <- P496; `0x2ff250000` 120x67 R16G16B16A16Sfloat <- P499; `0x2ff2b0000` 30x16 R16G16B16A16Sfloat <- P505

## P507 draw: D15453..D15453 (1 items)
- writes rt0 `0x2ff190000` 240x135 R16G16B16A16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P506

## P508 draw: D15454..D15454 (1 items)
- writes rt0 `0x2ff1f0000` 240x135 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff190000` 240x135 R16G16B16A16Sfloat <- P507

## P509 draw: D15455..D15455 (1 items)
- writes rt0 `0x2ff190000` 240x135 R16G16B16A16Sfloat
- ps: 0x6d29fb0f
- vs: 0xf836f715
- reads: `0x2ff1f0000` 240x135 R16G16B16A16Sfloat <- P508

## P510 draw: D15456..D15456 (1 items)
- writes rt0 `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat
- ps: 0xa291d5b2
- vs: 0xb94242a8
- reads: `0x2eca80000` 1024x1024 Bc6HUfloatBlock; `0x2ff190000` 240x135 R16G16B16A16Sfloat <- P509

## P511 draw: D15457..DI(indexed)15473 (17 items)
- writes rt0 `0x2ff2d0000` 480x270 R16G16B16A16Sfloat
- ps: 0x49724ebb x16, 0xfa2ea78e
- vs: 0xe90701f9 x16, 0xfd2a358b
- reads: `0x26b200000` 1920x1080 D32SfloatS8Uint <- P479; `0x2e1a74b00` 128x128 Bc5UnormBlock; `0x2e03e8500` 32x32 Bc5UnormBlock

## P512 compute: C15474..C15474 (1 items)
- cs: 0xa8b68717
- reads: `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P506; `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P510

## P513 draw: D15475..D15475 (1 items)
- writes rt0 `0x2f9e10000` 1920x1080 R8G8B8A8Unorm
- ps: 0x46335d73
- vs: 0xeac4ed47
- reads: `0x2ff2d0000` 480x270 R16G16B16A16Sfloat <- P511; `0x2fcdf0000` 1920x1080 R16G16B16A16Sfloat <- P510; `0x2fedd0000` 480x270 R16G16B16A16Sfloat <- P506; `0x271268c00` 4x4 R8G8B8A8Unorm; `0x24bf9d000` 64x64 R8Unorm

## P514 draw: D15476..D15477 (2 items)
- writes rt0 `0x3061d8000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xabc3c768, 0x961c93ba
- vs: 0xb9758f18, 0x309ba975
- reads: `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P513; `0x3061d8000` 1920x1080 R8G8B8A8Unorm <- P400; `0x3061a8000` 160x560 R8G8Unorm; `0x271268800` 64x16 R8Unorm

## P515 draw: D15478..D15478 (1 items)
- writes rt0 `0x2fdde0000` 1920x1080 R8G8B8A8Unorm
- writes rt1 `0x308d40000` 1920x1080 R16Sfloat
- ps: 0x947b9a11
- vs: 0xbc467d9c
- reads: `0x3061d8000` 1920x1080 R8G8B8A8Unorm <- P514; `0x3059b0000` 1920x1080 R16G16Sfloat <- P479; `0x2f9e10000` 1920x1080 R8G8B8A8Unorm <- P513

## P516 draw: D15479..D15479 (1 items)
- writes rt0 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- ps: 0xa6d23116
- vs: 0xb94242a8
- reads: `0x3059b0000` 1920x1080 R16G16Sfloat <- P479; `0x308d40000` 1920x1080 R16Sfloat <- P515; `0x2fdde0000` 1920x1080 R8G8B8A8Unorm <- P515; `0x3071c8000` 1920x1080 R16Sfloat; `0x3069d0000` 1920x1080 R8G8B8A8Unorm

## P517 draw: D15480..D15480 (1 items)
- writes rt0 `0x3069d0000` 1920x1080 R8G8B8A8Unorm
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x2fdde0000` 1920x1080 R8G8B8A8Unorm <- P515

## P518 draw: D15481..D15481 (1 items)
- writes rt0 `0x3071c8000` 1920x1080 R16Sfloat
- ps: 0xbb06bcb3
- vs: 0xb94242a8
- reads: `0x308d40000` 1920x1080 R16Sfloat <- P515

## P519 draw: D(indexed)15482..D(indexed)15545 (64 items)
- writes rt0 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xbe56cb47 x64
- vs: 0x32413a0c x64
- reads: `0x2e36d6000` 256x256 Bc3UnormBlock; `0x2e1a0cb00` 128x128 Bc3UnormBlock; `0x2e38ae800` 256x256 Bc3UnormBlock; `0x2d6514000` 256x256 Bc3UnormBlock; `0x2e38f2000` 256x256 Bc3UnormBlock

## P520 draw: D15546..D15546 (1 items)
- writes rt0 `0x2fcdf0000` 768x768 R8G8B8A8Unorm
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P521 draw: D15547..D15547 (1 items)
- writes depth `0x26b200000` 768x768 D32SfloatS8Uint
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P522 draw: D(indexed)15548..D(indexed)15590 (43 items)
- writes rt0 `0x2fcdf0000` 768x768 R8G8B8A8Unorm
- writes depth `0x26b200000` 768x768 D32SfloatS8Uint
- ps: 0xb29fde6e x42, 0x71db4d73
- vs: 0x631ae046 x28, 0xb4a8ad8e x15
- reads: `0x2e47e8000` 512x512 Bc1RgbaUnormBlock; `0x2d80e1800` 1x1 R8G8B8A8Unorm; `0x2d80e0300` 1x1 R8G8B8A8Unorm; `0x2e483e800` 512x512 Bc1RgbaUnormBlock; `0x2d80e1e00` 1x1 R8G8B8A8Unorm; `0x2d80e1b00` 1x1 R8G8B8A8Unorm; `0x2d80e1500` 1x1 R8G8B8A8Unorm; `0x2d80e1900` 1x1 R8G8B8A8Unorm; `0x2e47bcc00` 512x512 Bc1RgbaUnormBlock; `0x2e2f82800` 256x256 Bc3UnormBlock; `0x2e22da000` 256x256 Bc3UnormBlock; `0x2e22ad000` 256x256 Bc3UnormBlock; +28 more

## P523 draw: D15591..D15591 (1 items)
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xfa2ea78e
- vs: 0xfd2a358b

## P524 draw: D(indexed)15592..D(indexed)15613 (22 items)
- writes rt0 `0x26bd70000` 1920x1080 R8G8B8A8Unorm
- writes depth `0x26b200000` 1920x1080 D32SfloatS8Uint
- ps: 0xbe56cb47 x19, 0x6d2a1dcf x2, 0xb4ee2395
- vs: 0x32413a0c x14, 0xcb864a77 x5, 0xb4a8ad8e x2, 0x737e06bd
- reads: `0x2e39bc800` 256x256 Bc3UnormBlock; `0x2dba3b000` 512x256 Bc3UnormBlock; `0x2e7a71800` 512x64 Bc3UnormBlock; `0x2e3402000` 512x128 Bc3UnormBlock; `0x2e345e000` 512x128 Bc3UnormBlock; `0x2e8a80000` 512x512 Bc3UnormBlock; `0x2db7dd800` 512x512 Bc3UnormBlock; `0x2e8271800` 512x64 Bc3UnormBlock; `0x2e20d8000` 256x256 Bc1RgbaUnormBlock; `0x2e3447000` 512x128 Bc3UnormBlock; `0x2e0bc7100` 128x128 Bc1RgbaUnormBlock; `0x2e0d6ed00` 64x64 Bc3UnormBlock; +10 more

## P525 draw: D15614..D15614 (1 items)
- writes rt0 `0x26c568000` 1920x1080 R8G8B8A8Unorm
- ps: 0x529286b5
- vs: 0xeac4ed47
- reads: `0x26bd70000` 1920x1080 R8G8B8A8Unorm <- P524
