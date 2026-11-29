# SPDX-License-Identifier: EUPL-1.2
# trebucket's Windows helpers for discs under Wine, built with the mingw
# cross compilers into <build>/wine/<arch>/ and installed to
# <datadir>/trebucket/wine/<arch>/, which is where trebucket looks for them,
# next to its binary (core/wineprefix.h wineHelper()):
#  - trbcda.dll, the MCI cdaudio driver it puts in the Wine prefixes of
#    games with discs (trbcda.c). i386 is required (the games are 32-bit);
#    x86_64 is for 64-bit callers in a win64 prefix and is built when its
#    compiler is found.
#  - trbdisc.exe, which changes the disc in a drive while a game runs
#    (trbdisc.c); i386 only, it runs in any prefix.

find_program(TREBUCKET_MINGW_I686 NAMES i686-w64-mingw32-gcc)
find_program(TREBUCKET_WINDRES_I686 NAMES i686-w64-mingw32-windres)
if(NOT TREBUCKET_MINGW_I686 OR NOT TREBUCKET_WINDRES_I686)
  message(FATAL_ERROR "i686-w64-mingw32-gcc/windres not found (the CD audio driver for Wine): "
                      "install a mingw-w64 toolchain, or configure with -DTREBUCKET_CDAUDIO=OFF "
                      "(CD audio tracks are then not played under Wine)")
endif()
find_program(TREBUCKET_MINGW_X86_64 NAMES x86_64-w64-mingw32-gcc)
find_program(TREBUCKET_WINDRES_X86_64 NAMES x86_64-w64-mingw32-windres)

set(TREBUCKET_WINE_DIR ${CMAKE_BINARY_DIR}/wine)
set(_cda_src ${CMAKE_CURRENT_SOURCE_DIR}/trbcda.c)
set(_cda_rc ${CMAKE_CURRENT_SOURCE_DIR}/trbcda.rc)
set(_cda_dlls)

function(trebucket_cda arch cc windres)
  set(out ${TREBUCKET_WINE_DIR}/${arch}/trbcda.dll)
  set(res ${CMAKE_CURRENT_BINARY_DIR}/trbcda-${arch}.res)
  add_custom_command(
    OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${TREBUCKET_WINE_DIR}/${arch}
    COMMAND ${windres} ${_cda_rc} -O coff -o ${res}
    COMMAND ${cc} -O2 -Wall -Wextra -Wno-unused-parameter -shared -o ${out}
            ${_cda_src} ${res} -lwinmm -Wl,--kill-at -static-libgcc -s
    DEPENDS ${_cda_src} ${_cda_rc}
    COMMENT "Building trbcda.dll (${arch})"
    VERBATIM)
  install(FILES ${out} DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket/wine/${arch})
  set(_cda_dlls ${_cda_dlls} ${out} PARENT_SCOPE)
endfunction()

include(GNUInstallDirs)
trebucket_cda(i386 ${TREBUCKET_MINGW_I686} ${TREBUCKET_WINDRES_I686})

set(_disc_exe ${TREBUCKET_WINE_DIR}/i386/trbdisc.exe)
set(_disc_src ${CMAKE_CURRENT_SOURCE_DIR}/trbdisc.c)
add_custom_command(
  OUTPUT ${_disc_exe}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${TREBUCKET_WINE_DIR}/i386
  COMMAND ${TREBUCKET_MINGW_I686} -O2 -Wall -Wextra -municode -o ${_disc_exe} ${_disc_src} -static-libgcc -s
  DEPENDS ${_disc_src}
  COMMENT "Building trbdisc.exe"
  VERBATIM)
install(PROGRAMS ${_disc_exe} DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket/wine/i386)
list(APPEND _cda_dlls ${_disc_exe})
if(TREBUCKET_MINGW_X86_64 AND TREBUCKET_WINDRES_X86_64)
  trebucket_cda(x86_64 ${TREBUCKET_MINGW_X86_64} ${TREBUCKET_WINDRES_X86_64})
else()
  message(STATUS "trebucket: no x86_64-w64-mingw32-gcc, trbcda.dll built for i386 only")
endif()

# mcicheck.exe for the Wine test (tests/wine/).
if(TREBUCKET_TESTS)
  set(_mcicheck ${TREBUCKET_WINE_DIR}/mcicheck.exe)
  add_custom_command(
    OUTPUT ${_mcicheck}
    COMMAND ${TREBUCKET_MINGW_I686} -O2 -Wall -o ${_mcicheck}
            ${PROJECT_SOURCE_DIR}/tests/wine/mcicheck.c -lwinmm
    DEPENDS ${PROJECT_SOURCE_DIR}/tests/wine/mcicheck.c
    COMMENT "Building mcicheck.exe"
    VERBATIM)
  list(APPEND _cda_dlls ${_mcicheck})
endif()

add_custom_target(trebucket_cdaudio ALL DEPENDS ${_cda_dlls})
