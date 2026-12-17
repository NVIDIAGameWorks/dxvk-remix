d3d9_version = vcs_tag(
  command: [python_interpreter.full_path(), global_src_root_norm + './scripts-common/echo.py', full_version],
  input:   'version.rc.in',
  output:  'version.rc')

d3d9_res = wrc_generator.process(d3d9_version)

d3d9_shaders = files([
  'shaders/d3d9_convert_yuy2_uyvy.comp',
  'shaders/d3d9_convert_l6v5u5.comp',
  'shaders/d3d9_convert_x8l8v8u8.comp',
  'shaders/d3d9_convert_a2w10v10u10.comp',
  'shaders/d3d9_convert_w11v11u10.comp',
  'shaders/d3d9_convert_nv12.comp',
  'shaders/d3d9_convert_yv12.comp'
])

d3d9_src = [
  'd3d9_adapter.cpp',
  'd3d9_adapter.h',
  'd3d9_buffer.cpp',
  'd3d9_buffer.h',
  'd3d9_caps.h',
  'd3d9_common_buffer.cpp',
  'd3d9_common_buffer.h',
  'd3d9_common_texture.cpp',
  'd3d9_common_texture.h',
  'd3d9_constant_layout.h',
  'd3d9_constant_set.h',
  'd3d9_cursor.cpp', 
  'd3d9_cursor.h',
  'd3d9_device.cpp',
  'd3d9_device.h',
  'd3d9_device_child.h',
  'd3d9_fixed_function.cpp',
  'd3d9_fixed_function.h',
  'd3d9_format.cpp',
  'd3d9_format.h',
  'd3d9_format_helpers.cpp',
  'd3d9_format_helpers.h',
  'd3d9_hud.cpp',
  'd3d9_hud.h',
  'd3d9_include.h',
  'd3d9_initializer.cpp',
  'd3d9_initializer.h',
  'd3d9_interface.cpp',
  'd3d9_interface.h',
  'd3d9_main.cpp',
  'd3d9_monitor.cpp',
  'd3d9_monitor.h',
  'd3d9_multithread.cpp',
  'd3d9_multithread.h',
  'd3d9_names.cpp',
  'd3d9_names.h',
  'd3d9_options.cpp',
  'd3d9_options.h',
  'd3d9_query.cpp',
  'd3d9_query.h',
  'd3d9_resource.h',
  'd3d9_sampler.cpp',
  'd3d9_sampler.h',
  'd3d9_shader.cpp',
  'd3d9_shader.h',
  'd3d9_shader_permutations.h',
  'd3d9_shader_validator.h',
  'd3d9_spec_constants.h',
  'd3d9_state.cpp',
  'd3d9_state.h',
  'd3d9_stateblock.cpp',
  'd3d9_stateblock.h',
  'd3d9_subresource.h',
  'd3d9_surface.cpp',
  'd3d9_surface.h',
  'd3d9_swapchain.cpp', 
  'd3d9_swapchain.h',
  'd3d9_swvp_emu.cpp',
  'd3d9_swvp_emu.h',
  'd3d9_texture.cpp',
  'd3d9_texture.h',
  'd3d9_util.cpp',
  'd3d9_util.h',
  'd3d9_vertex_declaration.cpp',
  'd3d9_vertex_declaration.h',
  'd3d9_volume.cpp',
  'd3d9_volume.h',
  'd3d9_rtx.cpp',
  'd3d9_rtx.h',
  'd3d9_rtx_utils.cpp',
  'd3d9_rtx_utils.h',
  'd3d9_rtx_geometry.cpp',
  'd3d9_swapchain_external.cpp',
]

remix_with_shim = get_option('remix_with_shim')

d3d9_arch_str = ''

if remix_with_shim
  d3d9_arch_str = dxvk_is_x64 ? '_x64' : '' 
  d3d9_arch_str = dxvk_is_woa_ec ? '_a64ec' : d3d9_arch_str
endif

d3d9_impl_dll = shared_library('d3d9' + d3d9_arch_str, d3d9_src, dxvk_version, glsl_generator.process(d3d9_shaders), d3d9_res, rtx_shaders_resource,
  name_prefix         : '',

  link_with           : [ util_lib ],
  link_args           : [ usd_plugin_delay_load_args, dxvk_release_link_args ],
  dependencies        : [ dxso_dep, dxvk_dep, util_dep, sentry_dep ],
  include_directories : [ dxvk_include_path, dxvk_shader_include_path, usd_include_paths, remix_api_include_path ],
  objects             : not dxvk_is_msvc ? 'd3d9' + def_spec_ext : [],
  vs_module_defs      : 'd3d9'+def_spec_ext,
  override_options    : ['cpp_std='+dxvk_cpp_std],
  cpp_args            : ['/DREMIX_LIBRARY_EXPORTS=1'],
  cpp_pch             : ['pch/d3d9.pch.h'],
  install: true
  )

if dxvk_is_x64 and remix_with_shim
  d3d9_shim_src = [
    'd3d9_rtx_shim.cpp',

    # Note: using Util files directly to avoid linking with Tracy
    '../util/log/log.cpp',
    '../util/util_filesys.cpp',
    '../util/util_string.cpp',
    '../util/util_env.cpp',
  ]

  d3d9_shim_dll = shared_library('d3d9', d3d9_shim_src, dxvk_version, d3d9_res,
    dependencies        : [ lib_shlwapi ],
    include_directories : [ dxvk_include_path, dxvk_shader_include_path, usd_include_paths, remix_api_include_path ],
    objects             : not dxvk_is_msvc ? 'd3d9' + def_spec_ext : [],
    vs_module_defs      : 'd3d9'+def_spec_ext,
    override_options    : ['cpp_std='+dxvk_cpp_std],
    cpp_args            : [ '/DRTX_NO_GETENV_FALLBACK=1', '/DREMIX_LIBRARY_EXPORTS=1', '/UTRACY_ENABLE' ],
    install             : true
    )

  # The d3d9 dependency now points to the shim so that the libraries won't link against the implementation.
  d3d9_dll = d3d9_shim_dll
  d3d9_dep = declare_dependency(
  link_with           : [ d3d9_shim_dll ],
  include_directories : [ dxvk_include_path ])
else
  d3d9_dll = d3d9_impl_dll
  d3d9_dep = declare_dependency(
  link_with           : [ d3d9_dll ],
  include_directories : [ dxvk_include_path ])
endif
