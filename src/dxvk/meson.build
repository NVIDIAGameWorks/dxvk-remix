dxvk_shaders = files([
  'shaders/dxvk_blit_frag_1d.frag',
  'shaders/dxvk_blit_frag_2d.frag',
  'shaders/dxvk_blit_frag_3d.frag',

  'shaders/dxvk_clear_buffer_u.comp',
  'shaders/dxvk_clear_buffer_f.comp',
  'shaders/dxvk_clear_image1d_u.comp',
  'shaders/dxvk_clear_image1d_f.comp',
  'shaders/dxvk_clear_image1darr_u.comp',
  'shaders/dxvk_clear_image1darr_f.comp',
  'shaders/dxvk_clear_image2d_u.comp',
  'shaders/dxvk_clear_image2d_f.comp',
  'shaders/dxvk_clear_image2darr_u.comp',
  'shaders/dxvk_clear_image2darr_f.comp',
  'shaders/dxvk_clear_image3d_u.comp',
  'shaders/dxvk_clear_image3d_f.comp',
  
  'shaders/dxvk_copy_buffer_image.comp',
  'shaders/dxvk_copy_color_1d.frag',
  'shaders/dxvk_copy_color_2d.frag',
  'shaders/dxvk_copy_color_ms.frag',
  'shaders/dxvk_copy_depth_1d.frag',
  'shaders/dxvk_copy_depth_2d.frag',
  'shaders/dxvk_copy_depth_ms.frag',
  'shaders/dxvk_copy_depth_stencil_1d.frag',
  'shaders/dxvk_copy_depth_stencil_2d.frag',
  'shaders/dxvk_copy_depth_stencil_ms.frag',

  'shaders/dxvk_fullscreen_geom.geom',
  'shaders/dxvk_fullscreen_vert.vert',
  'shaders/dxvk_fullscreen_layer_vert.vert',

  'shaders/dxvk_pack_d24s8.comp',
  'shaders/dxvk_pack_d32s8.comp',

  'shaders/dxvk_present_frag.frag',
  'shaders/dxvk_present_frag_blit.frag',
  'shaders/dxvk_present_frag_ms.frag',
  'shaders/dxvk_present_frag_ms_amd.frag',
  'shaders/dxvk_present_vert.vert',

  'shaders/dxvk_resolve_frag_d.frag',
  'shaders/dxvk_resolve_frag_ds.frag',
  'shaders/dxvk_resolve_frag_f.frag',
  'shaders/dxvk_resolve_frag_f_amd.frag',
  'shaders/dxvk_resolve_frag_i.frag',
  'shaders/dxvk_resolve_frag_u.frag',
  
  'shaders/dxvk_unpack_d24s8_as_d32s8.comp',
  'shaders/dxvk_unpack_d24s8.comp',
  'shaders/dxvk_unpack_d32s8.comp',
  
  'hud/shaders/hud_line_frag.frag',
  'hud/shaders/hud_line_vert.vert',

  'hud/shaders/hud_text_frag.frag',
  'hud/shaders/hud_text_vert.vert',
])

dxvk_src = files([
  'dxvk_adapter.cpp',
  'dxvk_adapter.h',
  'dxvk_barrier.cpp',
  'dxvk_barrier.h',
  'dxvk_bind_mask.h',
  'dxvk_buffer.cpp',
  'dxvk_buffer.h',
  'dxvk_cmdlist.cpp',
  'dxvk_cmdlist.h',
  'dxvk_compute.cpp',
  'dxvk_compute.h',
  'dxvk_constant_state.h',
  'dxvk_context.cpp',
  'dxvk_context.h',
  'dxvk_context_state.h',
  'dxvk_cs.cpp',
  'dxvk_cs.h',
  'dxvk_data.cpp',
  'dxvk_data.h',
  'dxvk_descriptor.cpp',
  'dxvk_descriptor.h',
  'dxvk_device.cpp',
  'dxvk_device.h',
  'dxvk_device_filter.cpp',
  'dxvk_device_filter.h',
  'dxvk_device_info.h',
  'dxvk_extension_provider.h',
  'dxvk_extensions.cpp',
  'dxvk_extensions.h',
  'dxvk_format.cpp',
  'dxvk_format.h',
  'dxvk_framebuffer.cpp',
  'dxvk_framebuffer.h',
  'dxvk_gpu_event.cpp',
  'dxvk_gpu_event.h',
  'dxvk_gpu_query.cpp',
  'dxvk_gpu_query.h',
  'dxvk_graphics.cpp',
  'dxvk_graphics.h',
  'dxvk_graphics_state.h',
  'dxvk_hash.h',
  'dxvk_image.cpp',
  'dxvk_image.h',
  'dxvk_include.h',
  'dxvk_instance.cpp',
  'dxvk_instance.h',
  'dxvk_lifetime.cpp',
  'dxvk_lifetime.h',
  'dxvk_limits.h',
  'dxvk_memory.cpp',
  'dxvk_memory.h',
  'dxvk_memory_diagnostics.cpp',
  'dxvk_memory_diagnostics.h',
  'dxvk_meta_blit.cpp',
  'dxvk_meta_blit.h',
  'dxvk_meta_clear.cpp',
  'dxvk_meta_clear.h',
  'dxvk_meta_copy.cpp',
  'dxvk_meta_copy.h',
  'dxvk_meta_mipgen.cpp',
  'dxvk_meta_mipgen.h',
  'dxvk_meta_pack.cpp',
  'dxvk_meta_pack.h',
  'dxvk_meta_resolve.cpp',
  'dxvk_meta_resolve.h',
  'dxvk_objects.h',
  'dxvk_openvr.cpp',
  'dxvk_openvr.h',
  'dxvk_openxr.cpp',
  'dxvk_openxr.h',
  'dxvk_options.cpp',
  'dxvk_options.h',
  'dxvk_pipecache.cpp',
  'dxvk_pipecache.h',
  'dxvk_pipelayout.cpp',
  'dxvk_pipelayout.h',
  'dxvk_pipemanager.cpp',
  'dxvk_pipemanager.h',
  'dxvk_platform_exts.h',
  'dxvk_queue.cpp',
  'dxvk_queue.h',
  'dxvk_raytracing.cpp',
  'dxvk_raytracing.h',
  'dxvk_recycler.h',
  'dxvk_renderpass.cpp',
  'dxvk_renderpass.h',
  'dxvk_resource.cpp',
  'dxvk_resource.h',
  'dxvk_sampler.cpp',
  'dxvk_sampler.h',
  'dxvk_scoped_annotation.cpp',
  'dxvk_scoped_annotation.h',
  'dxvk_shader.cpp',
  'dxvk_shader.h',
  'dxvk_shader_key.cpp',
  'dxvk_shader_key.h',
  'dxvk_signal.cpp',
  'dxvk_signal.h',
  'dxvk_spec_const.cpp',
  'dxvk_spec_const.h',
  'dxvk_staging.cpp',
  'dxvk_staging.h',
  'dxvk_state_cache.cpp',
  'dxvk_state_cache.h',
  'dxvk_state_cache_types.h',
  'dxvk_stats.cpp',
  'dxvk_stats.h',
  'dxvk_swapchain_blitter.cpp',
  'dxvk_swapchain_blitter.h',
  'dxvk_unbound.cpp',
  'dxvk_unbound.h',
  'dxvk_util.cpp',
  'dxvk_util.h',

  'dxvk_memory_tracker.cpp',
  'dxvk_memory_tracker.h',

  'rtx_render/rtx.h',
  'rtx_render/rtx_accel_manager.cpp',
  'rtx_render/rtx_accel_manager.h',
  'rtx_render/rtx_accumulation.cpp',
  'rtx_render/rtx_accumulation.h',
  'rtx_render/rtx_alpha_blend_dissolve.h',
  'rtx_render/rtx_sparse_rendering.cpp',
  'rtx_render/rtx_sparse_rendering.h',
  'rtx_render/rtx_asset_data.h',
  'rtx_render/rtx_asset_data_manager.cpp',
  'rtx_render/rtx_asset_data_manager.h',
  'rtx_render/rtx_asset_exporter.cpp',
  'rtx_render/rtx_asset_exporter.h',
  'rtx_render/rtx_asset_package.h',
  'rtx_render/rtx_asset_replacer.cpp',
  'rtx_render/rtx_asset_replacer.h',
  'rtx_render/rtx_auto_exposure.cpp',
  'rtx_render/rtx_auto_exposure.h',
  'rtx_render/rtx_bindless_buffer_mirror.h',
  'rtx_render/rtx_bindless_resource_manager.cpp',
  'rtx_render/rtx_bindless_resource_manager.h',
  'rtx_render/rtx_blas_build_budget.cpp',
  'rtx_render/rtx_blas_build_budget.h',
  'rtx_render/rtx_blas_build_budget_planner.h',
  'rtx_render/rtx_bloom.cpp',
  'rtx_render/rtx_bloom.h',
  'rtx_render/rtx_bridge_message_channel.h',
  'rtx_render/rtx_camera.cpp',
  'rtx_render/rtx_camera.h',
  'rtx_render/rtx_camera_manager.cpp',
  'rtx_render/rtx_camera_manager.h',
  'rtx_render/rtx_capture_termination_guard.h',
  'rtx_render/rtx_composite.cpp',
  'rtx_render/rtx_composite.h',
  'rtx_render/rtx_context.cpp',
  'rtx_render/rtx_context.h',
  'rtx_render/rtx_crash_report_tags.cpp',
  'rtx_render/rtx_crash_report_tags.h',
  'rtx_render/rtx_gpu_crash.cpp',
  'rtx_render/rtx_gpu_crash.h',
  'rtx_render/rtx_debug_view.cpp',
  'rtx_render/rtx_debug_view.h',
  'rtx_render/rtx_demodulate.cpp',
  'rtx_render/rtx_demodulate.h',
  'rtx_render/rtx_denoise.cpp',
  'rtx_render/rtx_denoise.h',
  'rtx_render/rtx_denoise_type.h',
  'rtx_render/rtx_dlfg.cpp',
  'rtx_render/rtx_dlfg.h',
  'rtx_render/rtx_dlss.cpp', 
  'rtx_render/rtx_dlss.h',
  'rtx_render/rtx_dlss_neural_rendering.cpp',
  'rtx_render/rtx_dlss_neural_rendering.h',
  'rtx_render/rtx_draw_call_cache.cpp',
  'rtx_render/rtx_draw_call_cache.h',
  'rtx_render/rtx_draw_call_tracker.cpp',
  'rtx_render/rtx_draw_call_tracker.h',
  'rtx_render/rtx_dust_particles.cpp',
  'rtx_render/rtx_dust_particles.h',
  'rtx_render/rtx_env.cpp',
  'rtx_render/rtx_env.h',
  'rtx_render/rtx_file_watch.cpp',
  'rtx_render/rtx_file_watch.h',
  'rtx_render/rtx_game_capturer.cpp',
  'rtx_render/rtx_game_capturer.h',
  'rtx_render/rtx_game_capturer_utils.h',
  'rtx_render/rtx_generation_array.h',
  'rtx_render/rtx_geometry_utils.cpp',
  'rtx_render/rtx_geometry_utils.h',
  'rtx_render/rtx_global_volumetrics.cpp',
  'rtx_render/rtx_global_volumetrics.h',
  'rtx_render/rtx_hdr_output.cpp',
  'rtx_render/rtx_hdr_output.h',
  'rtx_render/rtx_gpu_crash_recorder.cpp',
  'rtx_render/rtx_gpu_crash_recorder.h',
  'rtx_render/rtx_gpu_overrides.cpp',
  'rtx_render/rtx_gpu_overrides.h',
  'rtx_render/rtx_gpu_profile.cpp',
  'rtx_render/rtx_gpu_profile.h',
  'rtx_render/rtx_gpu_resident_scene.cpp',
  'rtx_render/rtx_gpu_resident_scene.h',
  'rtx_render/rtx_gpu_resident_scene_nee.h',
  'rtx_render/rtx_graphics_preset.h',
  'rtx_render/rtx_hashing.cpp',
  'rtx_render/rtx_hashing.h',
  'rtx_render/rtx_hash_collision_detection.cpp',
  'rtx_render/rtx_hash_collision_detection.h',
  'rtx_render/rtx_image_utils.cpp',
  'rtx_render/rtx_image_utils.h',
  'rtx_render/rtx_imgui.cpp',
  'rtx_render/rtx_imgui.h',
  'rtx_render/rtx_initializer.cpp',
  'rtx_render/rtx_initializer.h',
  'rtx_render/rtx_instance_manager.cpp',
  'rtx_render/rtx_instance_manager.h',
  'rtx_render/rtx_intersection_test.h',
  'rtx_render/rtx_intersection_test_helpers.h',
  'rtx_render/rtx_io.cpp',
  'rtx_render/rtx_io.h',
  'rtx_render/rtx_light_manager.cpp',
  'rtx_render/rtx_light_manager.h',
  'rtx_render/rtx_light_manager_gui.cpp',
  'rtx_render/rtx_lights.cpp',
  'rtx_render/rtx_lights.h',
  'rtx_render/rtx_lights_data.cpp',
  'rtx_render/rtx_lights_data.h',
  'rtx_render/rtx_light_utils.cpp',
  'rtx_render/rtx_light_utils.h',
  'rtx_render/rtx_local_tone_mapping.cpp',
  'rtx_render/rtx_local_tone_mapping.h',
  'rtx_render/rtx_materials.cpp',
  'rtx_render/rtx_materials.h',
  'rtx_render/rtx_material_data.h',
  'rtx_render/rtx_matrix_helpers.h',
  'rtx_render/rtx_mipmap.cpp',
  'rtx_render/rtx_mipmap.h',
  'rtx_render/rtx_mod_manager.cpp',
  'rtx_render/rtx_mod_manager.h',
  'rtx_render/rtx_mod_usd.cpp',
  'rtx_render/rtx_mod_usd.h',
  'rtx_render/rtx_nee_cache.cpp',
  'rtx_render/rtx_nee_cache.h',
  'rtx_render/rtx_neural_radiance_cache.cpp',
  'rtx_render/rtx_neural_radiance_cache.h',
  'rtx_render/rtx_ngx_wrapper.cpp',
  'rtx_render/rtx_ngx_wrapper.h',
  'rtx_render/rtx_nis.cpp',
  'rtx_render/rtx_nis.h',
  'rtx_render/rtx_nrc_context.cpp',
  'rtx_render/rtx_nrc_context.h',
  'rtx_render/rtx_nrd_context.cpp',
  'rtx_render/rtx_nrd_context.h',
  'rtx_render/rtx_nrd_settings.cpp',
  'rtx_render/rtx_nrd_settings.h',
  'rtx_render/rtx_nsight_capture.cpp',
  'rtx_render/rtx_nsight_capture.h',
  'rtx_render/rtx_objectpicking.h',
  'rtx_render/rtx_objectpicking.cpp',
  'rtx_render/rtx_opacity_micromap_manager.cpp',
  'rtx_render/rtx_opacity_micromap_manager.h',
  'rtx_render/rtx_option.cpp',
  'rtx_render/rtx_option.h',
  'rtx_render/rtx_option_constants.h',
  'rtx_render/rtx_option_dynamic.cpp',
  'rtx_render/rtx_option_dynamic.h',
  'rtx_render/rtx_option_layer.cpp',
  'rtx_render/rtx_option_layer.h',
  'rtx_render/rtx_option_manager.cpp',
  'rtx_render/rtx_option_manager.h',
  'rtx_render/rtx_option_layer_gui.cpp',
  'rtx_render/rtx_option_layer_gui.h',
  'rtx_render/rtx_options.cpp',
  'rtx_render/rtx_options.h',
  'rtx_render/rtx_pathtracer_gbuffer.cpp',
  'rtx_render/rtx_pathtracer_gbuffer.h',
  'rtx_render/rtx_pathtracer_integrate_direct.cpp',
  'rtx_render/rtx_pathtracer_integrate_direct.h',
  'rtx_render/rtx_pathtracer_integrate_indirect.cpp',
  'rtx_render/rtx_pathtracer_integrate_indirect.h',
  'rtx_render/rtx_pending_slot_queues.h',
  'rtx_render/rtx_postFx.cpp',
  'rtx_render/rtx_postFx.h',
  'rtx_render/rtx_preserved_object_picking.h',
  'rtx_render/rtx_srgb_dither.cpp',
  'rtx_render/rtx_srgb_dither.h',
  'rtx_render/rtx_subtractive_blend.cpp',
  'rtx_render/rtx_subtractive_blend.h',
  'rtx_render/rtx_subtractive_blend_shader.cpp',
  'rtx_render/rtx_subtractive_blend_shader.h',
  'rtx_render/rtx_ray_portal_manager.cpp',
  'rtx_render/rtx_ray_portal_manager.h',
  'rtx_render/rtx_ray_reconstruction.cpp',
  'rtx_render/rtx_ray_reconstruction.h',
  'rtx_render/rtx_reflex.cpp',
  'rtx_render/rtx_reflex.h',
  'rtx_render/rtx_remix_api.cpp',
  'rtx_render/rtx_remix_api_buffer.h',
  'rtx_render/rtx_resources.cpp',
  'rtx_render/rtx_resources.h',
  'rtx_render/rtx_restir_gi_rayquery.cpp',
  'rtx_render/rtx_restir_gi_rayquery.h',
  'rtx_render/rtx_rtxdi_rayquery.cpp',
  'rtx_render/rtx_rtxdi_rayquery.h',
  'rtx_render/rtx_scene_manager.cpp',
  'rtx_render/rtx_scene_manager.h',
  'rtx_render/rtx_semaphore.cpp',
  'rtx_render/rtx_semaphore.h',
  'rtx_render/rtx_shader_manager.cpp',
  'rtx_render/rtx_shader_manager.h',
  'rtx_render/rtx_shader_package.cpp',
  'rtx_render/rtx_shader_package.h',
  'rtx_render/rtx_skipping_writer.h',
  'rtx_render/rtx_sky_compositor.cpp',
  'rtx_render/rtx_sky_compositor.h',
  'rtx_render/rtx_sky_utils.h',
  'rtx_render/rtx_sparse_unique_cache.h',
  'rtx_render/rtx_spatially_hashed_radiance_cache.cpp',
  'rtx_render/rtx_spatially_hashed_radiance_cache.h',
  'rtx_render/rtx_staging.h',
  'rtx_render/rtx_staging.cpp',
  'rtx_render/rtx_taa.cpp',
  'rtx_render/rtx_taa.h',
  'rtx_render/rtx_terrain_baker.cpp',
  'rtx_render/rtx_terrain_baker.h',
  'rtx_render/rtx_texture.cpp',
  'rtx_render/rtx_texture.h',
  'rtx_render/rtx_texture_manager.cpp',
  'rtx_render/rtx_texture_manager.h',
  'rtx_render/rtx_texture_streaming.cpp',
  'rtx_render/rtx_texture_streaming.h',
  'rtx_render/rtx_tone_mapping.cpp',
  'rtx_render/rtx_tone_mapping.h',
  'rtx_render/rtx_types.cpp',
  'rtx_render/rtx_types.h',
  'rtx_render/rtx_upload_pages.h',
  'rtx_render/rtx_utils.h',
  'rtx_render/rtx_visible_set_exporter.cpp',
  'rtx_render/rtx_visible_set_exporter.h',
  'rtx_render/rtx_visible_set_serialize.h',
  'rtx_render/rtx_water_sim.cpp',
  'rtx_render/rtx_water_sim.h',
  'rtx_render/rtx_xess.cpp',
  'rtx_render/rtx_xess.h',

  'rtx_render/rtx_system_info.cpp',
  'rtx_render/rtx_system_info.h',

  'rtx_render/rtx_particle_spawn_cache.h',
  'shaders/rtx/pass/particles/particle_spawn_mask.h',
  'rtx_render/rtx_particle_system.cpp',
  'rtx_render/rtx_particle_system.h',
  'rtx_render/rtx_particle_thinning.h',
  'shaders/rtx/pass/particles/particle_screen_size.h',

  'rtx_render/rtx_geometry_initializer.cpp',
  'rtx_render/rtx_geometry_initializer.h',

  'rtx_render/rtx_point_instancer_system.cpp',
  'rtx_render/rtx_point_instancer_system.h',

  'rtx_render/graph/rtx_component_list.h',
  'rtx_render/graph/rtx_component_list.cpp',
  'rtx_render/graph/components/add.cpp',
  'rtx_render/graph/components/divide.cpp',
  'rtx_render/graph/components/equal_to.cpp',
  'rtx_render/graph/components/multiply.cpp',
  'rtx_render/graph/components/subtract.cpp',
  'rtx_render/graph/rtx_graph_batch.cpp',
  'rtx_render/graph/rtx_graph_batch.h',
  'rtx_render/graph/rtx_graph_component_macros.h',
  'rtx_render/graph/rtx_graph_gui.cpp',
  'rtx_render/graph/rtx_graph_gui.h',
  'rtx_render/graph/rtx_graph_instance.cpp',
  'rtx_render/graph/rtx_graph_instance.h',
  'rtx_render/graph/rtx_graph_manager.h',
  'rtx_render/graph/rtx_graph_ogn_writer.cpp',
  'rtx_render/graph/rtx_graph_ogn_writer.h',
  'rtx_render/graph/rtx_graph_md_writer.cpp',
  'rtx_render/graph/rtx_graph_md_writer.h',
  'rtx_render/graph/rtx_graph_types.cpp',
  'rtx_render/graph/rtx_graph_types.h',
  'rtx_render/graph/rtx_graph_usd_parser.cpp',
  'rtx_render/graph/rtx_graph_usd_parser.h',

  'rtx_render/rtx_overlay_window.cpp',
  'rtx_render/rtx_overlay_window.h',

  'rtx_render/rtx_constants.h',

  'rtx_render/rtx_gui_widgets.cpp',
  'rtx_render/rtx_gui_widgets.h',
  'rtx_render/rtx_option_blocking_popup.cpp',
  'rtx_render/rtx_option_blocking_popup.h',

  'platform/dxvk_win32_exts.cpp',
  
  'hud/dxvk_hud.cpp',
  'hud/dxvk_hud_font.cpp',
  'hud/dxvk_hud_item.cpp',
  'hud/dxvk_hud_renderer.cpp',
  'hud/dxvk_hud.h',
  'hud/dxvk_hud_font.h',
  'hud/dxvk_hud_item.h',
  'hud/dxvk_hud_renderer.h',
  
  'imgui/dxvk_imgui.cpp',
  'imgui/dxvk_imgui.h',
  'imgui/dxvk_imgui_about.cpp',
  'imgui/dxvk_imgui_about.h',
  'imgui/dxvk_imgui_capture.cpp',
  'imgui/dxvk_imgui_capture.h',
  'imgui/dxvk_imgui_development_settings.cpp',
  'imgui/dxvk_imgui_first_use_guide.cpp',
  'imgui/dxvk_imgui_first_use_guide.h',
  'imgui/dxvk_imgui_gpu_overrides.cpp',
  'imgui/dxvk_imgui_splash.cpp',
  'imgui/dxvk_imgui_splash.h',
  'imgui/rtx_user_menu.cpp',
  'imgui/imconfig.h',
  'imgui/imgui.cpp',
  'imgui/imgui.h',
  'imgui/imgui_demo.cpp',
  'imgui/imgui_draw.cpp',
  'imgui/imgui_impl_dxvk.hpp',
  'imgui/imgui_impl_win32.cpp',
  'imgui/imgui_impl_win32.h',
  'imgui/imgui_internal.h',
  'imgui/imgui_tables.cpp',
  'imgui/imgui_widgets.cpp',
  'imgui/imstb_rectpack.h',
  'imgui/imstb_textedit.h',
  'imgui/imstb_truetype.h',
  'imgui/imstb_truetype.h',
  'imgui/implot.cpp',
  'imgui/implot.h',
  'imgui/implot_demo.cpp',
  'imgui/implot_internal.h',
  'imgui/implot_items.cpp',
])

thread_dep = dependency('threads')

nrd_include_dir = include_directories(join_paths('../../', 'external/nrd/Include'))
nrd_dep = declare_dependency(
  include_directories : nrd_include_dir
)

if dxvk_is_woa
  nrc_dll_path = join_paths(meson.global_source_root(), 'external/nrc_arm64/bin/')
  nrc_lib_path = join_paths(meson.global_source_root(), 'external/nrc_arm64/lib/')
  nrc_include_path = include_directories(join_paths('../../', 'external/nrc_arm64/include'))
else
  nrc_dll_path = join_paths(meson.global_source_root(), 'submodules/nrc/bin/')
  nrc_lib_path = join_paths(meson.global_source_root(), 'submodules/nrc/lib/')
  nrc_include_path = include_directories(join_paths('../../', 'submodules/nrc/include'))
endif

# XeSS dependency
if not dxvk_is_woa
  xess_lib_path = join_paths(global_src_root_norm, 'submodules/xess/lib')
  xess_include_dir = include_directories('../../submodules/xess/inc')
  xess_lib = dxvk_compiler.find_library('libxess', dirs : xess_lib_path, required : false)
  xess_dep = declare_dependency(
    dependencies : [ xess_lib ],
    include_directories : xess_include_dir
  )
endif

nrc_lib = dxvk_compiler.find_library('NRC_Vulkan', dirs : nrc_lib_path, required : true)

nrc_dep = declare_dependency(
  dependencies : [ nrc_lib ]
)

submodules_dep = declare_dependency(
  include_directories : include_directories('../../submodules')
)

generated_dxvk_shaders = glsl_generator.process(dxvk_shaders)

# The runtime prefers the debug shaders, so every build of rtx_shaders also refreshes them.
rtx_shaders_depends = []
if get_option('enable_shader_debug_info')
  rtx_shaders_depends += custom_target(
    'rtx_shaders_debug',
    build_by_default: true,
    output: ['_built_shaders_debug.txt'],
    command: [ python_interpreter ] + rtx_shaders_debug_command_arguments
  )
endif

if package_shaders
  rtx_shaders_output = [ 'rtx_shaders.dat', 'rtx_shaders.h' ]
else
  rtx_shaders_output = [ '_built_shaders.txt' ]
endif

rtx_shaders = custom_target(
  'rtx_shaders',
  build_by_default: true,
  build_always_stale: true,
  output: rtx_shaders_output,
  command: [ python_interpreter ] + rtx_shaders_command_arguments,
  depends: rtx_shaders_depends
)

# Win32 resource holding the shader package. It is linked into the DLLs that include this list.
rtx_shaders_resource = []
if embed_shader_package
  rtx_shaders_rc = configure_file(
    input         : 'rtx_shaders.rc.in',
    output        : 'rtx_shaders.rc',
    configuration : {
      'SHADER_PACKAGE_NAME' : fs.name(rtx_shaders[0].full_path()).to_upper(),
      'SHADER_PACKAGE_PATH' : fs.as_posix(rtx_shaders[0].full_path())
    })

  # Note: The package is an input so that the resource is rebuilt whenever the package changes.
  if dxvk_is_msvc
    rtx_shaders_resource_args = [ '/fo', '@OUTPUT@', '@INPUT0@' ]
  else
    rtx_shaders_resource_args = [ '-i', '@INPUT0@', '-o', '@OUTPUT@' ]
  endif

  rtx_shaders_resource = custom_target(
    'rtx_shaders_resource',
    input   : [ rtx_shaders_rc, rtx_shaders[0] ],
    output  : 'rtx_shaders' + res_ext,
    command : [ wrc ] + rtx_shaders_resource_args)
endif

dxvk_embedded_data_files = files([
  '../../external/fonts/NVIDIASans/NVIDIASansMd.ttf',
  '../../external/fonts/NVIDIASans/NVIDIASansBd.ttf',
  '../../external/fonts/RobotoMono/RobotoMonoRg.ttf'
])

dxvk_generated_embedded_files = embedding_compiler.process(dxvk_embedded_data_files)

dxvk_deps = [ thread_dep, vkcommon_dep, dxvk_extradep, usd_dep, lssUsd_dep, nrc_dep, nrd_dep, dlss_dep, submodules_dep, tracy_dep, tracy_dep_dynamic, aftermath_dep, nvapi_dep, reflex_dep, usd_plugin_deps ]

if not dxvk_is_woa
  dxvk_deps += xess_dep
endif

if enable_rtxio
  dxvk_deps += rtxio_dep
endif

if not dxvk_is_msvc
	ws2_32_dep = declare_dependency(
		dependencies : [ lib_ws2_32])
	dxvk_deps += ws2_32_dep
endif

delayimp_dep = declare_dependency(
	dependencies : [ lib_delayimp])
dxvk_deps += delayimp_dep

dxvk_lib = static_library('dxvk', dxvk_src, dxvk_version, [generated_dxvk_shaders, rtx_shaders, dxvk_generated_embedded_files],
  link_with           : [ util_lib, spirv_lib, usd_plugins ], 
  dependencies        : [ dxvk_deps, lzma_dep ],
  include_directories : [ dxvk_include_path, dxvk_shader_include_path, remix_api_include_path, rtxcr_include_path, submodules_include_path ],
  override_options    : ['cpp_std='+dxvk_cpp_std],
  # Force switch statements over enums to either cover all cases or have a default case.
  cpp_args            : dxvk_is_msvc ? ['/we4062', '/DREMIX_LIBRARY_EXPORTS=1'] : ['-Wswitch'],
  cpp_pch             : ['pch/dxvk.pch.h']
  )

dxvk_dep = declare_dependency(
  link_with           : [ dxvk_lib ],
  include_directories : [ dxvk_include_path ])
