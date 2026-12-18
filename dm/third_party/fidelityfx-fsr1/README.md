# AMD FidelityFX Super Resolution 1 (FSR 1) headers

`ffx_a.h` and `ffx_fsr1.h` are AMD's single-header FidelityFX Super Resolution 1
shader helpers, version `v1.20210629` (the files' own version line), unmodified.
They provide EASU (edge-adaptive spatial upscaling) and RCAS (robust contrast
adaptive sharpening), which `dm/gfx/glsl/present_fsr_easu.frag` and
`dm/gfx/glsl/present_fsr_rcas.frag` compile into the built-in present shaders
of the Linux Vulkan host (`src/graphics/vulkan/nx_vk.c`), and which
`dm/gfx/glsl/upscale_fsr_easu.comp` and `dm/gfx/glsl/upscale_fsr_rcas.comp`
compile into the `DM_UPSCALER=fsr1` game-upscaler replacement passes
(`src/graphics/nvn/nvn_upscaler.inc`). The headers are included only when
regenerating `src/graphics/vulkan/present_exposure_spv.h` and
`src/graphics/nvn/nvn_upscaler_spv.h` with `dm/gfx/tools/gen_spv_builtin.py`;
the host build uses the generated SPIR-V and needs no GLSL compiler.

Licensed under the MIT License; see `LICENSE.txt` (AMD's copyright and
permission notice, retained verbatim).
