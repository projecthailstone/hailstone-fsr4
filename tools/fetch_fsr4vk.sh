#!/usr/bin/env bash
# The Linux build's FSR 4: Vela's FSR 4 provider (fsr4vk with Vela's changes; github.com/zrprod9-cmyk/vela, provider/,
# GPL-3.0, AMD's FSR 4.1.1 INT8 and 4.1.2 Lite shaders and weights under AMD's MIT licence). Fetches provider/ at a
# pinned commit into third_party/vela/ and puts its sources together in third_party/fsr4vk/ as Vela's own
# provider/build/dll_build_prv.sh does (no FSR 4.0.2 material), plus this repository's patches/ and the assets
# embedded for an ELF build (tools/embed_elf.py). Neither folder is committed.
#
# Needs git, python3 and zstd on the host. The result does not depend on the target architecture.
set -euo pipefail
VELA_REPO=https://github.com/zrprod9-cmyk/vela.git
VELA_COMMIT=c025843dcd441c9c4f6bf1ace669cb3b4583108e # Vela 0.16.3, the provider Kettle Linux ships

here=$(cd "$(dirname "$0")/.." && pwd)
vela=$here/third_party/vela
out=$here/third_party/fsr4vk
# The generated assembly embeds absolute payload paths. Regenerate after a move.
stamp="$out $VELA_COMMIT $(cat "$here"/patches/*.patch "$here/tools/embed_elf.py" "$0" | sha256sum | cut -c1-16)"
[ -f "$out/.stamp" ] && [ "$(cat "$out/.stamp")" = "$stamp" ] && exit 0
for tool in git python3 zstd; do
  command -v "$tool" >/dev/null || { echo "fetch_fsr4vk.sh needs $tool" >&2; exit 1; }
done

if [ "$(git -C "$vela" rev-parse HEAD 2>/dev/null || true)" != "$VELA_COMMIT" ]; then
  rm -rf "$vela"
  git clone -q --filter=blob:none --no-checkout "$VELA_REPO" "$vela"
  git -C "$vela" sparse-checkout set provider plugin/assets/licenses
  git -C "$vela" -c advice.detachedHead=false checkout -q "$VELA_COMMIT"
fi
git -C "$vela" sparse-checkout set provider plugin/assets/licenses
[ "$(git -C "$vela" rev-parse HEAD)" = "$VELA_COMMIT" ] || { echo "third_party/vela is not at $VELA_COMMIT" >&2; exit 1; }

p=$vela/provider
rm -rf "$out"
cp -r "$p/fsr4vk" "$out"
cp "$p"/overlay/ov/{quality-context.hpp,vela-baked-pre.hpp,fsr411-recorder.hpp,fv_npu.hpp,fv_spv.hpp,vela-fast-spv.hpp,vela-v12-spv.hpp} \
  "$out/native/"
cp "$p/overlay/ov/fsr411-assets.py" "$out/tools/fsr411-assets.py"
cp "$p"/overlay/ov2/{fsr412lite-blobs.hpp,fsr412lite-context.hpp,vela_npu_abi.h,vela_npu_ext.h,vela_fg_abi.h} \
  "$p"/overlay/gen/{fsr412lite-npu-spv.hpp,fsr4fu-spv.hpp,fsr4sr4-spv.hpp} "$out/native/"
cp "$p/overlay/ov2/provider/ffx_vk_provider.cpp" "$out/provider/ffx_vk_provider.cpp"
find "$out" -type f \( -name "*.sh" -o -name "*.py" \) -print0 | xargs -0 sed -i 's/\r$//'
sed -i 's/\r$//' "$out/native/embedded-assets.hpp"
python3 -I "$p/build/prv_tools.py" "$out/tools" # Vela's edit: embed only the 4.1.1 bundle
for patch in "$here"/patches/*.patch; do
  patch -s -p1 -d "$out" < "$patch"
done

mkdir -p "$out/assets"
cp -r "$p/vela_assets/fsr411" "$out/assets/fsr411"
python3 -E -s "$out/tools/embed-general-assets.py" "$out/assets/general" "$out/embedded" --compression zstd
python3 -I "$here/tools/embed_elf.py" "$out/embedded"

# The notices the package carries beside the library (Vela's own set for this provider).
l=$vela/plugin/assets/licenses
mkdir -p "$out/notices"
cp "$l"/fsr4vk/{AMD-FidelityFX-SDK-MIT.md,AMD-FidelityFX-SDK-2.0.0-MIT.md,GPL-3.0.txt,Zstandard-BSD.txt} \
  "$l/fsr4-sr4-kernels-GPL-2.0-or-later.txt" "$l/GPL-2.0.txt" "$out/notices/"
echo "$stamp" > "$out/.stamp"
echo "fsr4vk sources (Vela ${VELA_COMMIT:0:8}) in $out"
