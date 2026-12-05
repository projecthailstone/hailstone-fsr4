# Source of libfsr4vk.so

`libfsr4vk.so` in this package is Vela's FSR 4 provider for Vulkan, built for Linux by the hailstone-fsr4 add-on.
It is under the GNU General Public License version 3 (`licenses/fsr4vk/GPL-3.0.txt`), with the parts listed below
under other licences. Its complete corresponding source is:

- **Vela's provider**: <https://github.com/zrprod9-cmyk/vela>, folder `provider/` at commit
  `c025843dcd441c9c4f6bf1ace669cb3b4583108e` (Vela 0.16.3). It holds fsr4vk (<https://github.com/dvj5411/fsr4vk>,
  commit `391f62b`) and Vela's changes to it, and its README says how they are put together.
- **What hailstone-fsr4 adds to build it for Linux**: <https://github.com/projecthailstone/hailstone-fsr4>, at the
  tag of this release: `tools/fetch_fsr4vk.sh` (puts the sources together as Vela's build does),
  `patches/0001-elf-embedded-assets.patch` (reads the embedded shaders and weights from an ELF library instead of
  Windows resources), `tools/embed_elf.py` and `CMakeLists.txt` (the build).
- The same sources are attached to each Linux release of the add-on as `fsr4vk-source-<version>.tar.gz`.

Other licences inside it (`licenses/fsr4vk/`):

- AMD's FSR 4.1.1 INT8 shaders and weights: AMD's MIT licence, as AMD's SDK licence lists the signed DLLs they come
  from (`AMD-FidelityFX-SDK-MIT.md`, which also says where they come from).
- The FFX API headers: AMD's MIT licence (`AMD-FidelityFX-SDK-2.0.0-MIT.md`).
- The SR4 skipped-frame kernels: GPL-2.0-or-later (`fsr4-sr4-kernels-GPL-2.0-or-later.txt`, `GPL-2.0.txt`).
- The Zstandard decoder: BSD (`Zstandard-BSD.txt`).

AMD, FidelityFX and FSR are trademarks of Advanced Micro Devices, Inc. Neither Vela, fsr4vk nor this add-on is
provided, sponsored or endorsed by AMD.
