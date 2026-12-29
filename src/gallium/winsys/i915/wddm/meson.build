# SPDX-License-Identifier: MIT
libi915wddm = static_library(
  'i915wddm', ['winsys.c', 'shaders.c'],
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_drivers],
  dependencies : [idep_nir, idep_mesautil],
)
# For the DLLs themselves. The 32-bit thread library does not need it.
i915wddm_affinity = host_machine.cpu_family() == 'x86_64' ? files('affinity.c') : []
executable(
  'i915-wddm-check', 'check.c',
  build_by_default : false,
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_drivers],
  link_with : [libi915wddm, libgallium],
  dependencies : [driver_i915, idep_nir, idep_mesautil, dep_ws2_32],
)
