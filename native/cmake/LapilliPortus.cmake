# Portus (LUDIARS): the I/O-free core of the service-to-service protocol (frames, CBOR, chain messages).
# Used by Lapilli::service only, so nothing here runs while LAPILLI_NATIVE_SERVICE is OFF (the default).
#
#   - an existing portus::portus target is reused (a consumer that already links Portus keeps one copy)
#   - otherwise the pinned commit is built from source; FETCHCONTENT_SOURCE_DIR_PORTUS points at a local copy
include_guard(GLOBAL)

if(NOT TARGET portus::portus)
  # Portus finds Lorica as an installed package. This build already has the targets, so answer that
  # find_package() with an empty config instead of asking for a second copy.
  set(lapilli_lorica_redirect "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/lorica-config.cmake")
  if(NOT EXISTS "${lapilli_lorica_redirect}")
    file(WRITE "${lapilli_lorica_redirect}" "# The Lorica targets are provided by Lapilli (LapilliPortus.cmake).\n")
    file(WRITE "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/lorica-config-version.cmake"
      "set(PACKAGE_VERSION 0.1.0)\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n")
  endif()
  set(PORTUS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(PORTUS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(PORTUS_WITH_POSTGRES OFF CACHE STRING "" FORCE)
  FetchContent_Declare(portus
    GIT_REPOSITORY https://github.com/LUDIARS/Portus.git
    GIT_TAG 3d6d5d235891db5d4eb8d62b1a137481b43cca9b
    SOURCE_SUBDIR cpp)
  FetchContent_MakeAvailable(portus)
endif()
