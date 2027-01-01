cmake_minimum_required(VERSION 3.22.1)
project(machlator LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../runtime")

# CPU baseline of every library below, the same as ARCH_FLAGS in tools/build_apk.py (docs/runtime-audit.md, 3.8): LSE
# atomics (ldadd / cas / swp) and LDAPR inline instead of the NDK's ARMv8.0 outline helpers (__aarch64_ldadd8_acq_rel
# ...). The game binary itself needs ARMv8.5. add_compile_options reaches C, C++ and asm of the targets declared after it.
# -fno-emulated-tls: real ELF thread-locals (Android 10+; minSdk is 31). The NDK's default is a call of
# __emutls_get_address for each access, and that one allocates with malloc.
add_compile_options(-march=armv8.2-a+lse+rcpc -fno-emulated-tls -gline-tables-only -fno-omit-frame-pointer)

# The source lists of the add_library() calls and of target_sources(machlator ...) below are the single description of
# what goes into the native libraries: tools/build_apk.py (the build that produces every APK) reads them from this
# file. Keep one source per line, either "${RUNTIME_DIR}/<path>" or a path relative to android-app/.
#
# add_library(machlator ...) is the core: it knows no game and links on its own (tools/build_apk.py --core-only checks
# that). Game profiles (runtime/profiles/<id>/) are added by target_sources below; each registers itself with the core
# (runtime/game/game_profile.hpp).
add_library(machlator SHARED
    src/main/cpp/jni_bridge.cpp
    "${RUNTIME_DIR}/core/logger.cpp"
    "${RUNTIME_DIR}/core/heap_guard.cpp"
    "${RUNTIME_DIR}/core/heap_census.cpp"
    "${RUNTIME_DIR}/core/device_info.cpp"
    "${RUNTIME_DIR}/core/trampoline_pool.cpp"
    "${RUNTIME_DIR}/core/uncached_memory.cpp"
    "${RUNTIME_DIR}/loader/macho_parser.cpp"
    "${RUNTIME_DIR}/loader/symbol_resolver.cpp"
    "${RUNTIME_DIR}/loader/tls_manager.cpp"
    "${RUNTIME_DIR}/loader/macho_functions.cpp"
    "${RUNTIME_DIR}/loader/macho_mapper.cpp"
    "${RUNTIME_DIR}/loader/macho_unwind.cpp"
    "${RUNTIME_DIR}/loader/dyld_compat.cpp"
    "${RUNTIME_DIR}/darwin/darwin_errno_fs.cpp"
    "${RUNTIME_DIR}/darwin/darwin_fts.cpp"
    "${RUNTIME_DIR}/darwin/sd_reads.cpp"
    "${RUNTIME_DIR}/darwin/darwin_memory.cpp"
    "${RUNTIME_DIR}/darwin/cold_memory.cpp"
    "${RUNTIME_DIR}/darwin/darwin_threads.cpp"
    "${RUNTIME_DIR}/darwin/darwin_sync.cpp"
    "${RUNTIME_DIR}/darwin/thread_placement.cpp"
    "${RUNTIME_DIR}/darwin/darwin_dispatch.cpp"
    "${RUNTIME_DIR}/darwin/darwin_sysctl_env.cpp"
    "${RUNTIME_DIR}/darwin/playfab_party_stub.cpp"
    "${RUNTIME_DIR}/darwin/darwin_signals.cpp"
    "${RUNTIME_DIR}/darwin/charset.cpp"
    "${RUNTIME_DIR}/darwin/darwin_glob.cpp"
    "${RUNTIME_DIR}/darwin/expat_api.cpp"
    "${RUNTIME_DIR}/darwin/xml_reader.cpp"
    "${RUNTIME_DIR}/darwin/darwin_crt.cpp"
    "${RUNTIME_DIR}/darwin/darwin_sqlite.cpp"
    "${RUNTIME_DIR}/darwin/darwin_tsd.cpp"
    "${RUNTIME_DIR}/darwin/darwin_swift_support.cpp"
    "${RUNTIME_DIR}/darwin/freed_memory.cpp"
    "${RUNTIME_DIR}/darwin/guest_locale.cpp"
    "${RUNTIME_DIR}/darwin/darwin_mach_host.cpp"
    "${RUNTIME_DIR}/darwin/darwin_commoncrypto.cpp"
    "${RUNTIME_DIR}/darwin/darwin_cryptor.cpp"
    "${RUNTIME_DIR}/darwin/darwin_libsystem_ext.cpp"
    "${RUNTIME_DIR}/darwin/libcxx_bridge.cpp"
    "${RUNTIME_DIR}/darwin/libcxx_wide.cpp"
    "${RUNTIME_DIR}/objc/objc_runtime.cpp"
    "${RUNTIME_DIR}/frameworks/frameworks_core.cpp"
    "${RUNTIME_DIR}/frameworks/frameworks_ext.cpp"
    "${RUNTIME_DIR}/frameworks/zip_extract.cpp"
    "${RUNTIME_DIR}/frameworks/image_decode.cpp"
    "${RUNTIME_DIR}/frameworks/code_signature.cpp"
    "${RUNTIME_DIR}/frameworks/darwin_compat_shims.cpp"
    "${RUNTIME_DIR}/frameworks/steam_bridge.cpp"
    "${RUNTIME_DIR}/frameworks/steam_cloud.cpp"
    "${RUNTIME_DIR}/frameworks/host_net_util.cpp"
    "${RUNTIME_DIR}/frameworks/secure_transport.cpp"
    "${RUNTIME_DIR}/frameworks/curl_shims.cpp"
    "${RUNTIME_DIR}/frameworks/carbon_keylayout.cpp"
    "${RUNTIME_DIR}/frameworks/core_haptics.cpp"
    "${RUNTIME_DIR}/frameworks/av_audio_nodes.cpp"
    "${RUNTIME_DIR}/frameworks/iokit_hid.cpp"
    "${RUNTIME_DIR}/frameworks/steam_input.cpp"
    "${RUNTIME_DIR}/frameworks/av_media.cpp"
    "${RUNTIME_DIR}/frameworks/av_objects.cpp"
    "${RUNTIME_DIR}/frameworks/video_toolbox.cpp"
    "${RUNTIME_DIR}/darwin/darwin_libarchive.cpp"
    "${RUNTIME_DIR}/frameworks/discord_stub.cpp"
    "${RUNTIME_DIR}/audio/audio_shim.cpp"
    "${RUNTIME_DIR}/media/game_recorder.cpp"
    "${RUNTIME_DIR}/audio/audio_converter.cpp"
    "${RUNTIME_DIR}/audio/openal.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/vk_context.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/gpu_allocator.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/vk_dispatch.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/vk_driver_loader.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/gpu_turbo.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/mali_counters.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/perf_hint.cpp"
    "${RUNTIME_DIR}/graphics/framegen/lsfg_host.cpp"
    "${RUNTIME_DIR}/graphics/fsr4lite/fsr4lite_host.cpp"
    "${RUNTIME_DIR}/graphics/nfru/nfru_host.cpp"
    "${RUNTIME_DIR}/graphics/nn/nn_vk.cpp"
    "${RUNTIME_DIR}/graphics/mvk/mvk_direct.cpp"
    "${RUNTIME_DIR}/graphics/mvk/set_fold.cpp"
    "${RUNTIME_DIR}/graphics/mvk/pipeline_book.cpp"
    "${RUNTIME_DIR}/graphics/mvk/late_pipelines.cpp"
    "${RUNTIME_DIR}/graphics/metal/metal_shaders.cpp"
    "${RUNTIME_DIR}/graphics/metal/metal_tess.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_decode.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_layout.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_const_hoist.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_rt_link.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_interface.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_memory.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_cfg.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_ops.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_textures.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_matrix.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_mesh.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_builtins.cpp"
    "${RUNTIME_DIR}/graphics/metal/spirv_relaxed.cpp"
    "${RUNTIME_DIR}/graphics/metal/spirv_draw_merge.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_cfg_struct.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_preprocess.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_lexer.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_parser.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_to_air.cpp"
    "${RUNTIME_DIR}/graphics/metal/constexpr_sampler.cpp"
    "${RUNTIME_DIR}/graphics/metal/compile_governor.cpp"
    "${RUNTIME_DIR}/graphics/metal/metal_runtime.cpp"
    "${RUNTIME_DIR}/graphics/gl/gl_context.cpp"
    "${RUNTIME_DIR}/graphics/gl/gl_entry.cpp"
    "${RUNTIME_DIR}/graphics/gl/gl_frame_shot.cpp"
    "${RUNTIME_DIR}/graphics/gl/gl_surface_texture.cpp"
    "${RUNTIME_DIR}/graphics/gl/gl_video_texture.cpp"
    "${RUNTIME_DIR}/darwin/libcxx_bridge_x86.cpp"
    "${RUNTIME_DIR}/darwin/libcxx_wide_x86.cpp"
    "${RUNTIME_DIR}/x86/exceptions.cpp"
    "${RUNTIME_DIR}/x86/guest.cpp"
    "${RUNTIME_DIR}/x86/speed_test.cpp"
    "${RUNTIME_DIR}/game/cpu_profiler.cpp"
    "${RUNTIME_DIR}/game/game_runner.cpp"
    "${RUNTIME_DIR}/game/swift_program.cpp"
    "${RUNTIME_DIR}/game/program_image.cpp"
    "${RUNTIME_DIR}/game/game_profile.cpp"
    "${RUNTIME_DIR}/game/runner_markers.cpp"
    "${RUNTIME_DIR}/game/call_redirect.cpp"
    "${RUNTIME_DIR}/game/verified_patch.cpp"
    "${RUNTIME_DIR}/game/cpu_compat.cpp"
    "${RUNTIME_DIR}/game/stub_pool.cpp"
    "${RUNTIME_DIR}/game/uncached_atomics.cpp"
    "${RUNTIME_DIR}/vfs/net_crypto.cpp"
    "${RUNTIME_DIR}/vfs/net_client.cpp"
    "${RUNTIME_DIR}/vfs/net_cache.cpp"
    "${RUNTIME_DIR}/vfs/net_vfs.cpp"
)

# Engine modules (runtime/engines/<id>/) and game profiles.
target_sources(machlator PRIVATE
    "${RUNTIME_DIR}/engines/unreal/unreal_module.cpp"
    "${RUNTIME_DIR}/engines/unity/unity_player.cpp"
    "${RUNTIME_DIR}/engines/unity/rewired_pad.cpp"
    "${RUNTIME_DIR}/engines/unity/apple_gamekit_plugin.cpp"
    "${RUNTIME_DIR}/engines/unity/apple_gamecontroller_plugin.cpp"
    "${RUNTIME_DIR}/engines/unity/il2cpp_exceptions.cpp"
    "${RUNTIME_DIR}/engines/ubisoft/onlinecore_storekit.cpp"
    "${RUNTIME_DIR}/engines/java/java_vm.cpp"
    "${RUNTIME_DIR}/engines/java/java_native_foundation.cpp"
    "${RUNTIME_DIR}/engines/dotnet/native_aot.cpp"
    "${RUNTIME_DIR}/engines/godot/godot_metal.cpp"
    "${RUNTIME_DIR}/engines/eon/eon_port.cpp"
    "${RUNTIME_DIR}/engines/feral/feral_port.cpp"
    "${RUNTIME_DIR}/engines/nxnative/nxnative_launch.cpp"
    "${RUNTIME_DIR}/engines/nxnative/nxnative_module.cpp"
    "${RUNTIME_DIR}/engines/nxnative/nxnative_movies.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_profile.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/gog_services.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_build.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_cvars.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_engine.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_memory_budget.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/bink_trace.cpp"
    "${RUNTIME_DIR}/profiles/control/control_profile.cpp"
    "${RUNTIME_DIR}/profiles/palworld/palworld_profile.cpp"
    "${RUNTIME_DIR}/profiles/cronos/cronos_profile.cpp"
    "${RUNTIME_DIR}/profiles/pathofexile/poe_profile.cpp"
    "${RUNTIME_DIR}/profiles/civilization/civ_profile.cpp"
    "${RUNTIME_DIR}/profiles/tinyglade/tinyglade_profile.cpp"
    "${RUNTIME_DIR}/profiles/witcher/witcher_sound.cpp"
    "${RUNTIME_DIR}/profiles/nomanssky/nms_passes.cpp"
    "${RUNTIME_DIR}/profiles/acshadows/acshadows_profile.cpp"
    "${RUNTIME_DIR}/profiles/deathstranding/deathstranding_profile.cpp"
    "${RUNTIME_DIR}/profiles/bg3/bg3_launch.cpp"
    "${RUNTIME_DIR}/profiles/bg3/bg3_profile.cpp"
    "${RUNTIME_DIR}/profiles/nba2k/nba2k_profile.cpp"
    "${RUNTIME_DIR}/profiles/sniperelite4/sniperelite4_profile.cpp"
)

target_include_directories(machlator PRIVATE "${RUNTIME_DIR}")
# Nothing interposes the runtime's exported symbols (the guest binds through SymbolResolver, not ELF lookup), so
# calls between them may be direct and inlined. No (Thin)LTO: top-level asm (objc_msgSend) references
# mlr_objc_imp_cache / mlr_objc_lookup_imp by name, and LTO may internalize and rename such symbols.
target_compile_options(machlator PRIVATE -fno-semantic-interposition)
# Lock discipline checked at build time (runtime/core/thread_annotations.hpp).
target_compile_options(machlator PRIVATE -Wthread-safety -D_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS)
target_compile_options(machlator PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
# As in tools/build_apk.py: the version the log starts with, and the translator's number, which empties the shader cache
# when the translator changes (tools/translator_id.py).
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/main/AndroidManifest.xml" MLR_MANIFEST)
string(REGEX MATCH "android:versionName=\"([^\"]*)\"" MLR_VERSION_MATCH "${MLR_MANIFEST}")
set_source_files_properties("${RUNTIME_DIR}/game/game_runner.cpp" PROPERTIES
    COMPILE_DEFINITIONS "MLR_BUILD_VERSION_RAW=${CMAKE_MATCH_1}")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/translator_id.py"
    OUTPUT_VARIABLE MLR_TRANSLATOR_ID OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/translator_id.py" msl
    OUTPUT_VARIABLE MLR_MSL_TRANSLATOR_ID OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/translator_id.py" mesh
    OUTPUT_VARIABLE MLR_MESH_TRANSLATOR_ID OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
set_source_files_properties("${RUNTIME_DIR}/graphics/metal/metal_shaders.cpp" PROPERTIES
    COMPILE_DEFINITIONS "MLR_TRANSLATOR_ID=0x${MLR_TRANSLATOR_ID}ULL;MLR_MSL_TRANSLATOR_ID=0x${MLR_MSL_TRANSLATOR_ID}ULL;MLR_MESH_TRANSLATOR_ID=0x${MLR_MESH_TRANSLATOR_ID}ULL")
file(GLOB MLR_TRANSLATOR_FILES CONFIGURE_DEPENDS "${RUNTIME_DIR}/graphics/metal/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${MLR_TRANSLATOR_FILES})
# No vulkan: entry points are loaded at run time (runtime/graphics/vulkan/vk_dispatch.hpp).
target_link_libraries(machlator PRIVATE android dl aaudio mediandk log)
# The runtime's own malloc calls pass the heap check first (runtime/core/heap_guard.cpp); as in tools/build_apk.py.
target_link_options(machlator PRIVATE -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free -Wl,--wrap=posix_memalign -Wl,--wrap=malloc_usable_size -Wl,--wrap=getline)
# Its calls of its own exported functions go straight to them, not through a symbol search by name at load and the PLT: no
# other library defines or replaces them.
target_link_options(machlator PRIVATE -Wl,-Bsymbolic-functions)

# Custom Vulkan driver hook (see docs/custom_drivers.md): -z global, no libc++.
add_library(mlr_vkhook SHARED "${RUNTIME_DIR}/graphics/vulkan/vk_driver_hook.cpp")
target_include_directories(mlr_vkhook PRIVATE "${RUNTIME_DIR}")
target_compile_options(mlr_vkhook PRIVATE -fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden)
target_link_options(mlr_vkhook PRIVATE -nostdlib++ -Wl,-z,global)
target_link_libraries(mlr_vkhook PRIVATE dl log)

# LSFG frame generation, a library of its own (runtime/third_party/README.md): an Android port of the Lossless
# Scaling 3.1 shader chain (GPL-3.0) and DXVK's DXBC -> SPIR-V translator (zlib) that turns the shaders of the player's
# own Lossless.dll into Vulkan shaders. libmachlator.so does not link it: graphics/framegen/lsfg_host.cpp opens it with
# dlopen only when the launcher passed a Lossless.dll, and talks to it through the C functions of lsfg_bridge.h.
add_library(mlr_lsfg SHARED
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_alpha.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_beta.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_bridge.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_chain.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_common.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_delta.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_dll.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_dxbc.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_engine.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_gamma.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_generate.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_governor.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_mipmaps.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_pacer.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_probe.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_settle.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_shaders.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_vkd.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_analysis.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_chunk_isgn.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_chunk_shex.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_common.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_compiler.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_decoder.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_defs.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_header.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_module.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_names.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_reader.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_util.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/spirv/spirv_code_buffer.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/spirv/spirv_module.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/util/util_log.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/util/util_string.cpp"
)
set_target_properties(mlr_lsfg PROPERTIES CXX_STANDARD 17)
target_include_directories(mlr_lsfg PRIVATE
    "${RUNTIME_DIR}/third_party/lsfg"
    "${RUNTIME_DIR}/third_party/dxbc/include/dxbc"
    "${RUNTIME_DIR}/third_party/dxbc/include/spirv"
    "${RUNTIME_DIR}/third_party/dxbc/include/util"
    "${RUNTIME_DIR}/third_party/dxbc/include/dxvk")
# Third-party code as it came (-w); only the lsfgb_* functions are exported. The engine's logcat lines are redirected
# into the runtime's log by lsfg_log_redirect.h.
target_compile_options(mlr_lsfg PRIVATE -fexceptions -frtti -fvisibility=hidden -w -DNDEBUG -DVK_NO_PROTOTYPES=1
    -DVK_USE_PLATFORM_ANDROID_KHR -include "${RUNTIME_DIR}/third_party/lsfg/lsfg_log_redirect.h")
target_link_libraries(mlr_lsfg PRIVATE log)

# FSR 4 Lite, a library of its own as well (runtime/third_party/README.md): WinNative's engine (GPL-3.0) around AMD's FSR
# 4.1.2 INT8 shaders (MIT). graphics/fsr4lite/fsr4lite_host.cpp opens it with dlopen when the player chose it. Qualcomm's
# NPU libraries are not part of it: it opens those the player downloaded, or the phone's own.
add_library(mlr_fsr4lite SHARED
    "${RUNTIME_DIR}/third_party/fsr4lite/fsr412_lite.c"
    "${RUNTIME_DIR}/third_party/fsr4lite/fsr4_qnn.c"
    "${RUNTIME_DIR}/third_party/fsr4lite/fsr4lite_bridge.c"
)
set_target_properties(mlr_fsr4lite PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_include_directories(mlr_fsr4lite PRIVATE "${RUNTIME_DIR}/third_party/fsr4lite")
target_compile_options(mlr_fsr4lite PRIVATE -fvisibility=hidden -w -DNDEBUG)
target_link_libraries(mlr_fsr4lite PRIVATE android dl log m)

# SQLite (runtime/third_party/sqlite3/README.md): macOS's /usr/lib/libsqlite3.dylib for the games that use it. The
# runtime opens it with dlopen and registers its functions (runtime/darwin/darwin_sqlite.cpp).
add_library(mlr_sqlite3 SHARED
    "${RUNTIME_DIR}/third_party/sqlite3/sqlite3.c"
    "${RUNTIME_DIR}/third_party/sqlite3/mlr_sqlite_glue.c"
)
set_target_properties(mlr_sqlite3 PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_options(mlr_sqlite3 PRIVATE -w -DNDEBUG -include "${RUNTIME_DIR}/third_party/sqlite3/mlr_sqlite_config.h")
target_link_libraries(mlr_sqlite3 PRIVATE dl log m)

# The Steam host (SteamHostService.kt, process ":steam"): signs Valve's Android Steam client - downloaded by the player
# from Valve's server, never in the APK - in with the launcher's session. Android side only: no runtime code, no game.
add_library(mlr_steamhost SHARED "src/main/cpp/steam_host/steam_host.cpp")
target_compile_options(mlr_steamhost PRIVATE -fvisibility=hidden)
target_link_libraries(mlr_steamhost PRIVATE dl log)
