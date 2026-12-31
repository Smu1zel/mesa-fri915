# SPDX-License-Identifier: MIT

# The Windows headers for display drivers must not replace Mesa's d3d9.h.
kit_include = []
foreach dir : get_option('gallium-d3d9umd-kit-include')
  kit_include += ['-idirafter', dir]
endforeach

# The version comes from the package that the driver belongs to.
umd_version = import('windows').compile_resources(
  'igfxumd32.rc',
  include_directories : include_directories('.'),
  args : ['-I' + get_option('gallium-d3d9umd-kmd-include')],
  depend_files : [get_option('gallium-d3d9umd-kmd-include') / 'igfx_version.h'],
)

umd_name = host_machine.cpu_family() == 'x86_64' ? 'igfxumd64' : 'igfxumd32'

libigfxumd = shared_library(
  umd_name,
  ['umd.c', 'runtime.c', 'memory.c', 'video.c', 'film.c', 'decoder.c', 'mpeg2.c', 'media.c', 'media_programs.c', 'stream.c', 'h264.c', 'vc1.c', 'vc1_programs.c', 'vc1_header.c', 'vc1_macroblocks.c', 'overlay.c', 'vsync.c', i915wddm_affinity, umd_version],
  vs_module_defs : umd_name + '.def',
  include_directories : [
    inc_d3d9, inc_include, inc_src, inc_gallium, inc_gallium_aux,
    inc_gallium_winsys, inc_gallium_winsys_sw, inc_intel, inc_gallium_drivers,
    inc_nine,
  ],
  c_args : [
    '-DCOBJMACROS', '-DD3D_UMD_INTERFACE_VERSION=0x2003', '-fms-extensions',
    '-I' + get_option('gallium-d3d9umd-kmd-include'), kit_include,
    # Annotations and pragmas in those headers
    '-Wno-unknown-pragmas', '-Wno-attributes',
  ],
  link_with : [libnine_st, libi915wddm, libws_null, libgallium, libmesa],
  dependencies : [
    idep_nir, idep_mesautil, driver_swrast, driver_i915, driver_crocus, dep_thread,
    idep_intel_dev, idep_intel_compiler_elk,
  ],
  name_prefix : '',
  install : true,
)
