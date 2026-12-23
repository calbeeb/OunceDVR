cmake_minimum_required(VERSION 3.16)
project(OunceDVR LANGUAGES C)

option(OUNCEDVR_ENABLE_USB "Enable USB-C capture via libusb-1.0 if available" ON)
option(OUNCEDVR_CONSOLE "Keep console window attached on Windows" OFF)
option(OUNCEDVR_BUNDLE_DLLS "Copy required runtime DLLs next to OunceDVR.exe on Windows" ON)
option(OUNCEDVR_MACOS_BUNDLE "Build a macOS .app bundle" OFF)

# Default to Release for single-config generators (Make, Ninja)
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(OUNCEDVR_OUTPUT_DIR "${CMAKE_BINARY_DIR}/dist")

add_executable(OunceDVR
    OunceDVR.c
    viewer_font_atlas.h
)

set_target_properties(OunceDVR PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY "${OUNCEDVR_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${OUNCEDVR_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${OUNCEDVR_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${OUNCEDVR_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${OUNCEDVR_OUTPUT_DIR}"
)

if(MSVC)
    target_compile_options(OunceDVR PRIVATE /W3)
    target_compile_definitions(OunceDVR PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(OunceDVR PRIVATE -Wall -Wextra)
endif()

# Platform subsystem & system libraries
if(WIN32)
    target_link_libraries(OunceDVR PRIVATE ws2_32)
    if(MINGW)
        target_link_options(OunceDVR PRIVATE -static-libgcc)
    endif()
    if(NOT OUNCEDVR_CONSOLE)
        set_target_properties(OunceDVR PROPERTIES WIN32_EXECUTABLE TRUE)
        if(MSVC)
            # OunceDVR.c defines SDL_MAIN_HANDLED and provides standard main()
            target_link_options(OunceDVR PRIVATE /ENTRY:mainCRTStartup)
        elseif(MINGW)
            # WIN32 + SDL_MAIN_HANDLED uses main() directly; avoid WinMain entry error on MSYS2/MinGW-w64
            target_link_options(OunceDVR PRIVATE -Wl,-e,mainCRTStartup)
        endif()
    endif()
elseif(APPLE)
    target_link_libraries(OunceDVR PRIVATE m)
    if(OUNCEDVR_MACOS_BUNDLE)
        set_target_properties(OunceDVR PROPERTIES
            MACOSX_BUNDLE TRUE
            MACOSX_BUNDLE_BUNDLE_NAME "OunceDVR"
            MACOSX_BUNDLE_GUI_IDENTIFIER "org.ouncedvr.viewer"
        )
    endif()
else()
    target_link_libraries(OunceDVR PRIVATE m)
endif()

find_package(PkgConfig QUIET)
set(OUNCEDVR_DLL_SEARCH_DIRS "")

# --- SDL2 ---
find_package(SDL2 CONFIG QUIET)
if(TARGET SDL2::SDL2)
    target_link_libraries(OunceDVR PRIVATE SDL2::SDL2)
    if(DEFINED SDL2_DIR)
        get_filename_component(_sdl2_prefix "${SDL2_DIR}/../.." ABSOLUTE)
        list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_sdl2_prefix}/bin")
    endif()
elseif(TARGET SDL2::SDL2-static)
    target_link_libraries(OunceDVR PRIVATE SDL2::SDL2-static)
elseif(PkgConfig_FOUND)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    target_link_libraries(OunceDVR PRIVATE PkgConfig::SDL2)
    foreach(_d IN LISTS SDL2_LIBRARY_DIRS)
        get_filename_component(_p "${_d}/../bin" ABSOLUTE)
        list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_p}" "${_d}")
    endforeach()
else()
    message(FATAL_ERROR "SDL2 not found. Install SDL2 via your package manager, Homebrew, MSYS2, or vcpkg.")
endif()

# --- FFmpeg (libavcodec, libavutil, libswscale) ---
# Optional -DFFMPEG_ROOT=<dir> lets you point to a lean prebuilt FFmpeg shared
# package (e.g. BtbN / gyan.dev ffmpeg-*-shared) instead of MSYS2's 100-DLL build.
set(FFMPEG_ROOT "" CACHE PATH "Optional root directory of a standalone FFmpeg shared SDK (contains include/, lib/, bin/)")
set(OUNCEDVR_FFMPEG_FOUND FALSE)

if(FFMPEG_ROOT)
    find_path(AVCODEC_INCLUDE_DIR libavcodec/avcodec.h
        HINTS "${FFMPEG_ROOT}/include" NO_DEFAULT_PATH)
    find_library(AVCODEC_LIBRARY NAMES avcodec libavcodec
        HINTS "${FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/bin" NO_DEFAULT_PATH)
    find_library(AVUTIL_LIBRARY NAMES avutil libavutil
        HINTS "${FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/bin" NO_DEFAULT_PATH)
    find_library(SWSCALE_LIBRARY NAMES swscale libswscale
        HINTS "${FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/bin" NO_DEFAULT_PATH)
    if(AVCODEC_INCLUDE_DIR AND AVCODEC_LIBRARY AND AVUTIL_LIBRARY AND SWSCALE_LIBRARY)
        target_include_directories(OunceDVR PRIVATE "${AVCODEC_INCLUDE_DIR}")
        target_link_libraries(OunceDVR PRIVATE
            "${AVCODEC_LIBRARY}"
            "${AVUTIL_LIBRARY}"
            "${SWSCALE_LIBRARY}"
        )
        list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${FFMPEG_ROOT}/bin" "${FFMPEG_ROOT}/lib")
        set(OUNCEDVR_FFMPEG_FOUND TRUE)
    else()
        message(FATAL_ERROR "FFMPEG_ROOT='${FFMPEG_ROOT}' does not contain FFmpeg include/ and lib/ files.")
    endif()
endif()

if(NOT OUNCEDVR_FFMPEG_FOUND AND PkgConfig_FOUND)
    pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil libswscale)
    if(FFMPEG_FOUND)
        target_link_libraries(OunceDVR PRIVATE PkgConfig::FFMPEG)
        foreach(_d IN LISTS FFMPEG_LIBRARY_DIRS)
            get_filename_component(_p "${_d}/../bin" ABSOLUTE)
            list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_p}" "${_d}")
        endforeach()
        set(OUNCEDVR_FFMPEG_FOUND TRUE)
    endif()
endif()

if(NOT OUNCEDVR_FFMPEG_FOUND)
    find_path(AVCODEC_INCLUDE_DIR libavcodec/avcodec.h)
    find_library(AVCODEC_LIBRARY NAMES avcodec libavcodec)
    find_library(AVUTIL_LIBRARY NAMES avutil libavutil)
    find_library(SWSCALE_LIBRARY NAMES swscale libswscale)
    if(AVCODEC_INCLUDE_DIR AND AVCODEC_LIBRARY AND AVUTIL_LIBRARY AND SWSCALE_LIBRARY)
        target_include_directories(OunceDVR PRIVATE "${AVCODEC_INCLUDE_DIR}")
        target_link_libraries(OunceDVR PRIVATE
            "${AVCODEC_LIBRARY}"
            "${AVUTIL_LIBRARY}"
            "${SWSCALE_LIBRARY}"
        )
        get_filename_component(_ff_lib_dir "${AVCODEC_LIBRARY}" DIRECTORY)
        get_filename_component(_ff_bin_dir "${_ff_lib_dir}/../bin" ABSOLUTE)
        list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_ff_bin_dir}" "${_ff_lib_dir}")
        set(OUNCEDVR_FFMPEG_FOUND TRUE)
    endif()
endif()

if(NOT OUNCEDVR_FFMPEG_FOUND)
    message(FATAL_ERROR "FFmpeg (libavcodec, libavutil, libswscale) not found. Install FFmpeg dev packages via apt/pacman/Homebrew/vcpkg.")
endif()

# --- Optional libusb-1.0 (USB-C capture) ---
set(OUNCEDVR_USB_FOUND FALSE)
if(OUNCEDVR_ENABLE_USB)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBUSB QUIET IMPORTED_TARGET libusb-1.0)
        if(LIBUSB_FOUND)
            target_link_libraries(OunceDVR PRIVATE PkgConfig::LIBUSB)
            foreach(_d IN LISTS LIBUSB_LIBRARY_DIRS)
                get_filename_component(_p "${_d}/../bin" ABSOLUTE)
                list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_p}" "${_d}")
            endforeach()
            set(OUNCEDVR_USB_FOUND TRUE)
        endif()
    endif()

    if(NOT OUNCEDVR_USB_FOUND)
        find_path(LIBUSB_INCLUDE_DIR NAMES libusb-1.0/libusb.h libusb.h)
        find_library(LIBUSB_LIBRARY NAMES usb-1.0 libusb-1.0)
        if(LIBUSB_INCLUDE_DIR AND LIBUSB_LIBRARY)
            target_include_directories(OunceDVR PRIVATE "${LIBUSB_INCLUDE_DIR}")
            target_link_libraries(OunceDVR PRIVATE "${LIBUSB_LIBRARY}")
            get_filename_component(_usb_lib_dir "${LIBUSB_LIBRARY}" DIRECTORY)
            get_filename_component(_usb_bin_dir "${_usb_lib_dir}/../bin" ABSOLUTE)
            list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_usb_bin_dir}" "${_usb_lib_dir}")
            set(OUNCEDVR_USB_FOUND TRUE)
        endif()
    endif()
endif()

if(OUNCEDVR_USB_FOUND)
    target_compile_definitions(OunceDVR PRIVATE HAVE_LIBUSB=1)
    message(STATUS "OunceDVR: Wi-Fi/LAN + USB-C (libusb-1.0 enabled)")
else()
    message(STATUS "OunceDVR: Wi-Fi/LAN only (libusb-1.0 not found or disabled)")
endif()

# --- Windows standalone DLL bundling into build/dist/ ---
if(WIN32 AND OUNCEDVR_BUNDLE_DLLS)
    get_filename_component(_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
    list(APPEND OUNCEDVR_DLL_SEARCH_DIRS "${_cc_dir}")
    list(REMOVE_DUPLICATES OUNCEDVR_DLL_SEARCH_DIRS)

    set(_bundle_script "${CMAKE_CURRENT_BINARY_DIR}/bundle_dlls_$<CONFIG>.cmake")
    file(GENERATE OUTPUT "${_bundle_script}" CONTENT
"if(POLICY CMP0207)
    cmake_policy(SET CMP0207 NEW)
endif()
set(_exe \"$<TARGET_FILE:OunceDVR>\")
set(_out \"$<TARGET_FILE_DIR:OunceDVR>\")
set(_dirs \"${OUNCEDVR_DLL_SEARCH_DIRS}\")
list(APPEND _dirs \"\${_out}\")

# Also search existing directories on PATH (e.g. MSYS2 / vcpkg / custom FFmpeg bin)
file(TO_CMAKE_PATH \"\$ENV{PATH}\" _path_list)
foreach(_p IN LISTS _path_list)
    if(_p AND EXISTS \"\${_p}\")
        list(APPEND _dirs \"\${_p}\")
    endif()
endforeach()

set(_existing_dirs \"\")
foreach(_d IN LISTS _dirs)
    if(_d AND EXISTS \"\${_d}\")
        list(APPEND _existing_dirs \"\${_d}\")
    endif()
endforeach()
list(REMOVE_DUPLICATES _existing_dirs)

file(GET_RUNTIME_DEPENDENCIES
    EXECUTABLES \"\${_exe}\"
    RESOLVED_DEPENDENCIES_VAR _resolved
    UNRESOLVED_DEPENDENCIES_VAR _unresolved
    DIRECTORIES \${_existing_dirs}
    PRE_EXCLUDE_REGEXES
        \"^[Aa][Pp][Ii]-[Mm][Ss]-.*\"
        \"^[Ee][Xx][Tt]-[Mm][Ss]-.*\"
        \"^[Hh][Vv][Ss][Ii].*\"
    POST_EXCLUDE_REGEXES
        \".*[Ww][Ii][Nn][Dd][Oo][Ww][Ss]/[Ss][Yy][Ss][Tt][Ee][Mm]32/.*\"
        \".*[Ww][Ii][Nn][Dd][Oo][Ww][Ss]/[Ss][Yy][Ss][Ww][Oo][Ww]64/.*\"
        \".*[Ww][Ii][Nn][Dd][Oo][Ww][Ss]/[Ww][Ii][Nn][Ss][Xx][Ss]/.*\"
)

set(_copied 0)
foreach(_dll IN LISTS _resolved)
    get_filename_component(_name \"\${_dll}\" NAME)
    if(NOT \"\${_dll}\" STREQUAL \"\${_out}/\${_name}\")
        file(COPY \"\${_dll}\" DESTINATION \"\${_out}\" FOLLOW_SYMLINK_CHAIN)
        math(EXPR _copied \"\${_copied} + 1\")
    endif()
endforeach()

# sdl2-compat loads SDL3.dll dynamically via LoadLibrary (not in PE imports).
# If SDL3.dll sits next to the resolved SDL2.dll (or in search dirs), bundle it too.
set(_sdl3_dll \"\")
foreach(_dll IN LISTS _resolved)
    get_filename_component(_name \"\${_dll}\" NAME)
    string(TOLOWER \"\${_name}\" _name_lc)
    if(_name_lc STREQUAL \"sdl2.dll\")
        get_filename_component(_sdl2_dir \"\${_dll}\" DIRECTORY)
        if(EXISTS \"\${_sdl2_dir}/SDL3.dll\")
            set(_sdl3_dll \"\${_sdl2_dir}/SDL3.dll\")
            break()
        endif()
    endif()
endforeach()

if(NOT _sdl3_dll AND EXISTS \"\${_out}/SDL2.dll\")
    foreach(_d IN LISTS _existing_dirs)
        if(EXISTS \"\${_d}/SDL3.dll\")
            set(_sdl3_dll \"\${_d}/SDL3.dll\")
            break()
        endif()
    endforeach()
endif()

if(_sdl3_dll)
    if(NOT EXISTS \"\${_out}/SDL3.dll\")
        file(COPY \"\${_sdl3_dll}\" DESTINATION \"\${_out}\" FOLLOW_SYMLINK_CHAIN)
        math(EXPR _copied \"\${_copied} + 1\")
    endif()
    file(GET_RUNTIME_DEPENDENCIES
        LIBRARIES \"\${_sdl3_dll}\"
        RESOLVED_DEPENDENCIES_VAR _sdl3_resolved
        UNRESOLVED_DEPENDENCIES_VAR _sdl3_unresolved
        DIRECTORIES \${_existing_dirs}
        PRE_EXCLUDE_REGEXES
            \"^[Aa][Pp][Ii]-[Mm][Ss]-.*\"
            \"^[Ee][Xx][Tt]-[Mm][Ss]-.*\"
            \"^[Hh][Vv][Ss][Ii].*\"
        POST_EXCLUDE_REGEXES
            \".*[Ww][Ii][Nn][Dd][Oo][Ww][Ss]/[Ss][Yy][Ss][Tt][Ee][Mm]32/.*\"
            \".*[Ww][Ii][Nn][Dd][Oo][Ww][Ss]/[Ss][Yy][Ss][Ww][Oo][Ww]64/.*\"
            \".*[Ww][Ii][Nn][Dd][Oo][Ww][Ss]/[Ww][Ii][Nn][Ss][Xx][Ss]/.*\"
    )
    foreach(_dll IN LISTS _sdl3_resolved)
        get_filename_component(_name \"\${_dll}\" NAME)
        if(NOT EXISTS \"\${_out}/\${_name}\")
            file(COPY \"\${_dll}\" DESTINATION \"\${_out}\" FOLLOW_SYMLINK_CHAIN)
            math(EXPR _copied \"\${_copied} + 1\")
        endif()
    endforeach()
    if(_sdl3_unresolved)
        list(APPEND _unresolved \${_sdl3_unresolved})
    endif()
endif()

message(STATUS \"Bundled \${_copied} runtime DLL(s) into \${_out}\")
if(_unresolved)
    message(WARNING \"Unresolved DLL dependencies: \${_unresolved}\")
endif()
")

    add_custom_command(TARGET OunceDVR POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -P "${_bundle_script}"
        COMMENT "Bundling runtime DLLs into $<TARGET_FILE_DIR:OunceDVR>"
    )
endif()

# --- Bundle OunceDVR + third-party licenses into build/dist/licenses/ ---
set(_lic_prefixes "")
foreach(_d IN LISTS OUNCEDVR_DLL_SEARCH_DIRS)
    if(_d)
        get_filename_component(_p "${_d}/.." ABSOLUTE)
        list(APPEND _lic_prefixes "${_d}" "${_p}")
    endif()
endforeach()
get_filename_component(_cc_bin_dir "${CMAKE_C_COMPILER}" DIRECTORY)
get_filename_component(_cc_prefix "${_cc_bin_dir}/.." ABSOLUTE)
list(APPEND _lic_prefixes "${_cc_prefix}")
if(CMAKE_PREFIX_PATH)
    list(APPEND _lic_prefixes ${CMAKE_PREFIX_PATH})
endif()
if(APPLE)
    list(APPEND _lic_prefixes "/opt/homebrew" "/usr/local")
elseif(UNIX)
    list(APPEND _lic_prefixes "/usr" "/usr/local")
endif()
list(REMOVE_DUPLICATES _lic_prefixes)

set(_license_script "${CMAKE_CURRENT_BINARY_DIR}/bundle_licenses_$<CONFIG>.cmake")
file(GENERATE OUTPUT "${_license_script}" CONTENT
"set(_out \"$<TARGET_FILE_DIR:OunceDVR>/licenses\")
file(MAKE_DIRECTORY \"\${_out}\")
set(_prefixes \"${_lic_prefixes}\")
set(_repo_license \"${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE\")
set(_ffmpeg_root \"${FFMPEG_ROOT}\")
set(_have_usb \"${OUNCEDVR_USB_FOUND}\")

function(_copy_first_license _label _dest_name)
    foreach(_cand IN LISTS ARGN)
        if(_cand AND EXISTS \"\${_cand}\" AND NOT IS_DIRECTORY \"\${_cand}\")
            configure_file(\"\${_cand}\" \"\${_out}/\${_dest_name}\" COPYONLY)
            message(STATUS \"Bundled \${_label} license: \${_dest_name}\")
            return()
        endif()
    endforeach()
    message(WARNING \"Could not locate \${_label} license file to copy into \${_out}\")
endfunction()

# 1. OunceDVR (MIT)
_copy_first_license(\"OunceDVR\" \"OunceDVR-LICENSE.txt\"
    \"\${_repo_license}\"
    \"${CMAKE_CURRENT_SOURCE_DIR}/LICENSE\"
)

# 2. SDL2 / sdl2-compat (zlib)
set(_sdl2_cands \"\")
foreach(_p IN LISTS _prefixes)
    list(APPEND _sdl2_cands
        \"\${_p}/share/licenses/SDL2/LICENSE.txt\"
        \"\${_p}/share/licenses/sdl2/LICENSE.txt\"
        \"\${_p}/share/licenses/sdl2-compat/LICENSE.txt\"
        \"\${_p}/share/sdl2/copyright\"
        \"\${_p}/share/doc/libsdl2-dev/copyright\"
        \"\${_p}/share/doc/SDL2/LICENSE.txt\"
        \"\${_p}/opt/sdl2/LICENSE.txt\"
        \"\${_p}/opt/sdl2-compat/LICENSE.txt\"
    )
endforeach()
_copy_first_license(\"SDL2\" \"SDL2-LICENSE.txt\" \${_sdl2_cands})

# 2b. SDL3 (zlib, only when sdl2-compat / SDL3 is present)
foreach(_p IN LISTS _prefixes)
    foreach(_cand
        \"\${_p}/share/licenses/sdl3/LICENSE.txt\"
        \"\${_p}/share/licenses/SDL3/LICENSE.txt\"
        \"\${_p}/opt/sdl3/LICENSE.txt\"
    )
        if(EXISTS \"\${_cand}\" AND NOT IS_DIRECTORY \"\${_cand}\")
            configure_file(\"\${_cand}\" \"\${_out}/SDL3-LICENSE.txt\" COPYONLY)
            message(STATUS \"Bundled SDL3 license: SDL3-LICENSE.txt\")
            break()
        endif()
    endforeach()
    if(EXISTS \"\${_out}/SDL3-LICENSE.txt\")
        break()
    endif()
endforeach()

# 3. FFmpeg (LGPL / GPL depending on build)
set(_ff_cands \"\")
if(_ffmpeg_root)
    list(APPEND _ff_cands
        \"\${_ffmpeg_root}/LICENSE.txt\"
        \"\${_ffmpeg_root}/LICENSE.md\"
        \"\${_ffmpeg_root}/LICENSE\"
        \"\${_ffmpeg_root}/COPYING.GPLv3\"
        \"\${_ffmpeg_root}/COPYING.GPLv2\"
        \"\${_ffmpeg_root}/COPYING.LGPLv2.1\"
    )
endif()
foreach(_p IN LISTS _prefixes)
    list(APPEND _ff_cands
        \"\${_p}/share/licenses/ffmpeg/LICENSE.md\"
        \"\${_p}/share/licenses/ffmpeg/LICENSE\"
        \"\${_p}/share/licenses/ffmpeg/COPYING.GPLv3\"
        \"\${_p}/share/licenses/ffmpeg/COPYING.GPLv2\"
        \"\${_p}/share/licenses/ffmpeg/COPYING.LGPLv2.1\"
        \"\${_p}/share/ffmpeg/copyright\"
        \"\${_p}/share/doc/ffmpeg/LICENSE.md\"
        \"\${_p}/share/doc/libavcodec-dev/copyright\"
        \"\${_p}/opt/ffmpeg/LICENSE.md\"
    )
endforeach()
_copy_first_license(\"FFmpeg\" \"FFmpeg-LICENSE.txt\" \${_ff_cands})

# 4. libusb-1.0 (LGPLv2.1, only when enabled & linked)
if(_have_usb)
    set(_usb_cands \"\")
    foreach(_p IN LISTS _prefixes)
        list(APPEND _usb_cands
            \"\${_p}/share/licenses/libusb/COPYING\"
            \"\${_p}/share/licenses/libusb-1.0/COPYING\"
            \"\${_p}/share/libusb/copyright\"
            \"\${_p}/share/doc/libusb-1.0-0-dev/copyright\"
            \"\${_p}/opt/libusb/COPYING\"
        )
    endforeach()
    _copy_first_license(\"libusb\" \"libusb-LICENSE.txt\" \${_usb_cands})
endif()
")

add_custom_command(TARGET OunceDVR POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -P "${_license_script}"
    COMMENT "Bundling licenses into $<TARGET_FILE_DIR:OunceDVR>/licenses"
)