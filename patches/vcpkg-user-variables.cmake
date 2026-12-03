# Copied by scripts/build-ladybird.sh to upstream/Meta/CMake/vcpkg/user-variables.cmake, which every
# Ladybird triplet includes (base-triplets/*.cmake). Per-port fixes for building on Alpine (musl).

# musl's wchar_t holds ISO 10646 code points, but clang only predefines __STDC_ISO_10646__ for glibc.
if(PORT STREQUAL "libedit")
    string(APPEND VCPKG_C_FLAGS " -D__STDC_ISO_10646__=201103L")
    string(APPEND VCPKG_CXX_FLAGS " -D__STDC_ISO_10646__=201103L")
endif()

# NB: vcpkg leaves this file out of a port's ABI hash, so a change here does not rebuild a port that is already in the
#     binary cache. Changes to ports that are already built belong in a patch to their overlay port instead.
