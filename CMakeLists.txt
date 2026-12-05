# AMD FSR 4 as a Hailstone upscaler add-on (README.md).
#   Windows x64: AMD's signed FSR runtime (tools/fetch_sdk.sh), AMD Radeon RX 7000 and 9000 only.
#   Linux (x64, arm64): Vela's FSR 4 provider (fsr4vk with Vela's changes, GPL-3.0; tools/fetch_fsr4vk.sh), built
#   here as libfsr4vk.so: FSR 4.1.1 INT8 on any GPU with the Vulkan features it needs.
cmake_minimum_required(VERSION 3.24)
project(hailstone-fsr4 VERSION 1.1.0 LANGUAGES CXX)

set(HAILSTONE_CLIENT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../hailstone-client" CACHE PATH
    "a Hailstone client checkout: sdk/hailstone_upscaler.h is taken from it")
set(FFX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx" CACHE PATH
    "what this needs of the FidelityFX SDK (tools/fetch_sdk.sh)")
set(FSR4VK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr4vk" CACHE PATH
    "Vela's FSR 4 provider, put together by tools/fetch_fsr4vk.sh (Linux)")
if(NOT EXISTS "${HAILSTONE_CLIENT_DIR}/sdk/hailstone_upscaler.h")
  message(FATAL_ERROR "no sdk/hailstone_upscaler.h in ${HAILSTONE_CLIENT_DIR} (set HAILSTONE_CLIENT_DIR)")
endif()
if(NOT EXISTS "${FFX_DIR}/upscalers/include/ffx_upscale.h")
  message(FATAL_ERROR "no FidelityFX SDK files in ${FFX_DIR}: run tools/fetch_sdk.sh (or set FFX_DIR)")
endif()

include(FetchContent)
FetchContent_Declare(VulkanHeaders
  GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
  GIT_TAG b5c8f996196ba4aa6d8f97e52b5d3b6e70f7e4e2 # vulkan-sdk-1.4.341.0, the client's
  SYSTEM)
FetchContent_MakeAvailable(VulkanHeaders)

add_library(fsr4 MODULE src/fsr4_upscaler.cpp)
set_target_properties(fsr4 PROPERTIES PREFIX "" CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_VISIBILITY_PRESET hidden)
target_include_directories(fsr4 PRIVATE "${HAILSTONE_CLIENT_DIR}/sdk" "${FFX_DIR}/api/include" "${FFX_DIR}/upscalers/include")
target_link_libraries(fsr4 PRIVATE Vulkan::Headers)
if(MSVC)
  target_compile_options(fsr4 PRIVATE /W4 /permissive-)
  target_compile_definitions(fsr4 PRIVATE NOMINMAX)
else()
  target_compile_options(fsr4 PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
endif()

# dist/: what the add-on's package holds.
set(FSR4_DIST "${CMAKE_BINARY_DIR}/dist")

if(WIN32)
  # The provider, AMD's loader and upscaler beside it, AMD's licence file.
  add_custom_command(TARGET fsr4 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FSR4_DIST}"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:fsr4>" "${FSR4_DIST}/"
    COMMAND ${CMAKE_COMMAND} -E copy "${FFX_DIR}/signedbin/amd_fidelityfx_loader_vk.dll" "${FSR4_DIST}/"
    COMMAND ${CMAKE_COMMAND} -E copy "${FFX_DIR}/signedbin/amd_fidelityfx_upscaler_vk.dll" "${FSR4_DIST}/"
    COMMAND ${CMAKE_COMMAND} -E copy "${FFX_DIR}/docs/license.md" "${FSR4_DIST}/FidelityFX-LICENSE.md"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${FSR4_DIST}/LICENSE.txt"
    VERBATIM)
else()
  if(NOT EXISTS "${FSR4VK_DIR}/embedded/embedded-assets.S")
    message(FATAL_ERROR "no fsr4vk sources in ${FSR4VK_DIR}: run tools/fetch_fsr4vk.sh (or set FSR4VK_DIR)")
  endif()
  enable_language(C)
  enable_language(ASM)
  # Vela's provider as its own build makes it (fsr4vk's tools/build-vulkan-provider-windows.sh, release mode), for
  # ELF: the 4.1.1 assets zstd-compressed and linked in, the zstd decoder beside them. libstdc++ is linked in and
  # hidden, so the library runs on any glibc as new as the build's. It calls Vulkan through libvulkan.so.1, the
  # same loader the client has loaded.
  add_library(fsr4vk SHARED
    "${FSR4VK_DIR}/provider/ffx_vk_provider.cpp"
    "${FSR4VK_DIR}/third_party/zstd/zstddeclib.c"
    "${FSR4VK_DIR}/embedded/embedded-assets.S")
  set_target_properties(fsr4vk PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON
    CXX_VISIBILITY_PRESET hidden C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
  target_compile_definitions(fsr4vk PRIVATE FSR4_EMBEDDED_ASSETS FSR4_COMPRESSED_ASSETS NDEBUG)
  target_include_directories(fsr4vk PRIVATE "${FSR4VK_DIR}/embedded")
  target_link_libraries(fsr4vk PRIVATE Vulkan::Headers -l:libvulkan.so.1)
  # Third-party code, built as its authors do: their warnings are theirs.
  target_compile_options(fsr4vk PRIVATE $<$<COMPILE_LANGUAGE:CXX,C>:-O2 -w -ffunction-sections -fdata-sections>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-gnu-unique>) # unique symbols would keep it loaded after the client unloads it
  target_link_options(fsr4vk PRIVATE -static-libstdc++ -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL
    -Wl,--no-undefined -Wl,-z,noexecstack -Wl,-z,relro,-z,now
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/fsr4vk.map") # the FFX API alone (zstd.h exports its own)
  set_target_properties(fsr4vk PROPERTIES LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/fsr4vk.map")
  # The provider, Vela's FSR 4 provider beside it, the licences and notices; copied after either library changes.
  add_custom_target(dist ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FSR4_DIST}"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:fsr4>" "$<TARGET_FILE:fsr4vk>" "${FSR4_DIST}/"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${FSR4VK_DIR}/notices" "${FSR4_DIST}/licenses/fsr4vk"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${FSR4_DIST}/LICENSE.txt"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/SOURCE.md" "${FSR4_DIST}/SOURCE.md"
    DEPENDS fsr4 fsr4vk
    VERBATIM)
endif()
