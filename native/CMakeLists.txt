cmake_minimum_required(VERSION 3.18)
project(kibo C CXX ASM)

# KIBO_LITE=ON：只加载 native + IPC/日志，不注册功能、不装 hook、不起 tick/lua
# （用来二分"注入本身被 ACE 杀"还是"功能代码导致闪退"）
option(KIBO_LITE "build lite native (no features/hooks/lua)" OFF)
option(KIBO_HOOKPROBE "only install one inline hook (ACE detection test)" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(NOT DEFINED KIBO_NDK)
  if(DEFINED ENV{ANDROID_NDK_HOME})
    set(KIBO_NDK $ENV{ANDROID_NDK_HOME})
  else()
    set(KIBO_NDK /root/workspace/ndk/android-ndk-r27c)
  endif()
endif()

# ---------------------------------------------------------------- third_party
set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)

add_library(imgui STATIC
  ${IMGUI_DIR}/imgui.cpp
  ${IMGUI_DIR}/imgui_draw.cpp
  ${IMGUI_DIR}/imgui_tables.cpp
  ${IMGUI_DIR}/imgui_widgets.cpp
  ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
  ${IMGUI_DIR}/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui PUBLIC
  ${IMGUI_DIR}
  ${IMGUI_DIR}/backends
)
target_compile_definitions(imgui PUBLIC
  IMGUI_IMPL_OPENGL_ES3
  IMGUI_IMPL_OPENGL_LOADER_CUSTOM=
  IMGUI_IMPL_VULKAN_NO_PROTOTYPES
)

# ---------------------------------------------------------------- ShadowHook（arm64 inline hook）
# 上游：https://github.com/bytedance/android-inline-hook v2.0.1（commit 5a37217），
# 源码 vendor 在 third_party/shadowhook；按 C 语言静态编进 libkibo.so，
# 负责指令重定位 / trampoline / island（函数中间也能 hook）。
# 上游自带的 CMakeLists 依赖 cmake 4.x + ANDROID_ABI，这里直接用本项目的交叉工具链编源码。
set(SHADOWHOOK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/shadowhook/src/main/cpp)
file(GLOB SHADOWHOOK_SRC
  ${SHADOWHOOK_DIR}/*.c
  ${SHADOWHOOK_DIR}/arch/arm64/*.c
  ${SHADOWHOOK_DIR}/arch/arm64/*.S
  ${SHADOWHOOK_DIR}/common/*.c
  ${SHADOWHOOK_DIR}/third_party/xdl/*.c)
add_library(shadowhook STATIC ${SHADOWHOOK_SRC})
target_include_directories(shadowhook PRIVATE
  ${SHADOWHOOK_DIR}
  ${SHADOWHOOK_DIR}/include
  ${SHADOWHOOK_DIR}/arch/arm64
  ${SHADOWHOOK_DIR}/common
  ${SHADOWHOOK_DIR}/third_party/xdl
  ${SHADOWHOOK_DIR}/third_party/bsd
  ${SHADOWHOOK_DIR}/third_party/lss
)
# 静态集成补丁（见 third_party/shadowhook/KIBO-VENDOR.md）：
# 没有辅助库 libshadowhook_nothing.so 时跳过 soinfo 内存扫描（只影响 dl_init 回调）。
target_compile_definitions(shadowhook PRIVATE SH_CONFIG_STATIC_NO_NOTHING)
target_compile_options(shadowhook PRIVATE -Os -ffunction-sections -fdata-sections)
target_include_directories(shadowhook PUBLIC ${SHADOWHOOK_DIR}/include)
target_link_libraries(shadowhook PUBLIC log)

# ---------------------------------------------------------------- libkibo.so
# 源码：hook（ShadowHook 封装）/json 复用；menu.cpp 提供 MenuModel::Parse/BuildPlaceholder。
# 悬浮窗宿主（JNI + EGL/ImGui）在 src/jni/，按 menu_ui.hpp 契约每帧调 kibo::MenuUiFrame。
# 源码：src 下所有 .cpp 自动收集（各模块自己加文件，不用改这里）。
file(GLOB_RECURSE KIBO_SRC CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
list(REMOVE_ITEM KIBO_SRC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/jni/menu_ui_fallback.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hooktest/standalone/standalone_main.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hooktest/desktop/desktop_selftest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/standalone/luatest_main.cpp)

add_library(kibo SHARED ${KIBO_SRC})

target_include_directories(kibo PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# 需要 C++ 异常：il2cpp 方法会抛 Il2CppExceptionWrapper，
# 禁用异常时无法 catch，会直接 SIGABRT（2026-12-09 实测）。
target_compile_options(kibo PRIVATE -fexceptions)
target_compile_definitions(kibo PRIVATE KIBO_VERSION="0.1.0")

# 系统库只从 NDK sysroot 找
target_link_libraries(kibo
  imgui
  shadowhook
  z
  android
  log
  EGL
  GLESv3
  dl
  m
)

set_target_properties(kibo PROPERTIES
  OUTPUT_NAME kibo
  PREFIX "lib"
  LINKER_LANGUAGE CXX
)

# 不额外打包 libc++_shared.so：静态链接 libc++（模板/STL 全在 so 内）
target_link_libraries(kibo
  ${KIBO_LIBCXX_STATIC}
  ${KIBO_LIBCXXABI}
  ${KIBO_UNWIND_LIB}
)

# ---------------------------------------------------------------- 设备端 hook 自检程序
# 不进 APK；verify.sh 里 cmake --build ... --target hooktest_runner 后，用
# /system/bin/linker64 直接在本机 Android 上跑（hook 本地函数 + 函数中间 + libc getpid）。
add_executable(hooktest_runner EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hooktest/standalone/standalone_main.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hooktest/hooktest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hook.cpp
)
target_include_directories(hooktest_runner PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(hooktest_runner
  shadowhook
  log
  dl
  m
  ${KIBO_LIBCXX_STATIC}
  ${KIBO_LIBCXXABI}
  ${KIBO_UNWIND_LIB}
)

# ---------------------------------------------------------------- 设备端 Lua 桥自检程序
# 用游戏同款 libxlua.so 在离线进程里 new 一个 lua_State，反复调 lua_pcallk 触发注入，
# 验证返回值 / 错误串 / 栈还原。不进 APK；构建后：
#   KIBO_LUA_LIB=/path/libxlua.so /system/bin/linker64 build/native/luatest_runner
add_executable(luatest_runner EXCLUDE_FROM_ALL
  ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/standalone/luatest_main.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/lua_api.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/lua_bridge.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/lua_catalog.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/kibo_lua_assets.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hook.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/hooktest/hooktest.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/json.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/log.cpp
)
target_include_directories(luatest_runner PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(luatest_runner
  shadowhook
  log
  dl
  m
  ${KIBO_LIBCXX_STATIC}
  ${KIBO_LIBCXXABI}
  ${KIBO_UNWIND_LIB}
)

if(KIBO_LITE)
  target_compile_definitions(kibo PRIVATE KIBO_LITE=1)
endif()
if(KIBO_HOOKPROBE)
  target_compile_definitions(kibo PRIVATE KIBO_HOOKPROBE=1)
endif()