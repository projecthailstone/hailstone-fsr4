# AMD FSR 4 for Hailstone

An upscaler add-on for [Hailstone](https://github.com/projecthailstone/hailstone-client): AMD FSR 4, AMD's
machine-learned upscaler, in place of Hailstone's own upscalers. It is built against Hailstone's
`sdk/hailstone_upscaler.h`. What runs FSR 4 depends on the system:

- **Windows x64**: AMD's signed FSR runtime (`amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll`,
  FidelityFX SDK 2.4.0), shipped beside the add-on. It runs on **AMD Radeon RX 7000 and 9000** (and the Ryzen APUs
  AMD lists) only, because AMD's FSR 4 runs nowhere else.
- **Linux x64 and arm64**: AMD ships no Linux runtime, so the add-on ships `libfsr4vk.so`, built here from
  [Vela](https://github.com/zrprod9-cmyk/vela)'s FSR 4 provider ([fsr4vk](https://github.com/dvj5411/fsr4vk) with
  Vela's changes; GPL-3.0). It runs AMD's FSR 4.1.1 INT8 network with portable shaders on **any GPU** whose Vulkan
  driver has what it needs: `VK_EXT_mutable_descriptor_type`, `VK_EXT_descriptor_buffer`,
  `VK_KHR_compute_shader_derivatives`, 8- and 16-bit shader types, integer dot products, buffer device addresses and
  subgroup size control.

On a GPU it cannot run on, Hailstone uses its own AMD FSR 3.1 instead, and its log says why.

## Install

1. On Hailstone's login screen, open **Add-ons**, paste `https://github.com/projecthailstone/hailstone-fsr4` and
   press Look, then Install.
2. In the game, **Options > Graphics > Upscaler**: pick **AMD FSR 4**.
3. Restart the game. Upscale Quality and Render Scale work as they do with AMD FSR 3.1. Upscale Sharpening is FSR's
   own on Windows; on Linux FSR 4 does not sharpen, and Hailstone's sharpening runs after it.

## On Linux

- The output can be at most 3840x2160, and the render size no smaller than 64x64. Outside that, Hailstone uses
  AMD FSR 3.1.
- At render scales under 50 % (FSR's Ultra Performance), FSR 4 leaves a few stray dark pixels at high-contrast edges
  (foliage against the sky). From 50 % up there are few or none.
- It does not use Hailstone's reactive mask (particles and spell effects): fsr4vk does not read one.
- AMD's runtime on Windows has FSR 4's FP8 model for the RX 9000; fsr4vk has the INT8 model only.

## Build

Windows x64, with MSVC or MSVC under Wine:

```sh
tools/fetch_sdk.sh                                  # what it needs of the FidelityFX SDK into third_party/ffx/
cmake -S . -B build-windows -DHAILSTONE_CLIENT_DIR=../hailstone-client
cmake --build build-windows                         # build-windows/dist/: what the add-on's package holds
```

Linux (needs git, python3 and zstd for the fetch, and the Vulkan loader `libvulkan.so.1` to link against):

```sh
tools/fetch_sdk.sh                                  # the FFX API headers
tools/fetch_fsr4vk.sh                               # Vela's provider at a pinned commit, put together in third_party/fsr4vk/
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DHAILSTONE_CLIENT_DIR=../hailstone-client
cmake --build build-linux                           # build-linux/dist/: fsr4.so, libfsr4vk.so, licences, SOURCE.md
```

For a test, copy `dist/` to `upscalers/fsr4/` in a Hailstone folder and start it with `--upscaler fsr4` (the zone
viewer) or `display.upscaler = fsr4` in `hailstone.ini`. On Linux, `FSR4_VK_LOG=1 FSR4_VK_LOG_PATH=<file>` makes
fsr4vk write its own log.

`tools/release.sh <version> [--publish]` builds all three platforms in Docker (Windows with MSVC under Wine, Linux in
the client's Ubuntu 24.04 images, arm64 under QEMU), packs and signs the add-on, writes the Linux packages'
corresponding source as `fsr4vk-source-<version>.tar.gz`, and uploads the release.

The Linux path's two compute shaders, `shaders/motion_rg.comp` (the motion copy fsr4vk reads) and
`shaders/edge_fill.comp` (the last column or row of an odd-sized output, which fsr4vk leaves unwritten), are compiled
into `src/*_spv.h` by `tools/gen_spirv.sh`; run it after changing one.

## Licence

This add-on's own code is MIT (`LICENSE`). On Windows, AMD's runtime is under the FidelityFX SDK's licence, shipped
with it as `FidelityFX-LICENSE.md`. On Linux, `libfsr4vk.so` is GPL-3.0, with AMD's FSR 4 shaders and weights under
AMD's MIT licence and other parts under theirs (`licenses/fsr4vk/`, `SOURCE.md`); its corresponding source is attached
to each release. See `THIRD_PARTY.md`. Hailstone's licence has an exception for add-ons built against its SDK.
