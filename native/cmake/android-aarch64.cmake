# 交叉编译工具链：宿主机 clang(arm64 Linux) + NDK r27c sysroot。
# 说明：本机是 arm64 Ubuntu(proot)，NDK 官方 prebuilt 是 x86_64 可执行文件，
# 无法在本机运行；因此用宿主 clang/lld，配 NDK r27c 的 sysroot（target 侧的
# headers + libc++ + crt），得到官方 r27c 的 bionic/libc++ 环境。
# 用法: cmake -DCMAKE_TOOLCHAIN_FILE=native/cmake/android-aarch64.cmake ...

if(NOT DEFINED KIBO_NDK)
  if(DEFINED ENV{ANDROID_NDK_HOME})
    set(KIBO_NDK $ENV{ANDROID_NDK_HOME})
  else()
    set(KIBO_NDK "/root/workspace/ndk/android-ndk-r27c")
  endif()
endif()
set(KIBO_API 26)

set(NDK_SYSROOT "${KIBO_NDK}/toolchains/llvm/prebuilt/linux-x86_64/sysroot")
if(NOT EXISTS "${KIBO_NDK}/source.properties")
  message(FATAL_ERROR "找不到 NDK: ${KIBO_NDK}（设 ANDROID_NDK_HOME）")
endif()

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET aarch64-linux-android${KIBO_API})
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-android${KIBO_API})
set(CMAKE_SYSROOT "${NDK_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH "${NDK_SYSROOT}" "${NDK_SYSROOT}/usr/lib/aarch64-linux-android/${KIBO_API}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_AR /usr/bin/llvm-ar)
set(CMAKE_RANLIB /usr/bin/llvm-ranlib)
set(CMAKE_LINKER /usr/bin/ld.lld)
# 宿主 clang 需要指向 NDK 的 clang 资源目录（Android 的 compiler-rt builtins 在这里）
set(KIBO_CLANG_RESOURCE_DIR "${KIBO_NDK}/toolchains/llvm/prebuilt/linux-x86_64/lib/clang/18")
set(KIBO_TARGET_LIB_DIR "${NDK_SYSROOT}/usr/lib/aarch64-linux-android")
set(KIBO_UNWIND_LIB "${KIBO_CLANG_RESOURCE_DIR}/lib/linux/aarch64/libunwind.a")
set(KIBO_LIBCXX_STATIC "${KIBO_TARGET_LIB_DIR}/libc++_static.a")
set(KIBO_LIBCXXABI "${KIBO_TARGET_LIB_DIR}/libc++abi.a")

# 注意：CMAKE_SYSTEM_NAME=Linux 与宿主相同，CMake 不会自动加 --target，
# 所以显式把 target triple 写进 flags（否则会按 aarch64-linux-gnu 编，__ANDROID__ 也不会定义）。
set(KIBO_TARGET_FLAG "-target aarch64-linux-android${KIBO_API}")
set(KIBO_COMMON_FLAGS "${KIBO_TARGET_FLAG} -O2 -fPIC -ffunction-sections -fdata-sections -fvisibility=hidden -DANDROID --rtlib=compiler-rt -resource-dir=${KIBO_CLANG_RESOURCE_DIR}")
set(CMAKE_C_FLAGS_INIT "${KIBO_COMMON_FLAGS}")
set(CMAKE_CXX_FLAGS_INIT "${KIBO_COMMON_FLAGS} -stdlib=libc++ -fno-exceptions -fno-rtti")
set(CMAKE_ASM_FLAGS_INIT "${KIBO_COMMON_FLAGS}")
# 静态链接 libc++（不依赖设备上的 libc++_shared.so）
set(KIBO_LINK_FLAGS "${KIBO_TARGET_FLAG} -fuse-ld=lld -nostdlib++ --unwindlib=none -resource-dir=${KIBO_CLANG_RESOURCE_DIR} -Wl,--gc-sections")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${KIBO_LINK_FLAGS}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${KIBO_LINK_FLAGS}")