# SPDX-License-Identifier: MIT
i915wddm_files = files('winsys.c', 'shaders.c', 'driver.c', 'settings.c')
i915wddm_inc = []
i915wddm_deps = []
i915wddm_args = []
if with_gallium_crocus
  i915wddm_args += '-DGALLIUM_CROCUS'
  i915wddm_files += files('crocus_wddm.c')
  i915wddm_inc += inc_intel
  i915wddm_deps += [idep_xmlconfig, idep_genxml]
endif
libi915wddm = static_library(
  'i915wddm', i915wddm_files,
  include_directories : [
    inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_drivers, i915wddm_inc,
  ],
  c_args : i915wddm_args,
  dependencies : [idep_nir, idep_mesautil, i915wddm_deps],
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
