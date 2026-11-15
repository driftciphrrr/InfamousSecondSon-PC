AMD FSR SDK v2.4.0 (FidelityFX SDK), github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK tag v2.4.0.

Headers (MIT, LICENSE.txt), in the SDK's own layout (Kits/FidelityFX/...), as they include each
other by relative path:
  api/include              ffx_api.h, ffx_api_loader.h, ffx_api_types.h, vk/ffx_api_vk.h
  upscalers/include        ffx_upscale.h
  framegeneration/include  ffx_framegeneration.h, vk/ffx_api_framegeneration_vk.h

bin/ (not in git): AMD's signed Vulkan DLLs from Kits/FidelityFX/signedbin, under AMD's binary
redistribution licence (bin/LICENSE.md, shipped next to them):
  amd_fidelityfx_loader_vk.dll           what the game loads; it finds the two below next to the exe
  amd_fidelityfx_upscaler_vk.dll         FSR 4 upscaling (RX 7000/9000 and others the SDK lists),
                                         FSR 3.1 on other GPUs
  amd_fidelityfx_framegeneration_vk.dll  FSR frame generation and its swapchain

Before 2.0 the SDK was one amd_fidelityfx_vk.dll (v1.1.4, FSR 3.1).
