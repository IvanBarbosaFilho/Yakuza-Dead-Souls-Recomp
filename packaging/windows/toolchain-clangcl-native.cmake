# Native Windows: clang-cl + lld-link against the MSVC CRT + Windows SDK that xwin splatted
# (--use-winsysroot-style) into work/win/xwin/sysroot. No Visual Studio install needed.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

if(NOT DEFINED LLVM_ROOT)
  set(LLVM_ROOT "C:/Program Files/LLVM")
endif()
set(CMAKE_C_COMPILER   "${LLVM_ROOT}/bin/clang-cl.exe")
set(CMAKE_CXX_COMPILER "${LLVM_ROOT}/bin/clang-cl.exe")
set(CMAKE_LINKER       "${LLVM_ROOT}/bin/lld-link.exe")
set(CMAKE_AR           "${LLVM_ROOT}/bin/llvm-lib.exe")
set(CMAKE_RC_COMPILER  "${LLVM_ROOT}/bin/llvm-rc.exe")
set(CMAKE_MT           "${LLVM_ROOT}/bin/llvm-mt.exe")

get_filename_component(_SR "${CMAKE_CURRENT_LIST_DIR}/xwin/sysroot" ABSOLUTE)
file(GLOB _sdkv LIST_DIRECTORIES true "${_SR}/Windows Kits/10/Include/*")
list(GET _sdkv 0 _sdkv)
get_filename_component(_sdkv "${_sdkv}" NAME)

set(CMAKE_C_FLAGS_INIT   "--target=x86_64-pc-windows-msvc \"/winsysroot${_SR}\"")
set(CMAKE_CXX_FLAGS_INIT "--target=x86_64-pc-windows-msvc \"/winsysroot${_SR}\"")
set(CMAKE_RC_FLAGS_INIT  "-I\"${_SR}/Windows Kits/10/Include/${_sdkv}/um\" -I\"${_SR}/Windows Kits/10/Include/${_sdkv}/shared\"")

set(_lib "\"/winsysroot:${_SR}\"")
set(CMAKE_EXE_LINKER_FLAGS_INIT    "${_lib}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_lib}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_lib}")

# xwin ships no debug CRT (msvcrtd/ucrtd): CMake's compiler checks must not use Debug.
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
