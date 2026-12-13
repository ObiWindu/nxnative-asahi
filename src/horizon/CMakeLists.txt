# Linux guest-execution host. The sources are the proven nxnative host files;
# this target supplies the small platform compatibility layer and the ELF entry
# assembly. Apple-only sinks are replaced in src/platform/linux.
set(HOST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/host)
set(GFX_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/gfx)

add_library(nxnative_core STATIC
  ${HOST_DIR}/main.c
  ${HOST_DIR}/loader.c
  ${HOST_DIR}/hle.c
  ${HOST_DIR}/thread.c
  ${HOST_DIR}/hle_svc.c
  ${HOST_DIR}/hle_thread.c
  ${HOST_DIR}/hle_os.c
  ${HOST_DIR}/hle_time.c
  ${HOST_DIR}/hle_fs.c
  ${HOST_DIR}/hle_ro.c
  ${HOST_DIR}/hle_sf.c
  ${HOST_DIR}/hle_misc.c
  ${HOST_DIR}/hle_table.c
  ${HOST_DIR}/hle_sdk16.c
  ${HOST_DIR}/hle_sdkinit.c
  ${HOST_DIR}/hle_guestthread.c
  ${HOST_DIR}/hle_haptics.c
  ${GFX_DIR}/gl/hle_gl_linux.c
  ${CMAKE_SOURCE_DIR}/src/platform/linux/nx_host_stubs.c
  ${HOST_DIR}/hle_bigstack.c
  ${HOST_DIR}/hle_count.c
  ${HOST_DIR}/hle_fdstat.c
  ${HOST_DIR}/hle_oe.c
  ${HOST_DIR}/hle_offline.c
  ${HOST_DIR}/hle_account.c
  ${HOST_DIR}/hle_account_users.c
  ${HOST_DIR}/hle_ldn.c
  ${HOST_DIR}/hle_cheats.c
  ${HOST_DIR}/hle_jit.c
  ${HOST_DIR}/hle_arm32.c
  ${HOST_DIR}/hle_uemalloc.c
  ${HOST_DIR}/probe.c
  ${HOST_DIR}/dualsense_mic_mac.c
  ${HOST_DIR}/arm32_entry.S
  ${HOST_DIR}/hle_lifecycle.c
  ${HOST_DIR}/hle_ssl.c
  ${HOST_DIR}/hle_ssl_linux.c
  ${HOST_DIR}/session_events.c
  ${HOST_DIR}/hle_net_backend.c
  ${HOST_DIR}/lan_discovery_linux.c
  ${HOST_DIR}/hle_net_resolve.c
  ${HOST_DIR}/hle_album.c
  ${HOST_DIR}/hle_bt_sv.c
  ${HOST_DIR}/hle_hid_sv.c
  ${HOST_DIR}/hle_irs.c
  ${HOST_DIR}/hle_exl.c
  # ${HOST_DIR}/hle_err.c  # superseded by hle_offline.c in the fork
  ${HOST_DIR}/hle_stack_alloc.c
  ${HOST_DIR}/audio_input.c
  ${HOST_DIR}/hle_friends.c
  ${HOST_DIR}/hle_mii.c
  ${HOST_DIR}/hle_uecvar.c
  ${HOST_DIR}/hle_fpslock.c
  ${HOST_DIR}/hle_net.c
  ${HOST_DIR}/hle_nvdrv.c
  ${HOST_DIR}/hle_glslc.c
  ${HOST_DIR}/hle_oodle.c
  ${HOST_DIR}/save_sync.c
  ${HOST_DIR}/crash.c
  ${HOST_DIR}/hle_audren.c
  ${HOST_DIR}/hle_audren_sv.c
  ${HOST_DIR}/hle_audio_linux.c
  ${HOST_DIR}/hle_touch.c
  ${HOST_DIR}/hle_hid.c
  ${HOST_DIR}/hle_swkbd.c
  ${HOST_DIR}/hle_web.c
  ${GFX_DIR}/hle_nv.c
  ${GFX_DIR}/hle_vi.c
  ${GFX_DIR}/nvn/nvn_tex.c
  ${GFX_DIR}/nvn/nvn_dirty.c
  ${CMAKE_CURRENT_SOURCE_DIR}/entry_linux.S
  ${CMAKE_SOURCE_DIR}/src/platform/linux/nx_front.c
)

target_include_directories(nxnative_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/host
  ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/host/gen
  ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/gfx/nvn/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/gfx/nvn
  ${CMAKE_CURRENT_SOURCE_DIR}/../../dm/third_party/vulkan-headers/include
  ${GAME_HEADER_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/compat
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/dm/third_party/libvpx
  ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/include
  ${CMAKE_SOURCE_DIR}/src/platform/linux
)
target_compile_definitions(nxnative_core PUBLIC NX_LINUX=1)
target_compile_options(nxnative_core PRIVATE $<$<COMPILE_LANGUAGE:C>:-include${CMAKE_CURRENT_SOURCE_DIR}/linux_compat.h>)
target_link_libraries(nxnative_core PUBLIC nxnative_platform nxnative_memory nxnative_vkapi nxnative_vk Threads::Threads m ${CMAKE_DL_LIBS})
target_compile_definitions(nxnative_core PRIVATE DM_AUDIO_INPUT_SDL=1)   # audio_input.c's platform hooks live in nx_audio_in_sdl.c (nxnative_platform)
find_package(OpenSSL REQUIRED)
target_link_libraries(nxnative_core PUBLIC OpenSSL::SSL OpenSSL::Crypto)
find_package(Fontconfig QUIET)
if(Fontconfig_FOUND)
  target_link_libraries(nxnative_core PRIVATE Fontconfig::Fontconfig)
  target_compile_definitions(nxnative_core PRIVATE NXNATIVE_FONTCONFIG=1)
endif()

# The movie library (the SDK's movie::Extractor / movie::Decoder, hle_movie.c)
# needs a video decoder. On Linux that is libavcodec: build the host's movie
# take-over and its H.264 / AAC back end when the headers are found (Fedora's
# libavcodec-free-devel provides them under /usr/include/ffmpeg), and leave
# movies out of the host otherwise. NXNATIVE_AVCODEC_INCLUDE_DIR and the two
# library paths can be given for a tree that is not installed system-wide.
option(NXNATIVE_MOVIES "Build the movie library take-over (needs libavcodec headers)" ON)
if(NXNATIVE_MOVIES)
  find_path(NXNATIVE_AVCODEC_INCLUDE_DIR libavcodec/avcodec.h
            HINTS ${NXNATIVE_FFMPEG_INCLUDE_DIR} $ENV{NXNATIVE_FFMPEG_INCLUDE_DIR}
            PATH_SUFFIXES ffmpeg)
  find_library(NXNATIVE_AVCODEC_LIBRARY NAMES avcodec)
  find_library(NXNATIVE_AVUTIL_LIBRARY NAMES avutil)
  find_library(NXNATIVE_VPX_LIBRARY NAMES vpx)
  if(NOT NXNATIVE_VPX_LIBRARY)
    find_file(NXNATIVE_VPX_LIBRARY NAMES libvpx.so.9 libvpx.so.6
              HINTS ${CMAKE_C_IMPLICIT_LINK_DIRECTORIES})
  endif()
  if(NXNATIVE_AVCODEC_INCLUDE_DIR AND NXNATIVE_AVCODEC_LIBRARY AND NXNATIVE_AVUTIL_LIBRARY AND NXNATIVE_VPX_LIBRARY)
    # Vendored dav1d (AV1 for hle_movie_av1.c, dav1d only on Linux) and libopus (hwopus, hle_codec.c), built as
    # upstream's Makefile builds them: dav1d's per-bit-depth templates through config/tmpl, its aarch64 assembly
    # except the template/util files other assembly includes; opus from every .c under dm/third_party/opus.
    file(GLOB NXNATIVE_DAV1D_C ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/src/*.c ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/config/tmpl/*.c)
    list(FILTER NXNATIVE_DAV1D_C EXCLUDE REGEX "_tmpl\\.c$")
    list(APPEND NXNATIVE_DAV1D_C ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/src/arm/cpu.c)
    file(GLOB NXNATIVE_DAV1D_S ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/src/arm/64/*.S)
    list(FILTER NXNATIVE_DAV1D_S EXCLUDE REGEX "_tmpl\\.S$")
    list(FILTER NXNATIVE_DAV1D_S EXCLUDE REGEX "/util\\.S$")
    # ELF has no symbol underscore prefix (upstream's config.h was generated for Mach-O, PREFIX 1): build against a
    # copy of it with PREFIX 0, which asm.S honours (defined(PREFIX) && PREFIX); the vendored original is untouched.
    file(READ ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/config/config.h NXNATIVE_DAV1D_CONFIG)
    string(REPLACE "#define PREFIX 1" "#define PREFIX 0" NXNATIVE_DAV1D_CONFIG "${NXNATIVE_DAV1D_CONFIG}")
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/dav1d_config)
    file(WRITE ${CMAKE_BINARY_DIR}/dav1d_config/config.h "${NXNATIVE_DAV1D_CONFIG}")
    add_library(nxnative_dav1d STATIC ${NXNATIVE_DAV1D_C} ${NXNATIVE_DAV1D_S})
    target_include_directories(nxnative_dav1d PUBLIC ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/include PRIVATE ${CMAKE_BINARY_DIR}/dav1d_config ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d ${CMAKE_SOURCE_DIR}/dm/third_party/dav1d/config)
    target_compile_options(nxnative_dav1d PRIVATE -O2 -fvisibility=hidden -fno-align-functions)
    set_property(TARGET nxnative_dav1d PROPERTY POSITION_INDEPENDENT_CODE ON)
    file(GLOB_RECURSE NXNATIVE_OPUS_C ${CMAKE_SOURCE_DIR}/dm/third_party/opus/*.c)
    add_library(nxnative_opus STATIC ${NXNATIVE_OPUS_C})
    target_include_directories(nxnative_opus PUBLIC ${CMAKE_SOURCE_DIR}/dm/third_party/opus/include PRIVATE ${CMAKE_SOURCE_DIR}/dm/third_party/opus ${CMAKE_SOURCE_DIR}/dm/third_party/opus/celt ${CMAKE_SOURCE_DIR}/dm/third_party/opus/silk ${CMAKE_SOURCE_DIR}/dm/third_party/opus/silk/float ${CMAKE_SOURCE_DIR}/dm/third_party/opus/src)
    target_compile_definitions(nxnative_opus PRIVATE OPUS_BUILD USE_ALLOCA HAVE_LRINTF HAVE_LRINT)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      target_compile_definitions(nxnative_opus PRIVATE OPUS_ARM_MAY_HAVE_NEON_INTR OPUS_ARM_PRESUME_NEON_INTR OPUS_ARM_PRESUME_AARCH64_NEON_INTR)
    endif()
    target_compile_options(nxnative_opus PRIVATE -O2 -fvisibility=hidden)
    set_property(TARGET nxnative_opus PROPERTY POSITION_INDEPENDENT_CODE ON)
    target_sources(nxnative_core PRIVATE
      ${HOST_DIR}/hle_movie.c
      ${HOST_DIR}/hle_movie_ffmpeg.c
      ${HOST_DIR}/hle_movie_av1.c
      ${HOST_DIR}/hle_codec.c
      ${HOST_DIR}/hle_codec_video.c)
    target_link_libraries(nxnative_core PUBLIC ${NXNATIVE_AVCODEC_LIBRARY} ${NXNATIVE_AVUTIL_LIBRARY} ${NXNATIVE_VPX_LIBRARY} nxnative_dav1d nxnative_opus)
    target_include_directories(nxnative_core PRIVATE ${NXNATIVE_AVCODEC_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/dm/third_party/stb_vorbis)
    target_compile_definitions(nxnative_core PUBLIC NXNATIVE_MOVIES=1)
    message(STATUS "movies: libavcodec ${NXNATIVE_AVCODEC_LIBRARY}, headers ${NXNATIVE_AVCODEC_INCLUDE_DIR}")
  else()
    message(STATUS "movies disabled: libavcodec headers=${NXNATIVE_AVCODEC_INCLUDE_DIR}, libavcodec=${NXNATIVE_AVCODEC_LIBRARY}, libavutil=${NXNATIVE_AVUTIL_LIBRARY}, libvpx=${NXNATIVE_VPX_LIBRARY}")
  endif()
endif()

add_dependencies(nxnative_core game_profile)
