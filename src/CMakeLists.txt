cmake_minimum_required(VERSION 3.20)
project(OpenSteamTool VERSION 1.5.4.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(OPENSTEAMTOOL_VERSION "${PROJECT_VERSION}" CACHE STRING "Version string embedded into OpenSteamTool.dll")

# Allow CMAKE_MSVC_RUNTIME_LIBRARY to control runtime selection for all targets,
# including dependencies pulled in via FetchContent.
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()

# Static MSVC runtime everywhere, so the resulting DLL has no extra runtime
# dependencies. Must be set BEFORE FetchContent_MakeAvailable so the fetched
# deps (Lua, Detours, spdlog) inherit it.
set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "" FORCE)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# Sources are UTF-8 without BOM (box-drawing comments). Force UTF-8 so the
# build does not depend on the host system codepage (e.g. GBK on CN Windows).
add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/utf-8>)


if(NOT WIN32)
    message(STATUS "OpenSteamTool: no targets on non-Windows platforms; skipping.")
    return()
endif()

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/OpenSteamToolBuildInfo.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/OpenSteamToolBuildInfo.h"
    @ONLY
)

# ---------------------------------------------------------------------------
# Dependency recipes (FetchContent-backed, cached at <repo>/.deps).
# ---------------------------------------------------------------------------
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
set(OPENSTEAMTOOL_TOOLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tools")
include(Lua)
include(Spdlog)
include(Protobuf)
include(Tomlplusplus)
include(LogMacros)

# Build the host code generators (ipc_codegen) in their own binary subtree so
# their executables never land in the shipped output directory. EXCLUDE_FROM_ALL
# means only the tools actually depended on (ipc_codegen) get built here.
add_subdirectory("${OPENSTEAMTOOL_TOOLS_DIR}" "${CMAKE_BINARY_DIR}/tools" EXCLUDE_FROM_ALL)
include("${OPENSTEAMTOOL_TOOLS_DIR}/cmake/IPCCodegen.cmake")

set(IPC_IDL "${CMAKE_CURRENT_SOURCE_DIR}/Steam/IPCMessages.steamd")
# Per-config output dir, mirroring the protobuf recipe below: a Multi-Config
# build invokes the generator once per config, and a single shared output file
# would ping-pong between the Release/Debug graphs and force needless rebuilds.
opensteamtool_add_ipc_codegen(IPC_GEN
    IDL "${IPC_IDL}"
    CPP_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>"
)

# ---------------------------------------------------------------------------
# Protobuf code generation — full runtime in every config (was lite in Release):
#
#   all configs → full Message (protoc --cpp_out) → links libprotobuf
#
# Release previously generated lite MessageLite, which forced LOG_* to no-ops
# (lite lacks DebugString/TextFormat used by the log calls). With logging now
# compiled into Release as well, the full runtime is required there too.
#
# Output lands in the per-config generated/ dir (same root as the IPC header),
# so each config owns its own files. A shared output path would ping-pong
# between the Release/Debug graphs (the command embeds the config-specific
# protoc path) and force a regen + recompile on every config switch.
# ---------------------------------------------------------------------------
set(PROTO_SRC "${CMAKE_CURRENT_SOURCE_DIR}/proto/steam_messages.proto")
set(PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>")

add_custom_command(
    OUTPUT "${PROTO_GEN_DIR}/steam_messages.pb.cc"
           "${PROTO_GEN_DIR}/steam_messages.pb.h"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PROTO_GEN_DIR}"
    COMMAND $<TARGET_FILE:protoc>
        "--cpp_out=${PROTO_GEN_DIR}"
        "-I${CMAKE_CURRENT_SOURCE_DIR}/proto"
        "${PROTO_SRC}"
    DEPENDS "${PROTO_SRC}" protoc
    COMMENT "Generating protobuf C++ sources"
    VERBATIM
)

# ---------------------------------------------------------------------------
# OSTPlatform — internal static library that owns the OS-specific backends.
# Its build is defined in its own module CMakeLists so this top-level file stays
# focused on host-level products (the DLLs) and code generation.
# ---------------------------------------------------------------------------
add_subdirectory(OSTPlatform)

# ---------------------------------------------------------------------------
# Windows host artifacts: the injected hook DLL and the two loader-hijack DLLs.
# All Windows-only by construction (PE DLL hijacking + Win32 hooking).
# ---------------------------------------------------------------------------

# OpenSteamTool — the hook DLL injected into Steam (always 64-bit).
add_library(OpenSteamTool SHARED
    dllmain.cpp

    # Shared utilities
    Utils/Tickets/AppTicket.cpp
    Utils/Tickets/LegacyCDKey.cpp
    Utils/Config/Config.cpp
    Utils/Config/ConfigFileWatcher.cpp
    Utils/Config/LuaConfig.cpp
    Utils/Config/LuaFileWatcher.cpp
    Utils/CloudRedirect/CloudRedirectHost.cpp
    Utils/HookSupport/VehCommon.cpp
    Utils/Logging/Log.cpp
    Utils/SteamMetadata/IPCLoader.cpp
    Utils/SteamMetadata/ManifestClient.cpp
    Utils/SteamMetadata/PatternLoader.cpp
    Utils/SteamMetadata/RemoteToml.cpp
    Utils/SteamMetadata/StatsClient.cpp
    Utils/SteamMetadata/StatsSchemaCache.cpp
    Utils/SteamMetadata/SteamDiagnostics.cpp

    # Pipe subsystem: generic handshake registry + ProcessInspector core, plus
    # self-contained features that own their primitives.
    Pipe/PipeManager.cpp
    Pipe/ProcessInspector.cpp
    Pipe/Features/DenuvoAuth/DenuvoAuth.cpp
    Pipe/Features/DenuvoAuth/ProtectionScan.cpp
    Pipe/Features/Injection/Injection.cpp

    # Generated IPC message structs (depends on IPCMessages.steamd via add_custom_command)
    "${IPC_GEN}"

    # Per-category hook modules
    Hook/HookManager.cpp
    Hook/Hooks_CallBack.cpp
    Hook/Hooks_Decryption.cpp
    Hook/Hooks_IPC.cpp
    Hook/Hooks_IPC_ISteamUser.cpp
    Hook/Hooks_IPC_ISteamUtils.cpp
    Hook/Hooks_KeyValues.cpp
    Hook/Hooks_Manifest.cpp
    Hook/Hooks_Misc.cpp
    Hook/Hooks_NetPacket.cpp
    Hook/PendingAPICalls.cpp
    Hook/Hooks_SteamUI.cpp
    Hook/Hooks_Package.cpp

    # protobuf generated sources (full in Debug, lite in Release)
    "${PROTO_GEN_DIR}/steam_messages.pb.cc"
)

# Header search path — per-config include directory
target_include_directories(OpenSteamTool PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>
)

target_link_libraries(OpenSteamTool PRIVATE
    OSTPlatform
    lua_static
    libprotobuf
    tomlplusplus::tomlplusplus
    spdlog::spdlog
)

# Logging was Debug-only; now enabled in all configs so Release builds can be
# diagnosed in the field. Log volume/level is still controlled at runtime by
# opensteamtool.toml (log_level), defaulting to debug.
# 版本号同时以宏的形式带进编译，诊断日志据此打印版本。
target_compile_definitions(OpenSteamTool PRIVATE
    OPENSTEAMTOOL_LOGGING_ENABLED
    OPENSTEAMTOOL_VERSION="${OPENSTEAMTOOL_VERSION}"
)

# ---------------------------------------------------------------------------
# dwmapi.dll hijack — anti-cheat friendly loader DLL.
# Steam 的 bin\vgui2_s.dll 静态导入 dwmapi，本代理被它连带加载进 steam.exe，
# 于是反作弊不拦系统 DLL 名时也能把 OpenSteamTool 带进进程。这里不能用
# linker forwarder（DWMAPI.* 会命中同名自环，vgui2_s 加载失败 VGUI_Setup failed），
# 改为运行期 GetProcAddress 转发到系统 dwmapi——见 dwmapi/dwmapi.cpp。
# ---------------------------------------------------------------------------
add_library(dwmapi SHARED
    dwmapi/dwmapi.cpp
    dwmapi/dwmapi.def
)

# ---------------------------------------------------------------------------
# xinput1_4.dll hijack — 备用注入口，构建已禁用，源码保留备查。
# 它只做两件事：转发 XInput 导出、把 OpenSteamTool 带进 steam.exe。
# dwmapi 入口已经能在 steamclient64 首载之前进入进程并启用副本隔离，
# 这个入口不再需要。产物不再输出，需要时取消下面几行的注释即可。
# ---------------------------------------------------------------------------
# add_library(xinput1_4 SHARED
#     xinput1_4/xinput1_4.cpp
#     xinput1_4/xinput1_4.def
# )

# ---------------------------------------------------------------------------
# version.dll hijack — 早注隔离入口，构建已禁用，源码保留备查。
# 现在 dwmapi 由 steamui.dll / bin\vgui2_s.dll 静态导入，已经能抢在 steamclient64
# 首载之前进入进程并启用副本隔离；而且反作弊会拦 Steam 目录下这个未签名的
# version.dll。产物不再输出，需要时取消下面几行的注释即可。
# ---------------------------------------------------------------------------
# add_library(version SHARED
#     version/version.cpp
# )
# set_target_properties(version PROPERTIES SUFFIX ".dll.disabled")
