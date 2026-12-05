# Third-party software

| What | Where | Licence |
|---|---|---|
| AMD FidelityFX SDK 2.4.0, the FSR API headers (`api/include/`, `upscalers/include/ffx_upscale.h`) | compiled in, from `third_party/ffx/` (tools/fetch_sdk.sh) | MIT |
| AMD FidelityFX SDK 2.4.0, `amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll` (signed binaries) | Windows: shipped beside the provider in the add-on's package, unmodified | the SDK's `docs/license.md`, shipped as `FidelityFX-LICENSE.md` |
| Vela's FSR 4 provider (github.com/zrprod9-cmyk/vela, `provider/` at `c025843d`, Vela 0.16.3): fsr4vk (github.com/dvj5411/fsr4vk, `391f62b`) with Vela's changes | Linux: built as `libfsr4vk.so` (tools/fetch_fsr4vk.sh, CMakeLists.txt, `patches/`), shipped beside the provider | GPL-3.0 (`licenses/fsr4vk/GPL-3.0.txt`); corresponding source in each release (`SOURCE.md`) |
| ... in it: AMD's FSR 4.1.1 INT8 and 4.1.2 Lite shaders and weights | compiled into `libfsr4vk.so` | AMD's MIT licence (`licenses/fsr4vk/AMD-FidelityFX-SDK-MIT.md`, which says where they come from) |
| ... in it: the FFX API headers of FidelityFX SDK 2.0.0 | compiled into `libfsr4vk.so` | MIT (`licenses/fsr4vk/AMD-FidelityFX-SDK-2.0.0-MIT.md`) |
| ... in it: the SR4 skipped-frame kernels | compiled into `libfsr4vk.so` | GPL-2.0-or-later (`licenses/fsr4vk/fsr4-sr4-kernels-GPL-2.0-or-later.txt`) |
| ... in it: the Zstandard decoder | compiled into `libfsr4vk.so` | BSD-3-Clause (`licenses/fsr4vk/Zstandard-BSD.txt`) |
| Vulkan-Headers (vulkan-sdk-1.4.341.0) | compiled in, fetched by CMake | Apache-2.0 or MIT |
| Hailstone's `sdk/hailstone_upscaler.h` | compiled in, from a client checkout | MIT |

The SDK's licence file opens with AMD's binary licence (redistribution in binary form, unmodified, with its notices;
no reverse engineering) and then lists the signed Vulkan DLLs among the files under the MIT licence. Either way the
DLLs are shipped unmodified with the licence file beside them. Whether AMD means the signed DLLs to be MIT is still
to be confirmed with AMD.

The FSR 4 shaders and weights in `libfsr4vk.so` were taken by the fsr4vk and Vela projects from AMD's signed DLLs
(FidelityFX SDK 2.3.0's DX12 upscaler, translated to SPIR-V, and FSR SDK 2.4.0's Vulkan upscaler) and modified, and
rely on the same MIT listing. That is their account (`licenses/fsr4vk/AMD-FidelityFX-SDK-MIT.md`). This repository
holds none of that material: tools/fetch_fsr4vk.sh fetches it at build time.

`patches/0001-elf-embedded-assets.patch` changes fsr4vk's `native/embedded-assets.hpp` and is GPL-3.0 like it.

"AMD", "FidelityFX" and "FSR" are AMD's trademarks, used here only to say what the add-on runs. Neither Vela, fsr4vk
nor this add-on is provided, sponsored or endorsed by AMD.
