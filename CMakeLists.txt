# ==============================================================================
# OpenTune - AI Pitch Correction Application
# JUCE-based Standalone Application
# Company: DAYA
# ==============================================================================
cmake_minimum_required(VERSION 3.22)

# ==============================================================================
# macOS architecture and deployment target must be set before project() so CMake
# writes the same minimum version into the Mach-O load commands and Info.plist.
# Release builds use one universal2 binary (x86_64 + arm64) and the existing
# universal2 ORT 1.20.0 runtime (CoreML EP), both targeting macOS 12.0. ORT
# 1.20.0 contains the CoreML MLModelConfiguration initialization fix required
# by macOS 15+.
#
# iPadOS builds (-G Xcode -DCMAKE_SYSTEM_NAME=iOS) produce only the Standalone
# app, arm64, against the static ONNX Runtime iOS xcframework. VST3/AU/ARA are
# not part of the iPadOS product.
# ==============================================================================
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(OPENTUNE_IOS TRUE)
    set(OPENTUNE_MACOS FALSE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "16.0" CACHE STRING "Minimum iPadOS deployment target")
    if(CMAKE_OSX_ARCHITECTURES STREQUAL "")
        set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "iPadOS architectures" FORCE)
    endif()
    option(OPENTUNE_IOS_SIMULATOR "Link the ONNX Runtime iOS simulator slice and omit the vocoder model" OFF)
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    set(OPENTUNE_IOS FALSE)
    set(OPENTUNE_MACOS TRUE)
    if(CMAKE_OSX_ARCHITECTURES STREQUAL "")
        set(CMAKE_OSX_ARCHITECTURES "x86_64;arm64" CACHE STRING "macOS architectures" FORCE)
    endif()

    if("${CMAKE_OSX_ARCHITECTURES}" STREQUAL "x86_64;arm64"
            OR "${CMAKE_OSX_ARCHITECTURES}" STREQUAL "x86_64"
            OR "${CMAKE_OSX_ARCHITECTURES}" STREQUAL "arm64")
        set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target" FORCE)
    else()
        message(FATAL_ERROR
            "Unsupported macOS architectures '${CMAKE_OSX_ARCHITECTURES}'. Use x86_64;arm64, x86_64, or arm64.")
    endif()
endif()

# ==============================================================================
# Project Definition
# ==============================================================================
project(OpenTune VERSION 1.8.4 LANGUAGES CXX C)

# 产品版本串：上面的数值核心供给版本码与资源（必须纯数字），产品串携带
# 预发布限定符，用于 Control API 自报、启动日志、工程持久化与安装包标识。
set(OPENTUNE_PRODUCT_VERSION "1.8.4")

# 为 clangd/LSP 导出编译数据库（compile_commands.json）
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(OPENTUNE_THIRDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty")

# ==============================================================================
# C++ Standard
# ==============================================================================
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The pinned JUCE patches use control-side quiescence for OpenTune's audio chain.
add_compile_definitions(JUCE_OPENTUNE_REALTIME_AUDIO=1)

# ==============================================================================
# MSVC Runtime (Static Linking - No external dependencies)
# ==============================================================================
if(MSVC)
    # /MTd for Debug, /MT for non-Debug.
    # NOTE: "$<CONFIG:Release>" expands to 0/1 and would produce invalid values like "MultiThreaded0".
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# ==============================================================================
# 并行构建：链接限流 + 增量链接
# ==============================================================================
# 一条链接内部已有代码生成线程（/CGTHREADS 默认 4），多条链接同时跑只是互相抢核。
# 用 Ninja 链接池把并发链接压到 2 条，其余并行槽全部留给编译。
if(CMAKE_GENERATOR MATCHES "Ninja")
    set(OPENTUNE_LINK_JOBS 2 CACHE STRING "并行链接任务上限（Ninja 链接池大小）")
    set_property(GLOBAL PROPERTY JOB_POOLS "opentune_link=${OPENTUNE_LINK_JOBS}")
    set(CMAKE_JOB_POOL_LINK opentune_link)
endif()

if(MSVC)
    # Release 链接改为增量：改一两个 TU 只补链，不再整程序重链。
    # 增量数据库（.ilk）默认落在输出旁边，会把上百 MB 的中间文件塞进 .vst3 安装包，
    # 统一挪到构建目录的 ilk/ 下。
    foreach(_opentune_linker_flavor EXE SHARED MODULE)
        string(REPLACE "/INCREMENTAL:NO" "/INCREMENTAL"
            CMAKE_${_opentune_linker_flavor}_LINKER_FLAGS_RELEASE
            "${CMAKE_${_opentune_linker_flavor}_LINKER_FLAGS_RELEASE}")
    endforeach()
    add_link_options("$<$<CONFIG:Release>:/ILK:${CMAKE_CURRENT_BINARY_DIR}/ilk/$<TARGET_PROPERTY:NAME>.ilk>")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ilk")
endif()

# ==============================================================================
# ARA SDK Configuration (for VST3 ARA Extension support)
# ==============================================================================
set(OPENTUNE_ARA_SDK_VERSION "2.3.0" CACHE STRING "ARA SDK version")
set(OPENTUNE_DEFAULT_ARA_SDK_PATH "${OPENTUNE_THIRDPARTY_DIR}/ARA_SDK-releases-${OPENTUNE_ARA_SDK_VERSION}")
if(NOT DEFINED ARA_SDK_PATH OR "${ARA_SDK_PATH}" STREQUAL "")
    set(ARA_SDK_PATH "${OPENTUNE_DEFAULT_ARA_SDK_PATH}" CACHE PATH "Path to ARA SDK" FORCE)
elseif(NOT EXISTS "${ARA_SDK_PATH}" AND EXISTS "${OPENTUNE_DEFAULT_ARA_SDK_PATH}")
    message(STATUS "ARA_SDK_PATH reset to bundled dependency path: ${OPENTUNE_DEFAULT_ARA_SDK_PATH}")
    set(ARA_SDK_PATH "${OPENTUNE_DEFAULT_ARA_SDK_PATH}" CACHE PATH "Path to ARA SDK" FORCE)
endif()

# ==============================================================================
# JUCE Configuration
# ==============================================================================
set(OPENTUNE_JUCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/JUCE-master")
set(JUCE_SOURCE_DIR "${OPENTUNE_JUCE_DIR}" CACHE INTERNAL "Vendored JUCE source root")
set(JUCE_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/JUCE" CACHE INTERNAL "Vendored JUCE binary root")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/OpenTuneJuceVST3ClientOverlay.cmake")
include("${OPENTUNE_JUCE_DIR}/extras/Build/CMake/JUCEModuleSupport.cmake")
include("${OPENTUNE_JUCE_DIR}/extras/Build/CMake/JUCEUtils.cmake")
add_subdirectory("${OPENTUNE_JUCE_DIR}/extras/Build" "${JUCE_BINARY_DIR}/extras/Build")
add_subdirectory("${OPENTUNE_JUCE_DIR}/modules" "${JUCE_BINARY_DIR}/modules")

# ARA2 VST3 is the shipping plugin; hosts without ARA binding still use its
# Capture fallback. Apple builds also expose a temporary ARA2 AU diagnostic.
if(NOT OPENTUNE_IOS)
    opentune_use_juce_vst3_client_ara_legacy_bind_overlay("${OPENTUNE_JUCE_DIR}")

    if(NOT EXISTS "${ARA_SDK_PATH}")
        message(FATAL_ERROR
            "ARA SDK ${OPENTUNE_ARA_SDK_VERSION} is required at ${ARA_SDK_PATH}. "
            "Clone it with: git clone --recursive --branch releases/${OPENTUNE_ARA_SDK_VERSION} https://github.com/Celemony/ARA_SDK")
    endif()
    juce_set_ara_sdk_path("${ARA_SDK_PATH}")
    # The SDK lookup drops entries whose current ID is missing. Expose the host
    # filter itself for complete diagnostics and explicit parent-map validation.
    set(ara_plug_dir "${ARA_SDK_PATH}/ARA_Library/PlugIn")
    set(ara_sdk_overlay "${CMAKE_CURRENT_BINARY_DIR}/Generated/OpenTune/ARA")
    set(ara_plugin_source "${ara_sdk_overlay}/ARA_Library/PlugIn/ARAPlug.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ara_plug_dir}/ARAPlug.h")
    file(READ "${ara_plug_dir}/ARAPlug.h" ara_plug_header)
    string(REPLACE "    bool shouldRestoreDocumentData () const noexcept;"
        "    bool shouldRestoreDocumentData () const noexcept;\n    const ARARestoreObjectsFilter* getHostFilter () const noexcept { return _filter; }"
        ara_plug_header "${ara_plug_header}")
    file(CONFIGURE OUTPUT "${ara_sdk_overlay}/ARA_Library/PlugIn/ARAPlug.h"
        CONTENT "${ara_plug_header}" @ONLY)
    file(CONFIGURE OUTPUT "${ara_plugin_source}"
        CONTENT "#include \"ARAPlug.h\"\n#include \"${ara_plug_dir}/ARAPlug.cpp\"\n" @ONLY)
    target_include_directories(juce_ara_sdk BEFORE INTERFACE "${ara_sdk_overlay}")
    message(STATUS "ARA SDK found at: ${ARA_SDK_PATH} (ARA2 plugin support enabled)")
endif()

# ==============================================================================
# ONNX Runtime Configuration
# ==============================================================================
if(WIN32)
    # ---- Windows: vendored DirectML + D3D12 Agility SDK ----

    set(OPENTUNE_DIRECTML_VERSION "1.15.4" CACHE STRING "Microsoft.AI.DirectML NuGet version")
    set(OPENTUNE_D3D12_AGILITY_VERSION "1.619.5" CACHE STRING "Microsoft.Direct3D.D3D12 NuGet version")

    if(OPENTUNE_DIRECTML_VERSION VERSION_LESS "1.13.0")
        message(FATAL_ERROR "DirectML version must be >= 1.13.0")
    endif()
    if(OPENTUNE_D3D12_AGILITY_VERSION VERSION_LESS "1.614.0")
        message(FATAL_ERROR "DirectX Agility SDK version must be >= 1.614.0")
    endif()

    set(OPENTUNE_WINDOWS_KITS_INCLUDE_ROOT "C:/Program Files (x86)/Windows Kits/10/Include"
        CACHE PATH "Windows Kits 10 include root")
    set(OPENTUNE_WINDOWS_KITS_LIB_ROOT "C:/Program Files (x86)/Windows Kits/10/Lib"
        CACHE PATH "Windows Kits 10 library root")

    function(opentune_find_windows_um_include_file file_name out_var)
        if(NOT EXISTS "${OPENTUNE_WINDOWS_KITS_INCLUDE_ROOT}")
            message(FATAL_ERROR "Windows Kits include root missing: ${OPENTUNE_WINDOWS_KITS_INCLUDE_ROOT}")
        endif()

        file(GLOB windows_kits_version_dirs LIST_DIRECTORIES true "${OPENTUNE_WINDOWS_KITS_INCLUDE_ROOT}/*")
        list(SORT windows_kits_version_dirs COMPARE NATURAL ORDER DESCENDING)

        foreach(version_dir IN LISTS windows_kits_version_dirs)
            set(candidate_path "${version_dir}/um/${file_name}")
            if(EXISTS "${candidate_path}")
                set(${out_var} "${candidate_path}" PARENT_SCOPE)
                return()
            endif()
        endforeach()

        message(FATAL_ERROR
            "Windows SDK header not found: ${file_name} under ${OPENTUNE_WINDOWS_KITS_INCLUDE_ROOT}")
    endfunction()

    function(opentune_find_windows_um_x64_lib library_name out_var)
        if(NOT EXISTS "${OPENTUNE_WINDOWS_KITS_LIB_ROOT}")
            message(FATAL_ERROR "Windows Kits lib root missing: ${OPENTUNE_WINDOWS_KITS_LIB_ROOT}")
        endif()

        file(GLOB windows_kits_version_dirs LIST_DIRECTORIES true "${OPENTUNE_WINDOWS_KITS_LIB_ROOT}/*")
        list(SORT windows_kits_version_dirs COMPARE NATURAL ORDER DESCENDING)

        foreach(version_dir IN LISTS windows_kits_version_dirs)
            set(candidate_path "${version_dir}/um/x64/${library_name}.lib")
            if(EXISTS "${candidate_path}")
                set(${out_var} "${candidate_path}" PARENT_SCOPE)
                return()
            endif()
        endforeach()

        message(FATAL_ERROR
            "Windows SDK import library not found: ${library_name}.lib under ${OPENTUNE_WINDOWS_KITS_LIB_ROOT}")
    endfunction()

    set(OPENTUNE_DEFAULT_DIRECTML_ROOT
        "${OPENTUNE_THIRDPARTY_DIR}/microsoft.ai.directml.${OPENTUNE_DIRECTML_VERSION}")
    if(NOT DEFINED OPENTUNE_DIRECTML_ROOT OR "${OPENTUNE_DIRECTML_ROOT}" STREQUAL "")
        set(OPENTUNE_DIRECTML_ROOT "${OPENTUNE_DEFAULT_DIRECTML_ROOT}" CACHE PATH "Vendored Microsoft.AI.DirectML package root" FORCE)
    elseif(NOT EXISTS "${OPENTUNE_DIRECTML_ROOT}" AND EXISTS "${OPENTUNE_DEFAULT_DIRECTML_ROOT}")
        message(STATUS "OPENTUNE_DIRECTML_ROOT reset to bundled dependency path: ${OPENTUNE_DEFAULT_DIRECTML_ROOT}")
        set(OPENTUNE_DIRECTML_ROOT "${OPENTUNE_DEFAULT_DIRECTML_ROOT}" CACHE PATH "Vendored Microsoft.AI.DirectML package root" FORCE)
    endif()

    set(OPENTUNE_DEFAULT_D3D12_AGILITY_ROOT
        "${OPENTUNE_THIRDPARTY_DIR}/microsoft.direct3d.d3d12.${OPENTUNE_D3D12_AGILITY_VERSION}")
    if(NOT DEFINED OPENTUNE_D3D12_AGILITY_ROOT OR "${OPENTUNE_D3D12_AGILITY_ROOT}" STREQUAL "")
        set(OPENTUNE_D3D12_AGILITY_ROOT "${OPENTUNE_DEFAULT_D3D12_AGILITY_ROOT}" CACHE PATH "Vendored Microsoft.Direct3D.D3D12 package root" FORCE)
    elseif(NOT EXISTS "${OPENTUNE_D3D12_AGILITY_ROOT}" AND EXISTS "${OPENTUNE_DEFAULT_D3D12_AGILITY_ROOT}")
        message(STATUS "OPENTUNE_D3D12_AGILITY_ROOT reset to bundled dependency path: ${OPENTUNE_DEFAULT_D3D12_AGILITY_ROOT}")
        set(OPENTUNE_D3D12_AGILITY_ROOT "${OPENTUNE_DEFAULT_D3D12_AGILITY_ROOT}" CACHE PATH "Vendored Microsoft.Direct3D.D3D12 package root" FORCE)
    endif()

    set(OPENTUNE_DIRECTML_PACKAGE_INCLUDE_DIR "${OPENTUNE_DIRECTML_ROOT}/include")
    set(OPENTUNE_DIRECTML_PACKAGE_DLL "${OPENTUNE_DIRECTML_ROOT}/bin/x64-win/DirectML.dll")
    set(OPENTUNE_DIRECTML_PACKAGE_LIB "${OPENTUNE_DIRECTML_ROOT}/bin/x64-win/DirectML.lib")

    if(NOT EXISTS "${OPENTUNE_DIRECTML_PACKAGE_INCLUDE_DIR}/DirectML.h"
            OR NOT EXISTS "${OPENTUNE_DIRECTML_PACKAGE_DLL}"
            OR NOT EXISTS "${OPENTUNE_DIRECTML_PACKAGE_LIB}")
        message(FATAL_ERROR
            "Vendored DirectML package is required under ${OPENTUNE_DEFAULT_DIRECTML_ROOT}. "
            "Install it via ThirdParty/ or provide DIRECTML_ROOT.")
    endif()

    set(DIRECTML_INCLUDE_DIR "${OPENTUNE_DIRECTML_PACKAGE_INCLUDE_DIR}")
    set(OPENTUNE_DEFAULT_DIRECTML_DLL "${OPENTUNE_DIRECTML_PACKAGE_DLL}")

    if(NOT DEFINED OPENTUNE_DIRECTML_DLL OR "${OPENTUNE_DIRECTML_DLL}" STREQUAL "")
        set(OPENTUNE_DIRECTML_DLL "${OPENTUNE_DEFAULT_DIRECTML_DLL}" CACHE FILEPATH "DirectML runtime DLL source" FORCE)
    elseif(NOT EXISTS "${OPENTUNE_DIRECTML_DLL}" AND EXISTS "${OPENTUNE_DEFAULT_DIRECTML_DLL}")
        message(STATUS "OPENTUNE_DIRECTML_DLL reset to available runtime path: ${OPENTUNE_DEFAULT_DIRECTML_DLL}")
        set(OPENTUNE_DIRECTML_DLL "${OPENTUNE_DEFAULT_DIRECTML_DLL}" CACHE FILEPATH "DirectML runtime DLL source" FORCE)
    endif()
    set(DIRECTML_DLL "${OPENTUNE_DIRECTML_DLL}")

    set(D3D12_AGILITY_NATIVE_DIR "${OPENTUNE_D3D12_AGILITY_ROOT}/build/native")
    set(D3D12_AGILITY_INCLUDE_DIR "${D3D12_AGILITY_NATIVE_DIR}/include")
    set(D3D12_AGILITY_D3DX12_INCLUDE_DIR "${D3D12_AGILITY_INCLUDE_DIR}/d3dx12")
    set(D3D12_AGILITY_BIN_DIR "${D3D12_AGILITY_NATIVE_DIR}/bin/x64")
    set(D3D12_CORE_DLL "${D3D12_AGILITY_BIN_DIR}/D3D12Core.dll")
    set(D3D12_SDK_LAYERS_DLL "${D3D12_AGILITY_BIN_DIR}/D3D12SDKLayers.dll")

    string(REPLACE "." ";" OPENTUNE_D3D12_AGILITY_VERSION_PARTS "${OPENTUNE_D3D12_AGILITY_VERSION}")
    list(LENGTH OPENTUNE_D3D12_AGILITY_VERSION_PARTS OPENTUNE_D3D12_AGILITY_PARTS_LEN)
    if(OPENTUNE_D3D12_AGILITY_PARTS_LEN LESS 2)
        message(FATAL_ERROR "Invalid OPENTUNE_D3D12_AGILITY_VERSION: ${OPENTUNE_D3D12_AGILITY_VERSION}")
    endif()
    list(GET OPENTUNE_D3D12_AGILITY_VERSION_PARTS 1 OPENTUNE_D3D12_SDK_VERSION)

    if(NOT EXISTS "${DIRECTML_INCLUDE_DIR}/DirectML.h")
        message(FATAL_ERROR "DirectML header missing: ${DIRECTML_INCLUDE_DIR}/DirectML.h")
    endif()
    if(NOT EXISTS "${DIRECTML_DLL}")
        message(FATAL_ERROR "DirectML runtime DLL missing: ${DIRECTML_DLL}")
    endif()
    if(NOT EXISTS "${D3D12_AGILITY_INCLUDE_DIR}/d3d12.h")
        message(FATAL_ERROR "D3D12 header missing from Agility SDK: ${D3D12_AGILITY_INCLUDE_DIR}/d3d12.h")
    endif()
    if(NOT EXISTS "${D3D12_AGILITY_D3DX12_INCLUDE_DIR}")
        message(FATAL_ERROR "d3dx12 headers missing from Agility SDK: ${D3D12_AGILITY_D3DX12_INCLUDE_DIR}")
    endif()
    if(NOT EXISTS "${D3D12_CORE_DLL}")
        message(FATAL_ERROR "D3D12Core.dll missing from Agility SDK: ${D3D12_CORE_DLL}")
    endif()
    if(NOT EXISTS "${D3D12_SDK_LAYERS_DLL}")
        message(FATAL_ERROR "D3D12SDKLayers.dll missing from Agility SDK: ${D3D12_SDK_LAYERS_DLL}")
    endif()

    opentune_find_windows_um_x64_lib("d3d12" OPENTUNE_D3D12_SYSTEM_LIB)
    opentune_find_windows_um_x64_lib("dxgi" OPENTUNE_DXGI_SYSTEM_LIB)

    # CPU ONNX Runtime v1.24.4: headers + libs
    set(OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT "${OPENTUNE_THIRDPARTY_DIR}/onnxruntime-win-x64-1.24.4")
    if(NOT DEFINED ONNXRUNTIME_ROOT OR "${ONNXRUNTIME_ROOT}" STREQUAL "")
        set(ONNXRUNTIME_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}" CACHE PATH "ONNX Runtime CPU root directory" FORCE)
    elseif(NOT EXISTS "${ONNXRUNTIME_ROOT}" AND EXISTS "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}")
        message(STATUS "ONNXRUNTIME_ROOT reset to bundled dependency path: ${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}")
        set(ONNXRUNTIME_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}" CACHE PATH "ONNX Runtime CPU root directory" FORCE)
    endif()

elseif(OPENTUNE_IOS)
    # ---- iOS: upstream ONNX Runtime 1.20.0 static xcframework (CoreML EP) ----
    # scripts/github_actions/fetch-ios-onnxruntime.sh unpacks the iOS xcframework
    # from the official 1.20.0 NuGet package as include/ + onnxruntime.xcframework/.
    set(OPENTUNE_ONNXRUNTIME_VERSION "1.20.0")
    set(OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT
        "${OPENTUNE_THIRDPARTY_DIR}/onnxruntime-ios-${OPENTUNE_ONNXRUNTIME_VERSION}")
    if(NOT DEFINED ONNXRUNTIME_ROOT OR "${ONNXRUNTIME_ROOT}" STREQUAL "")
        set(ONNXRUNTIME_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}"
            CACHE PATH "ONNX Runtime root directory" FORCE)
    endif()

    if(OPENTUNE_IOS_SIMULATOR)
        set(OPENTUNE_ORT_IOS_SLICE "ios-arm64_x86_64-simulator")
    else()
        set(OPENTUNE_ORT_IOS_SLICE "ios-arm64")
    endif()
    set(ONNXRUNTIME_IOS_STATIC_LIB
        "${ONNXRUNTIME_ROOT}/onnxruntime.xcframework/${OPENTUNE_ORT_IOS_SLICE}/onnxruntime.framework/onnxruntime")
    if(NOT EXISTS "${ONNXRUNTIME_IOS_STATIC_LIB}")
        message(FATAL_ERROR
            "ONNX Runtime iOS static library not found at ${ONNXRUNTIME_IOS_STATIC_LIB}. "
            "Run scripts/github_actions/fetch-ios-onnxruntime.sh first.")
    endif()

elseif(APPLE)
    # ---- macOS: ONNX Runtime 1.20.0 universal2 ----
    # The runtime is assembled by scripts/build-onnxruntime-macos.sh from the
    # 1.8.2 macOS package (built from upstream v1.20.0 with CoreML and a 12.0
    # deployment target) plus the official 1.20.0 NuGet headers. The upstream
    # prebuilt macOS package targets 13.3+, so it cannot be used here.
    set(OPENTUNE_ONNXRUNTIME_VERSION "1.20.0")

    set(OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT
        "${OPENTUNE_THIRDPARTY_DIR}/onnxruntime-osx-universal2-${OPENTUNE_ONNXRUNTIME_VERSION}")
    if(NOT DEFINED ONNXRUNTIME_ROOT OR "${ONNXRUNTIME_ROOT}" STREQUAL "")
        set(ONNXRUNTIME_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}"
            CACHE PATH "ONNX Runtime root directory" FORCE)
    elseif(NOT EXISTS "${ONNXRUNTIME_ROOT}/lib/libonnxruntime.${OPENTUNE_ONNXRUNTIME_VERSION}.dylib"
           AND EXISTS "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}/lib/libonnxruntime.${OPENTUNE_ONNXRUNTIME_VERSION}.dylib")
        # Existing build trees may cache an older ORT root (e.g. 1.23.0/1.24.4).
        # That directory still exists, so the generic fallback above would not
        # trigger; reset it whenever the pinned dylib is absent from the cache.
        message(STATUS "ONNXRUNTIME_ROOT reset to pinned ORT ${OPENTUNE_ONNXRUNTIME_VERSION}: ${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}")
        set(ONNXRUNTIME_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_ROOT}"
            CACHE PATH "ONNX Runtime root directory" FORCE)
    endif()

else()
    message(FATAL_ERROR "Unsupported platform. Only Windows, macOS and iOS are supported.")
endif()
set(ONNXRUNTIME_INCLUDE_DIR "${ONNXRUNTIME_ROOT}/include")
set(ONNXRUNTIME_LIB_DIR "${ONNXRUNTIME_ROOT}/lib")

# Verify core header exists
if(NOT EXISTS "${ONNXRUNTIME_INCLUDE_DIR}/onnxruntime_cxx_api.h")
    message(FATAL_ERROR "ONNX Runtime C++ API header not found at ${ONNXRUNTIME_INCLUDE_DIR}")
endif()

if(OPENTUNE_MACOS)
    set(ONNXRUNTIME_DYLIB
        "${ONNXRUNTIME_LIB_DIR}/libonnxruntime.${OPENTUNE_ONNXRUNTIME_VERSION}.dylib")
    if(NOT EXISTS "${ONNXRUNTIME_DYLIB}")
        message(FATAL_ERROR
            "ONNX Runtime dylib not found at ${ONNXRUNTIME_DYLIB}. "
            "Run scripts/build-onnxruntime-macos.sh to assemble "
            "onnxruntime-osx-universal2-${OPENTUNE_ONNXRUNTIME_VERSION} under ThirdParty/.")
    endif()
endif()

if(WIN32)
    # DirectML ONNX Runtime v1.24.4: runtime DLLs + DML provider headers
    set(OPENTUNE_DEFAULT_ONNXRUNTIME_DML_ROOT "${OPENTUNE_THIRDPARTY_DIR}/onnxruntime-dml-1.24.4")
    if(NOT DEFINED ONNXRUNTIME_DML_ROOT OR "${ONNXRUNTIME_DML_ROOT}" STREQUAL "")
        set(ONNXRUNTIME_DML_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_DML_ROOT}" CACHE PATH "ONNX Runtime DirectML package root" FORCE)
    elseif(NOT EXISTS "${ONNXRUNTIME_DML_ROOT}" AND EXISTS "${OPENTUNE_DEFAULT_ONNXRUNTIME_DML_ROOT}")
        message(STATUS "ONNXRUNTIME_DML_ROOT reset to bundled dependency path: ${OPENTUNE_DEFAULT_ONNXRUNTIME_DML_ROOT}")
        set(ONNXRUNTIME_DML_ROOT "${OPENTUNE_DEFAULT_ONNXRUNTIME_DML_ROOT}" CACHE PATH "ONNX Runtime DirectML package root" FORCE)
    endif()
    set(ONNXRUNTIME_DML_INCLUDE_DIR "${ONNXRUNTIME_DML_ROOT}/build/native/include")
    set(ONNXRUNTIME_DML_RUNTIME_DIR "${ONNXRUNTIME_DML_ROOT}/runtimes/win-x64/native")

    # Use DML provider header from DirectML package, but avoid pulling its duplicate ONNX headers.
    # Copy dml_provider_factory.h into a generated include dir so it resolves onnxruntime_c_api.h
    # from ONNXRUNTIME_INCLUDE_DIR.
    set(ONNXRUNTIME_DML_PROVIDER_HEADER "${ONNXRUNTIME_DML_INCLUDE_DIR}/dml_provider_factory.h")
    set(ONNXRUNTIME_DML_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/onnxruntime_dml_include")
    if(NOT EXISTS "${ONNXRUNTIME_DML_PROVIDER_HEADER}")
        message(FATAL_ERROR "DirectML provider header missing: ${ONNXRUNTIME_DML_PROVIDER_HEADER}")
    endif()
    file(MAKE_DIRECTORY "${ONNXRUNTIME_DML_GENERATED_INCLUDE_DIR}")
    configure_file(
        "${ONNXRUNTIME_DML_PROVIDER_HEADER}"
        "${ONNXRUNTIME_DML_GENERATED_INCLUDE_DIR}/dml_provider_factory.h"
        COPYONLY
    )

    # Core DLL: always use the DML build (builtin DML, larger, covers CPU+DML)
    set(ONNXRUNTIME_DLL "${ONNXRUNTIME_DML_RUNTIME_DIR}/onnxruntime.dll")

    # 运行时 DLL 唯一名（Windows）：OpenTune 专用 ONNX Runtime 运行库，带版本后缀，
    # 绝不使用裸名 onnxruntime.dll，避免与宿主 DAW 自带同名 DLL 撞名。
    # 源仍是第三方包内 onnxruntime.dll（builtin DML），仅输出改名。
    set(OPENTUNE_ORT_DLL_NAME "OpenTuneOnnxRuntime_1_24_4.dll")

    # 用 MSVC lib.exe 从项目内 .def（导出表取自上述 DML DLL 精确导出）生成与新 DLL 名
    # 匹配的导入库，供 OpenTune / Standalone / VST3 / Windows 测试目标链接。
    set(OPENTUNE_ORT_DEF_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/OpenTuneOnnxRuntime_1_24_4.def")
    set(OPENTUNE_ORT_IMPORT_LIB "${CMAKE_CURRENT_BINARY_DIR}/OpenTuneOnnxRuntime_1_24_4.lib")
    add_custom_command(
        OUTPUT "${OPENTUNE_ORT_IMPORT_LIB}"
        COMMAND "${CMAKE_AR}" /NOLOGO
            "/DEF:${OPENTUNE_ORT_DEF_FILE}"
            "/OUT:${OPENTUNE_ORT_IMPORT_LIB}"
            /MACHINE:X64
        DEPENDS "${OPENTUNE_ORT_DEF_FILE}"
        COMMENT "Generating import library for renamed ONNX Runtime DLL (${OPENTUNE_ORT_DLL_NAME})..."
        VERBATIM
    )
    add_custom_target(OpenTuneOnnxRuntimeImportLib DEPENDS "${OPENTUNE_ORT_IMPORT_LIB}")

    if(NOT EXISTS "${ONNXRUNTIME_DLL}")
        message(FATAL_ERROR "ONNX Runtime DirectML DLL missing: ${ONNXRUNTIME_DLL}")
    endif()

    message(STATUS "ONNX Runtime version: 1.24.4")
    message(STATUS "ONNX Runtime CPU root: ${ONNXRUNTIME_ROOT}")
    message(STATUS "ONNX Runtime DML root: ${ONNXRUNTIME_DML_ROOT}")
    message(STATUS "ONNX Runtime DLL source: ${ONNXRUNTIME_DLL}")
    message(STATUS "ONNX Runtime DLL output name: ${OPENTUNE_ORT_DLL_NAME}")
    message(STATUS "ONNX Runtime DML mode: builtin (DML integrated in ONNX Runtime DLL)")
    message(STATUS "DirectML version: ${OPENTUNE_DIRECTML_VERSION}")
    message(STATUS "DirectML include dir: ${DIRECTML_INCLUDE_DIR}")
    message(STATUS "DirectML DLL: ${DIRECTML_DLL}")
    message(STATUS "DirectX Agility version: ${OPENTUNE_D3D12_AGILITY_VERSION}")
    message(STATUS "DirectX Agility root: ${OPENTUNE_D3D12_AGILITY_ROOT}")
    message(STATUS "DirectX Agility SDK version token: ${OPENTUNE_D3D12_SDK_VERSION}")

elseif(OPENTUNE_IOS)
    message(STATUS "ONNX Runtime version: ${OPENTUNE_ONNXRUNTIME_VERSION} (iPadOS ${OPENTUNE_ORT_IOS_SLICE})")
    message(STATUS "ONNX Runtime static library: ${ONNXRUNTIME_IOS_STATIC_LIB}")

elseif(APPLE)
    message(STATUS "ONNX Runtime version: ${OPENTUNE_ONNXRUNTIME_VERSION} (macOS ${CMAKE_OSX_ARCHITECTURES})")
    message(STATUS "ONNX Runtime root: ${ONNXRUNTIME_ROOT}")
    message(STATUS "ONNX Runtime dylib: ${ONNXRUNTIME_DYLIB}")
endif()

# ==============================================================================
# Application Definition - JUCE juce_add_plugin
# ==============================================================================
# Standalone and VST3 are independent single-format declarations with one
# product identity. Each gets its own SharedCode target and format macro set.
set(OPENTUNE_PLUGIN_COMMON_ARGS
    COMPANY_NAME "DAYA"
    COMPANY_WEBSITE "https://daya.audio"
    COMPANY_EMAIL "support@daya.audio"
    PLUGIN_MANUFACTURER_CODE DAYA
    PLUGIN_CODE De77
    PRODUCT_NAME "OpenTune"
    BUNDLE_ID "com.daya.opentune"
    VERSION "${PROJECT_VERSION}"
    PLUGIN_NAME "OpenTune"
    DESCRIPTION "AI-powered Auto-Tune Plugin"
    PLUGIN_CATEGORY "Fx|Pitch Shift"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS TRUE
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/Resources/AppIcon.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/Resources/AppIcon.png"
    COPY_PLUGIN_AFTER_BUILD FALSE
)

if(OPENTUNE_IOS)
    # One Standalone target and one app. iPhone and iPad pick a shell at runtime
    # (Source/Utils/IosFormFactor.h). The default family is iPad; set
    # OPENTUNE_IOS_DEVICE_FAMILY to "1,2" before an iPhone upload.
    # Files the user saves land in the app's Documents folder.
    set(OPENTUNE_IOS_DEVICE_FAMILY "2" CACHE STRING
        "UIDeviceFamily of the single iOS app: 2 = iPad, 1,2 = iPhone and iPad")
    # App Store builds (scripts/makeXcodeProject.sh) set their own registered
    # bundle ID and an increasing build number; the defaults match the desktop app.
    set(OPENTUNE_IOS_BUNDLE_ID "com.daya.opentune" CACHE STRING "iOS bundle identifier")
    set(OPENTUNE_IOS_BUILD_NUMBER "${PROJECT_VERSION}" CACHE STRING
        "iOS CFBundleVersion; must increase with every App Store upload")
    juce_add_plugin(OpenTuneStandalone
        ${OPENTUNE_PLUGIN_COMMON_ARGS}
        BUNDLE_ID "${OPENTUNE_IOS_BUNDLE_ID}"
        BUILD_VERSION "${OPENTUNE_IOS_BUILD_NUMBER}"
        FORMATS Standalone
        IS_ARA_EFFECT FALSE
        TARGETED_DEVICE_FAMILY "${OPENTUNE_IOS_DEVICE_FAMILY}"
        IPAD_SCREEN_ORIENTATIONS UIInterfaceOrientationLandscapeLeft UIInterfaceOrientationLandscapeRight
        IPHONE_SCREEN_ORIENTATIONS UIInterfaceOrientationPortrait UIInterfaceOrientationLandscapeLeft UIInterfaceOrientationLandscapeRight
        REQUIRES_FULL_SCREEN TRUE
        STATUS_BAR_HIDDEN TRUE
        FILE_SHARING_ENABLED TRUE
        # Shown by iOS before main(). Labels are localized .strings, not drawn
        # by the app, so they do not add to process startup.
        LAUNCH_STORYBOARD_FILE "${CMAKE_CURRENT_SOURCE_DIR}/Resources/ios/LaunchScreen.storyboard"
        # iPad edits imported files and plays them back. It does not record or
        # monitor live input, so the binary must not declare NSMicrophoneUsageDescription.
        PLIST_TO_MERGE
        "<plist version=\"1.0\">
        <dict>
            <key>LSSupportsOpeningDocumentsInPlace</key>
            <true/>
            <key>UIApplicationSupportsIndirectInputEvents</key>
            <true/>
            <key>UTExportedTypeDeclarations</key>
            <array>
                <dict>
                    <key>UTTypeIdentifier</key>
                    <string>com.daya.opentune.project</string>
                    <key>UTTypeDescription</key>
                    <string>OpenTune Project</string>
                    <key>UTTypeConformsTo</key>
                    <array>
                        <string>public.xml</string>
                        <string>public.data</string>
                    </array>
                    <key>UTTypeTagSpecification</key>
                    <dict>
                        <key>public.filename-extension</key>
                        <array>
                            <string>otproj</string>
                        </array>
                    </dict>
                </dict>
            </array>
            <key>NSHumanReadableCopyright</key>
            <string>Copyright © 2024-2026 DAYA. All rights reserved.</string>
            <key>ITSAppUsesNonExemptEncryption</key>
            <false/>
            <key>CFBundleDevelopmentRegion</key>
            <string>en</string>
            <key>CFBundleLocalizations</key>
            <array>
                <string>en</string>
                <string>zh-Hans</string>
                <string>zh-Hant</string>
                <string>ja</string>
                <string>ru</string>
                <string>es</string>
            </array>
        </dict>
        </plist>"
    )

    # LaunchLogo lives in its own catalog so it does not replace the app icon
    # catalog JUCE generates. The per-language LaunchScreen.strings share one
    # file name, so they are copied into <lang>.lproj by CopyIntoIosBundle
    # rather than listed as Xcode resources (which would flatten and collide).
    set(OPENTUNE_IOS_LAUNCH_LANGUAGES en zh-Hans zh-Hant ja ru es)
    set(_opentune_launch_assets "${CMAKE_CURRENT_SOURCE_DIR}/Resources/ios/Launch.xcassets")
    target_sources(OpenTuneStandalone_Standalone PRIVATE "${_opentune_launch_assets}")
    set_property(TARGET OpenTuneStandalone_Standalone APPEND PROPERTY RESOURCE
        "${_opentune_launch_assets}")
    set_target_properties(OpenTuneStandalone_Standalone PROPERTIES
        XCODE_ATTRIBUTE_DEVELOPMENT_LANGUAGE en)
else()
juce_add_plugin(OpenTune
    ${OPENTUNE_PLUGIN_COMMON_ARGS}
    FORMATS VST3
    IS_ARA_EFFECT TRUE
    ARA_TRANSFORMATION_FLAGS kARAPlaybackTransformationNoChanges
    PLIST_TO_MERGE
    "<plist version=\"1.0\">
    <dict>
        <key>LSMinimumSystemVersion</key>
        <string>${CMAKE_OSX_DEPLOYMENT_TARGET}</string>
        <key>NSHumanReadableCopyright</key>
        <string>Copyright © 2024-2026 DAYA. All rights reserved.</string>
    </dict>
    </plist>"
)

juce_add_plugin(OpenTuneStandalone
    ${OPENTUNE_PLUGIN_COMMON_ARGS}
    FORMATS Standalone
    IS_ARA_EFFECT FALSE
    PLIST_TO_MERGE
    "<plist version=\"1.0\">
    <dict>
        <key>LSMinimumSystemVersion</key>
        <string>${CMAKE_OSX_DEPLOYMENT_TARGET}</string>
        <key>LSApplicationCategoryType</key>
        <string>public.app-category.music</string>
        <key>NSHumanReadableCopyright</key>
        <string>Copyright © 2024-2026 DAYA. All rights reserved.</string>
        <key>NSMicrophoneUsageDescription</key>
        <string>OpenTune needs microphone access for real-time audio monitoring.</string>
    </dict>
    </plist>"
)
endif()

if(OPENTUNE_MACOS)
    # Temporary diagnostic AU: independent SharedCode and VST3 ARA identity,
    # without a module pin or installer integration.
    juce_add_plugin(OpenTuneAU
        ${OPENTUNE_PLUGIN_COMMON_ARGS}
        FORMATS AU
        IS_ARA_EFFECT TRUE
        ARA_TRANSFORMATION_FLAGS kARAPlaybackTransformationNoChanges
        PLIST_TO_MERGE
        "<plist version=\"1.0\">
        <dict>
            <key>LSMinimumSystemVersion</key>
            <string>${CMAKE_OSX_DEPLOYMENT_TARGET}</string>
            <key>NSHumanReadableCopyright</key>
            <string>Copyright © 2024-2026 DAYA. All rights reserved.</string>
        </dict>
        </plist>"
    )
endif()

# Each single-format SharedCode target compiles the COMMON source list and shares
# the same include dirs / link libs / definitions / build options.
if(OPENTUNE_IOS)
    set(OPENTUNE_SHARED_CODE_TARGETS OpenTuneStandalone)
else()
    set(OPENTUNE_SHARED_CODE_TARGETS OpenTune OpenTuneStandalone)
endif()
if(OPENTUNE_MACOS)
    list(APPEND OPENTUNE_SHARED_CODE_TARGETS OpenTuneAU)
endif()

if(OPENTUNE_MACOS AND NOT CMAKE_OSX_ARCHITECTURES STREQUAL CMAKE_HOST_SYSTEM_PROCESSOR)
    # The helper must be host-arch so it can run while the plugin is universal
    # or cross-compiled. JUCE 8.0.6 creates one executable named juce_vst3_helper.
    # Later JUCE revisions name it after the plugin instead.
    if(TARGET OpenTune_vst3_helper)
        set(OPENTUNE_VST3_HELPER_TARGET OpenTune_vst3_helper)
    elseif(TARGET juce_vst3_helper)
        set(OPENTUNE_VST3_HELPER_TARGET juce_vst3_helper)
    else()
        message(FATAL_ERROR
            "VST3 manifest helper target is missing. Expected OpenTune_vst3_helper or juce_vst3_helper.")
    endif()
    set_target_properties(${OPENTUNE_VST3_HELPER_TARGET} PROPERTIES
        OSX_ARCHITECTURES "${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()

# ==============================================================================
# Binary Data (Resources)
# ==============================================================================
set(OPENTUNE_UI_THEME_ASSETS
    Resources/UI/assets/piano_key_atlas.png
    Resources/UI/assets/piano_key_atlas@2x.png
    Resources/UI/assets/piano_key_atlas@3x.png)

file(GLOB OPENTUNE_CURSOR_ASSETS CONFIGURE_DEPENDS
    "Resources/UI/cursors/*.png")
list(SORT OPENTUNE_CURSOR_ASSETS)

juce_add_binary_data(OpenTuneResources
    SOURCES
        Resources/Fonts/HONORSansCN-Medium.ttf
        Resources/About/about.md
        Resources/PianoSamples-mp3/piano_21.mp3
        Resources/PianoSamples-mp3/piano_22.mp3
        Resources/PianoSamples-mp3/piano_23.mp3
        Resources/PianoSamples-mp3/piano_24.mp3
        Resources/PianoSamples-mp3/piano_25.mp3
        Resources/PianoSamples-mp3/piano_26.mp3
        Resources/PianoSamples-mp3/piano_27.mp3
        Resources/PianoSamples-mp3/piano_28.mp3
        Resources/PianoSamples-mp3/piano_29.mp3
        Resources/PianoSamples-mp3/piano_30.mp3
        Resources/PianoSamples-mp3/piano_31.mp3
        Resources/PianoSamples-mp3/piano_32.mp3
        Resources/PianoSamples-mp3/piano_33.mp3
        Resources/PianoSamples-mp3/piano_34.mp3
        Resources/PianoSamples-mp3/piano_35.mp3
        Resources/PianoSamples-mp3/piano_36.mp3
        Resources/PianoSamples-mp3/piano_37.mp3
        Resources/PianoSamples-mp3/piano_38.mp3
        Resources/PianoSamples-mp3/piano_39.mp3
        Resources/PianoSamples-mp3/piano_40.mp3
        Resources/PianoSamples-mp3/piano_41.mp3
        Resources/PianoSamples-mp3/piano_42.mp3
        Resources/PianoSamples-mp3/piano_43.mp3
        Resources/PianoSamples-mp3/piano_44.mp3
        Resources/PianoSamples-mp3/piano_45.mp3
        Resources/PianoSamples-mp3/piano_46.mp3
        Resources/PianoSamples-mp3/piano_47.mp3
        Resources/PianoSamples-mp3/piano_48.mp3
        Resources/PianoSamples-mp3/piano_49.mp3
        Resources/PianoSamples-mp3/piano_50.mp3
        Resources/PianoSamples-mp3/piano_51.mp3
        Resources/PianoSamples-mp3/piano_52.mp3
        Resources/PianoSamples-mp3/piano_53.mp3
        Resources/PianoSamples-mp3/piano_54.mp3
        Resources/PianoSamples-mp3/piano_55.mp3
        Resources/PianoSamples-mp3/piano_56.mp3
        Resources/PianoSamples-mp3/piano_57.mp3
        Resources/PianoSamples-mp3/piano_58.mp3
        Resources/PianoSamples-mp3/piano_59.mp3
        Resources/PianoSamples-mp3/piano_60.mp3
        Resources/PianoSamples-mp3/piano_61.mp3
        Resources/PianoSamples-mp3/piano_62.mp3
        Resources/PianoSamples-mp3/piano_63.mp3
        Resources/PianoSamples-mp3/piano_64.mp3
        Resources/PianoSamples-mp3/piano_65.mp3
        Resources/PianoSamples-mp3/piano_66.mp3
        Resources/PianoSamples-mp3/piano_67.mp3
        Resources/PianoSamples-mp3/piano_68.mp3
        Resources/PianoSamples-mp3/piano_69.mp3
        Resources/PianoSamples-mp3/piano_70.mp3
        Resources/PianoSamples-mp3/piano_71.mp3
        Resources/PianoSamples-mp3/piano_72.mp3
        Resources/PianoSamples-mp3/piano_73.mp3
        Resources/PianoSamples-mp3/piano_74.mp3
        Resources/PianoSamples-mp3/piano_75.mp3
        Resources/PianoSamples-mp3/piano_76.mp3
        Resources/PianoSamples-mp3/piano_77.mp3
        Resources/PianoSamples-mp3/piano_78.mp3
        Resources/PianoSamples-mp3/piano_79.mp3
        Resources/PianoSamples-mp3/piano_80.mp3
        Resources/PianoSamples-mp3/piano_81.mp3
        Resources/PianoSamples-mp3/piano_82.mp3
        Resources/PianoSamples-mp3/piano_83.mp3
        Resources/PianoSamples-mp3/piano_84.mp3
        Resources/PianoSamples-mp3/piano_85.mp3
        Resources/PianoSamples-mp3/piano_86.mp3
        Resources/PianoSamples-mp3/piano_87.mp3
        Resources/PianoSamples-mp3/piano_88.mp3
        Resources/PianoSamples-mp3/piano_89.mp3
        Resources/PianoSamples-mp3/piano_90.mp3
        Resources/PianoSamples-mp3/piano_91.mp3
        Resources/PianoSamples-mp3/piano_92.mp3
        Resources/PianoSamples-mp3/piano_93.mp3
        Resources/PianoSamples-mp3/piano_94.mp3
        Resources/PianoSamples-mp3/piano_95.mp3
        Resources/PianoSamples-mp3/piano_96.mp3
        Resources/PianoSamples-mp3/piano_97.mp3
        Resources/PianoSamples-mp3/piano_98.mp3
        Resources/PianoSamples-mp3/piano_99.mp3
        Resources/PianoSamples-mp3/piano_100.mp3
        Resources/PianoSamples-mp3/piano_101.mp3
        Resources/PianoSamples-mp3/piano_102.mp3
        Resources/PianoSamples-mp3/piano_103.mp3
        Resources/PianoSamples-mp3/piano_104.mp3
        Resources/PianoSamples-mp3/piano_105.mp3
        Resources/PianoSamples-mp3/piano_106.mp3
        Resources/PianoSamples-mp3/piano_107.mp3
        Resources/PianoSamples-mp3/piano_108.mp3
        ${OPENTUNE_UI_THEME_ASSETS}
        ${OPENTUNE_CURSOR_ASSETS}
)

# ==============================================================================
# Source Files
# ==============================================================================
# Each final wrapper has its own SharedCode target (OpenTune = VST3,
# OpenTuneStandalone = Standalone). The COMMON list is compiled once per target;
# no cross-format precompiled core library exists. Format-exclusive sources are
# attached to exactly one target below.
set(OPENTUNE_COMMON_SOURCES
        Source/Services/F0ExtractionService.cpp
        Source/Services/F0ExtractionService.h
        Source/Services/ReferenceAnalysisService.cpp
        Source/Services/ReferenceAnalysisService.h

        # Preferences UI
        Source/Editor/Preferences/SharedPreferencePages.cpp
        Source/Editor/Preferences/SharedPreferencePages.h
        Source/Editor/Preferences/TabbedPreferencesDialog.h

        # Core Plugin Files (single implementation trimmed per format by
        # JucePlugin_Build_Standalone / JucePlugin_Build_VST3 guards)
        Source/PluginProcessor.cpp
        Source/PluginProcessor.h

        # Inference Layer
        Source/Inference/RenderCache.cpp
        Source/Inference/VocoderFactory.h
        Source/Inference/VocoderFactory.cpp
        Source/Inference/DmlVocoder.h
        Source/Inference/DmlVocoder.cpp
        Source/Inference/SoundTouchStretcher.cpp
        Source/Inference/SoundTouchStretcher.h
        Source/Inference/TimeStretchCache.cpp
        Source/Inference/TimeStretchCache.h
        # AI Model Interfaces
        Source/Inference/F0Model.h
        Source/Inference/VocoderInterface.h
        Source/Inference/OnnxVocoderBase.h
        Source/Inference/OnnxVocoderBase.cpp
        Source/Inference/OnnxRuntimeProviderCompat.h

        # AI Model Implementations
        Source/Inference/FCPEExtractor.cpp
        Source/Inference/FCPEExtractor.h
        Source/Inference/PCNSFHifiGANVocoder.cpp
        Source/Inference/PCNSFHifiGANVocoder.h
        Source/Inference/ModelFactory.cpp
        Source/Inference/ModelFactory.h
        Source/Inference/F0InferenceService.cpp
        Source/Runtime/ProcessF0Runtime.cpp
        Source/Runtime/ProcessRenderRuntime.cpp
        Source/Inference/VocoderInferenceService.cpp

        # DSP
        Source/DSP/ResamplingManager.cpp
        Source/DSP/ResamplingManager.h
        Source/DSP/MelSpectrogram.cpp
        Source/DSP/MelSpectrogram.h
        Source/DSP/F0KeyDetector.cpp
        Source/DSP/F0KeyDetector.h
        Source/DSP/AutoTunePitchShifter.cpp
        Source/DSP/AutoTunePitchShifter.h
        Source/DSP/AutoTunePeriodDetector.cpp
        Source/DSP/AutoTunePeriodDetector.h
        Source/DSP/PhaseVocoderPitchShifter.cpp
        Source/DSP/PhaseVocoderPitchShifter.h
        Source/DSP/NoteEqProcessor.h
        Source/Audio/NotePitchAudition.cpp
        Source/Audio/NotePitchAudition.h

        # UI Layer
        Source/Standalone/UI/UIColors.h
        Source/Standalone/UI/UiAssets.h
        Source/Standalone/UI/ThemeTokens.h
        Source/Standalone/UI/OpenTuneLookAndFeel.h
        Source/Standalone/UI/OpenTuneTooltipWindow.h
        Source/Standalone/UI/BlueBreezeTheme.h
        Source/Standalone/UI/DarkBlueGreyTheme.h
        Source/Standalone/UI/AuroraTheme.h
        Source/Standalone/UI/AuroraLookAndFeel.h
        Source/Standalone/UI/AuroraLookAndFeel.cpp
        Source/Standalone/UI/ToolIds.h
        Source/Standalone/UI/ToolbarIcons.h
        Source/Standalone/UI/ParameterPanel.cpp
        Source/Standalone/UI/ParameterPanel.h
        Source/Standalone/UI/PianoRollComponent.cpp
        Source/Standalone/UI/PianoRollComponent.h
        Source/Standalone/UI/PianoRoll/PianoRollRenderer.cpp
        Source/Standalone/UI/PianoRoll/PianoRollRenderer.h
        Source/Standalone/UI/PianoRoll/PianoRollTimeMap.h
        Source/Standalone/UI/PianoRoll/F0VisualCache.cpp
        Source/Standalone/UI/PianoRoll/F0VisualCache.h
        Source/Standalone/UI/PianoRoll/F0VisualSegments.h

        Source/Standalone/UI/PianoRoll/PianoRollToolHandler.cpp
        Source/Standalone/UI/PianoRoll/PianoRollToolHandler.h
        Source/Standalone/UI/PianoRoll/InteractionState.cpp
        Source/Standalone/UI/PianoRoll/InteractionState.h
        
        Source/Standalone/UI/PianoRoll/EqGraphRenderer.cpp
        Source/Standalone/UI/PianoRoll/EqGraphRenderer.h
        Source/Standalone/UI/PianoRoll/EqBandInteraction.h
        Source/Standalone/UI/PianoRoll/EqBandInteraction.cpp
        Source/Standalone/UI/PianoRoll/EqPopupComponent.cpp
        Source/Standalone/UI/PianoRoll/EqPopupComponent.h

        Source/Standalone/UI/ViewMapper.h
        Source/Standalone/UI/MenuBarComponent.cpp
        Source/Standalone/UI/MenuBarComponent.h
        Source/Standalone/UI/TransportBarComponent.cpp
        Source/Standalone/UI/TransportBarComponent.h
        Source/Standalone/UI/TopBarComponent.cpp
        Source/Standalone/UI/TopBarComponent.h
        Source/Standalone/UI/TouchTooltipPresenter.h
        Source/Standalone/UI/TouchSubmenuOpener.h
        Source/Standalone/UI/DemoTourCallout.h
        Source/Standalone/UI/TimelineOverviewComponent.cpp
        Source/Standalone/UI/TimelineOverviewComponent.h

        Source/Standalone/UI/TimelineViewportCamera.h
        Source/Standalone/UI/TimelineViewportPolicy.cpp
        Source/Standalone/UI/TimelineViewportPolicy.h
        Source/Standalone/UI/TimelineLayerComposer.cpp
        Source/Standalone/UI/TimelineLayerComposer.h
        Source/Standalone/UI/WaveformMipmap.cpp
        Source/Standalone/UI/WaveformMipmap.h
        Source/Editor/AutoRenderOverlayComponent.h
        Source/Editor/OnboardingOverlayComponent.cpp
        Source/Editor/OnboardingOverlayComponent.h
        Source/Editor/PitchShiftDialogContent.h
        Source/Editor/ConfirmDialogContent.h
        Source/Editor/GpuInferenceFailurePrompt.h
        Source/Editor/AboutDialogContent.h
        Source/Editor/ShortcutCaptureDialogContent.h
        Source/Editor/ComponentListenerSubscription.h

        # Utilities
        Source/Utils/PitchCurve.cpp
        Source/Utils/PitchCurve.h
        Source/Utils/NoteGenerator.cpp
        Source/Utils/NoteGenerator.h
        Source/Utils/NoteGeneratorTypes.h
        Source/Utils/ScaleSnap.cpp
        Source/Utils/ScaleSnap.h
        Source/Utils/PianoKeyAudition.cpp
        Source/Utils/PianoKeyAudition.h
        Source/Utils/NoteAudition.cpp
        Source/Utils/NoteAudition.h
        Source/Utils/NoteSpeech.h
        Source/Utils/ScreenReaderAnnouncer.cpp
        Source/Utils/ScreenReaderAnnouncer.h
        Source/Utils/AccessibleComboBox.h
        Source/Utils/AccessibleKnob.h
        Source/Utils/AccessibleKnob.cpp
        Source/Utils/AccessibleToggleButton.h
        Source/Utils/ContextMenuKey.cpp
        Source/Utils/ContextMenuKey.h
        Source/Utils/AppLogger.cpp
        Source/Utils/AppLogger.h
        Source/Utils/ExternalEditSession.cpp
        Source/Utils/ExternalEditSession.h
        Source/Utils/ExternalEditLaunch.h
        Source/Utils/EditorUiSync.h
        Source/Utils/ChannelLayoutLogger.cpp
        Source/Utils/ChannelLayoutLogger.h
        Source/Utils/AppPreferences.cpp
        Source/Utils/AppPreferences.h
        Source/Utils/PreferenceApplyOperation.cpp
        Source/Utils/PreferenceApplyOperation.h
        Source/Utils/PianoRollVisualPreferences.h
        Source/Utils/PitchUtils.h
        Source/Utils/PlayHeadState.h
        Source/Utils/DetectedKey.h
        Source/Utils/Note.h
        Source/Utils/NoteEqSettings.h
        Source/Utils/EqFilterEditOps.h
        Source/Utils/EqFilterEditOps.cpp
        Source/Utils/SpectrumDisplayData.h
        Source/Utils/ModelPathResolver.h
        Source/Utils/CpuBudgetManager.cpp
        Source/Utils/CpuBudgetManager.h
        Source/Utils/AccelerationDetector.cpp
        Source/Utils/AccelerationDetector.h
        Source/Utils/SimdAccelerator.cpp
        Source/Utils/SimdAccelerator.h
        Source/Utils/UndoManager.cpp
        Source/Utils/UndoManager.h
        Source/Utils/PianoRollEditAction.cpp
        Source/Utils/PianoRollEditAction.h
        Source/Utils/SelectedNoteParameterEdit.cpp
        Source/Utils/SelectedNoteParameterEdit.h
        Source/Utils/SelectedNoteEqEdit.cpp
        Source/Utils/SelectedNoteEqEdit.h
        Source/Utils/SelectedNoteDeleteEdit.cpp
        Source/Utils/SelectedNoteDeleteEdit.h
        Source/Utils/PasteTopologyEdit.cpp
        Source/Utils/PasteTopologyEdit.h
        Source/Utils/ScissorsTopologyEdit.cpp
        Source/Utils/ScissorsTopologyEdit.h
        Source/Utils/ManualCorrectionEdit.cpp
        Source/Utils/ManualCorrectionEdit.h
        Source/Utils/DrawNoteEdit.cpp
        Source/Utils/DrawNoteEdit.h
        Source/Utils/NoteDraftEdit.cpp
        Source/Utils/NoteDraftEdit.h
        Source/Utils/NoteResizeEdit.cpp
        Source/Utils/NoteResizeEdit.h
        Source/Utils/AutomationLane.cpp
        Source/Utils/AutomationLane.h
        Source/Utils/VolumeEnvelopeEditAction.cpp
        Source/Utils/VolumeEnvelopeEditAction.h
        Source/Utils/VolumeEnvelopeRegionEdit.cpp
        Source/Utils/VolumeEnvelopeRegionEdit.h
        Source/Utils/EraserStrokeEdit.cpp
        Source/Utils/EraserStrokeEdit.h
        Source/Utils/PitchShiftSettings.h
        Source/Utils/PitchShiftEditAction.cpp
        Source/Utils/PitchShiftEditAction.h
        Source/Utils/TimeGrid.cpp
        Source/Utils/TimeGrid.h
        Source/Utils/TimeGridEdit.cpp
        Source/Utils/TimeGridEdit.h
        Source/Utils/TimeGridEditAction.cpp
        Source/Utils/TimeGridEditAction.h
        Source/Utils/SilentGapDetector.cpp
        Source/Utils/SilentGapDetector.h
        Source/Utils/TimeCoordinate.cpp
        Source/Utils/TimeCoordinate.h
        Source/Utils/CaptureContentSlice.cpp
        Source/Utils/CaptureContentSlice.h

        # Content Layer (shared contracts only; Standalone/Capture domains are
        # attached to exactly one SharedCode target below)
        Source/Content/ContentKey.h
        Source/Content/ContentEditCommands.cpp
        Source/Content/DomainContentOwner.h
        Source/Content/AnalysisState.h
        Source/Content/ContentState.h
        Source/Content/ContentSnapshotProjection.h
        Source/Content/ContentSnapshotProjection.cpp
        Source/Content/EditableContentSnapshot.h
        Source/Content/NoteIndex.h
        Source/Content/NoteIndex.cpp
        Source/Content/ContentPatchGeometry.h

        # Render Layer
        Source/Render/PlaybackReadSource.h
        Source/Render/PlaybackSourcePublisher.h
        Source/Render/PlaybackSourcePublisher.cpp
        Source/Render/RenderJob.h
        Source/Render/Stage2Request.h
        Source/Render/RenderCacheRegistry.h
        Source/Render/RenderCacheRegistry.cpp
        Source/Render/RenderWorker.h
        Source/Render/RenderWorker.cpp
        Source/Render/ContentRenderService.h
        Source/Render/ContentRenderService.cpp
        Source/Render/Stage2TimeStretchRebuilder.h
        Source/Render/Stage2TimeStretchRebuilder.cpp
        Source/Render/StretcherPool.h
        Source/Render/StretcherPool.cpp
        Source/Render/RenderChunkPlanner.h
        Source/Render/RenderChunkPlanner.cpp
)

# Standalone-only SharedCode sources (never referenced by the VST3 target).
set(OPENTUNE_STANDALONE_SOURCES
        Source/Plugin/StandaloneProcessorStateCodec.cpp
        Source/Plugin/StandaloneProcessorStateCodec.h

        Source/Audio/AudioFormatRegistry.cpp
        Source/Audio/AudioFormatRegistry.h
        Source/Control/ControlApiOptions.cpp
        Source/Control/ControlApiOptions.h
        Source/Control/ControlDataDirectory.cpp
        Source/Control/ControlDataDirectory.h
        Source/Control/ControlJson.cpp
        Source/Control/ControlJson.h
        Source/Control/ControlPathPolicy.cpp
        Source/Control/ControlPathPolicy.h
        Source/Utils/AudioDeviceSettings.cpp
        Source/Utils/AudioDeviceSettings.h

        Source/SourceStore.cpp
        Source/SourceStore.h
        Source/StandaloneArrangement.cpp
        Source/StandaloneArrangement.h
        Source/Standalone/StandaloneMediaOperations.cpp
        Source/Standalone/StandaloneMediaOperations.h


        Source/Utils/ProjectModel.cpp
        Source/Utils/ProjectModel.h
        Source/Utils/ProjectPersistence.cpp
        Source/Utils/ProjectPersistence.h
        Source/Utils/AtomicFileCommit.cpp
        Source/Utils/AtomicFileCommit.h
        Source/Utils/ProjectSession.cpp
        Source/Utils/ProjectSession.h
        Source/Standalone/ProjectOperation.cpp
        Source/Standalone/ProjectOperation.h
        Source/Utils/PlacementActions.cpp
        Source/Utils/PlacementActions.h
        Source/Utils/UndoActionNames.cpp
        Source/Utils/UndoActionNames.h

        Source/Content/StandaloneRetiredContentRecord.h
        Source/Content/StandaloneClipContent.h
        Source/Content/StandaloneClipContent.cpp
        Source/Content/StandaloneContentRepository.h
        Source/Content/StandaloneContentRepository.cpp

        Source/Standalone/UI/TrackPanelComponent.cpp
        Source/Standalone/UI/TrackPanelComponent.h
        Source/Standalone/UI/ArrangementViewComponent.cpp
        Source/Standalone/UI/ArrangementViewComponent.h
        Source/Standalone/UI/TimelineCompositeCache.cpp
        Source/Standalone/UI/TimelineCompositeCache.h
        Source/Standalone/UI/RippleOverlayComponent.h
        Source/Utils/TouchInput.h
)

# Non-Standalone state/capture sources (never referenced by the Standalone target).
set(OPENTUNE_NON_STANDALONE_SOURCES
        Source/Plugin/Vst3ProcessorStateCodec.cpp
        Source/Plugin/Vst3ProcessorStateCodec.h
        Source/Plugin/ReaperHostBridge.cpp
        Source/Plugin/ReaperHostBridge.h
        Source/Content/CaptureSegmentContent.h
        Source/Content/CaptureSegmentContent.cpp
)

foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
    target_sources(${_opentune_target} PRIVATE ${OPENTUNE_COMMON_SOURCES})
endforeach()
target_sources(OpenTuneStandalone PRIVATE ${OPENTUNE_STANDALONE_SOURCES})
if(OPENTUNE_IOS)
    target_sources(OpenTuneStandalone PRIVATE
        Source/Utils/TouchInput_ios.mm
        Source/Utils/IosDocumentPicker.h
        Source/Utils/IosDocumentPicker.mm
        Source/Utils/IosFormFactor.h
        Source/Utils/IosFormFactor.mm
        Source/Standalone/UI/WebDrawer.h)
endif()
if(NOT OPENTUNE_IOS)
    target_sources(OpenTune PRIVATE ${OPENTUNE_NON_STANDALONE_SOURCES})
endif()
if(OPENTUNE_MACOS)
    target_sources(OpenTuneAU PRIVATE ${OPENTUNE_NON_STANDALONE_SOURCES})
endif()

# ==============================================================================
# Conditional Source Files per Format
# ==============================================================================
# Standalone application files live on the final wrapper; the SharedCode target
# only defines createOpenTuneEditor which these TUs implement.
set(OPENTUNE_STANDALONE_APP_SOURCES
    Source/Standalone/StandaloneApp.cpp
    Source/Standalone/StandaloneApp.h
    Source/Utils/D3D12AgilityBootstrap.cpp
    Source/Standalone/EditorFactoryStandalone.cpp
    Source/Standalone/PluginEditor.cpp
    Source/Standalone/PluginEditor.h
    Source/Standalone/StandaloneAudioDeviceSync.cpp
    Source/Standalone/StandaloneAudioDeviceSync.h
    Source/Editor/Preferences/StandalonePreferencePages.cpp
    Source/Editor/Preferences/StandalonePreferencePages.h
    Source/Utils/PlatformFileDialogs.cpp
    Source/Utils/PlatformFileDialogs.h
    Source/Utils/IosFormFactor.h
    Source/Utils/IosFormFactor.cpp
    Source/Utils/DemoProject.h
    Source/Utils/DemoProject.cpp
    Source/Utils/DemoTourGate.h
    Source/Standalone/UI/DemoTourCallout.h
)

target_sources(OpenTuneStandalone_Standalone PRIVATE ${OPENTUNE_STANDALONE_APP_SOURCES})
target_compile_definitions(OpenTuneStandalone_Standalone PRIVATE
    JUCE_USE_CUSTOM_PLUGIN_STANDALONE_APP=1
)

set(OPENTUNE_VST3_APP_SOURCES
    Source/Utils/D3D12AgilityBootstrap.cpp
    Source/Utils/Vst3ModulePin.cpp
    Source/Editor/EditorFactoryPlugin.cpp
    Source/Plugin/PluginEditor.cpp
    Source/Plugin/PluginEditor.h
)

if(NOT OPENTUNE_IOS)
    target_sources(OpenTune_VST3 PRIVATE ${OPENTUNE_VST3_APP_SOURCES})
endif()

if(OPENTUNE_MACOS)
    target_sources(OpenTuneAU_AU PRIVATE
        Source/Editor/EditorFactoryPlugin.cpp
        Source/Plugin/PluginEditor.cpp
        Source/Plugin/PluginEditor.h
    )
endif()

if(MSVC)
    target_compile_options(OpenTuneStandalone_Standalone PRIVATE /utf-8 /bigobj)
    target_compile_options(OpenTune_VST3 PRIVATE /utf-8 /bigobj)
endif()

# ARA2 document integration is compiled into each ARA-enabled SharedCode target.
set(OPENTUNE_ARA_SOURCES
    Source/ARA/AudioSource.cpp
    Source/ARA/AudioSource.h
    Source/ARA/AudioModification.cpp
    Source/ARA/AudioModification.h
    Source/ARA/AraSourceWorker.cpp
    Source/ARA/AraSourceWorker.h
    Source/ARA/PlaybackRegion.cpp
    Source/ARA/PlaybackRegion.h
    Source/ARA/AraContentArchive.cpp
    Source/ARA/AraContentArchive.h
    Source/ARA/OpenTuneDocumentController.cpp
    Source/ARA/OpenTuneDocumentController.h
    Source/ARA/OpenTuneEditorRenderer.cpp
    Source/ARA/OpenTuneEditorRenderer.h
    Source/ARA/OpenTunePlaybackRenderer.cpp
    Source/ARA/OpenTunePlaybackRenderer.h
)
if(NOT OPENTUNE_IOS)
    target_sources(OpenTune PRIVATE ${OPENTUNE_ARA_SOURCES})
endif()
if(OPENTUNE_MACOS)
    target_sources(OpenTuneAU PRIVATE ${OPENTUNE_ARA_SOURCES})
endif()

# Runtime fallback for AU/VST3 hosts that do not bind the ARA2 extension.
# CaptureSession remains part of the same ARA2-capable plugin binary.
set(OPENTUNE_CAPTURE_SOURCES
    Source/Plugin/Capture/CaptureRingBuffer.cpp
    Source/Plugin/Capture/CaptureRingBuffer.h
    Source/Plugin/Capture/CaptureSegment.h
    Source/Plugin/Capture/CaptureSession.cpp
    Source/Plugin/Capture/CaptureSession.h
    Source/Plugin/Capture/CapturePersistence.cpp
    Source/Plugin/Capture/CapturePersistence.h
)
if(NOT OPENTUNE_IOS)
    target_sources(OpenTune PRIVATE ${OPENTUNE_CAPTURE_SOURCES})
endif()
if(OPENTUNE_MACOS)
    target_sources(OpenTuneAU PRIVATE ${OPENTUNE_CAPTURE_SOURCES})
endif()

# SoundTouch Library v2.3.2 (WSOLA time-stretch for vocal Stage 2).
# Replaced Rubber Band R3 (phase vocoder) — see archive change swap-time-stretch-to-soundtouch.
# License: LGPL-2.1. See LICENSES/soundtouch.LGPL-2.1.txt.
set(SOUNDTOUCH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/soundtouch-2.3.2)
if(EXISTS ${SOUNDTOUCH_DIR}/source/SoundTouch/SoundTouch.cpp)
    set(OPENTUNE_SOUNDTOUCH_SOURCES
        ${SOUNDTOUCH_DIR}/source/SoundTouch/AAFilter.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/FIFOSampleBuffer.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/FIRFilter.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/InterpolateCubic.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/InterpolateLinear.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/InterpolateShannon.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/RateTransposer.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/SoundTouch.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/TDStretch.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/cpu_detect_x86.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/sse_optimized.cpp
        ${SOUNDTOUCH_DIR}/source/SoundTouch/mmx_optimized.cpp
    )
    # SoundTouch's STTypes.h gates x86 SIMD using the compiler's per-slice
    # architecture macros; do not derive this from the configure host.
    foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
        target_sources(${_opentune_target} PRIVATE ${OPENTUNE_SOUNDTOUCH_SOURCES})
        target_compile_definitions(${_opentune_target} PRIVATE SOUNDTOUCH_FLOAT_SAMPLES)
    endforeach()
    if(MSVC)
        # Suppress benign MSVC warnings from vendored SoundTouch code:
        #   C4458 - 'output' parameter shadows FIFOProcessor::output member (SoundTouch.cpp:511)
        #   C4702 - unreachable code after ST_THROW_RT_ERROR (FIFOSamplePipe.h:63)
        set(SOUNDTOUCH_MSVC_WARN "/wd4458" "/wd4702")
        set_source_files_properties(
            "${SOUNDTOUCH_DIR}/source/SoundTouch/AAFilter.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/FIFOSampleBuffer.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/FIRFilter.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/InterpolateCubic.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/InterpolateLinear.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/InterpolateShannon.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/RateTransposer.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/SoundTouch.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/TDStretch.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/cpu_detect_x86.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/sse_optimized.cpp"
            "${SOUNDTOUCH_DIR}/source/SoundTouch/mmx_optimized.cpp"
            PROPERTIES
                COMPILE_OPTIONS "${SOUNDTOUCH_MSVC_WARN}"
        )
    endif()
    message(STATUS "SoundTouch: vendored at ${SOUNDTOUCH_DIR}")
else()
    message(FATAL_ERROR "SoundTouch source not found at ${SOUNDTOUCH_DIR}/source/SoundTouch/SoundTouch.cpp")
endif()

# ==============================================================================
# Include Directories
# ==============================================================================
foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
    target_include_directories(${_opentune_target}
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/r8brain-free-src-master
            ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/soundtouch-2.3.2/include
            ${ONNXRUNTIME_INCLUDE_DIR}
            # JUCE module include paths — required for juce::* namespace resolution
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_audio_basics>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_audio_utils>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_core>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_data_structures>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_dsp>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_events>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_gui_basics>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_gui_extra>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_graphics>
            $<BUILD_INTERFACE:${OPENTUNE_JUCE_DIR}/modules/juce_opengl>
    )
endforeach()

if(WIN32)
    foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
        target_include_directories(${_opentune_target}
            PRIVATE
                ${ONNXRUNTIME_DML_GENERATED_INCLUDE_DIR}
                ${D3D12_AGILITY_INCLUDE_DIR}
                ${D3D12_AGILITY_D3DX12_INCLUDE_DIR}
                ${D3D12_AGILITY_NATIVE_DIR}
                ${DIRECTML_INCLUDE_DIR}
        )
    endforeach()
endif()

# ==============================================================================
# JUCE Modules Linking
# ==============================================================================
foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
    target_link_libraries(${_opentune_target}
        PRIVATE
            juce::juce_audio_utils
            juce::juce_audio_processors
            juce::juce_cryptography
            juce::juce_dsp
            juce::juce_opengl
            juce::juce_graphics
            juce::juce_gui_basics
            juce::juce_gui_extra
            OpenTuneResources

        PUBLIC
            juce::juce_recommended_config_flags
            # 不启用 LTO：/GL 让每次链接都要做整程序代码生成（单条 30s 级），
            # 且与增量链接互斥。并发链接已由 opentune_link 池限流。
            juce::juce_recommended_warning_flags
    )
endforeach()

# ==============================================================================
# ONNX Runtime Linking
# ==============================================================================
foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
    if(WIN32)
        target_link_libraries(${_opentune_target} PRIVATE "${OPENTUNE_ORT_IMPORT_LIB}")
        add_dependencies(${_opentune_target} OpenTuneOnnxRuntimeImportLib)
    elseif(OPENTUNE_IOS)
        target_link_libraries(${_opentune_target} PRIVATE
            "${ONNXRUNTIME_IOS_STATIC_LIB}"
            "-framework Accelerate"
            "-framework CoreML"
            "-framework Foundation")
    elseif(APPLE)
        target_link_libraries(${_opentune_target} PRIVATE "${ONNXRUNTIME_DYLIB}")
        target_link_libraries(${_opentune_target} PRIVATE "-framework Accelerate")
    endif()
endforeach()

if(WIN32)
    foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
        target_link_libraries(${_opentune_target}
            PRIVATE
                "${OPENTUNE_D3D12_SYSTEM_LIB}"
                "${OPENTUNE_DXGI_SYSTEM_LIB}"
                version
        )
    endforeach()
endif()

# ==============================================================================
# Compile Definitions
# ==============================================================================
foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
    target_compile_definitions(${_opentune_target}
        PUBLIC
            # iOS opens help pages in an in-app WKWebView drawer (Source/Standalone/UI/WebDrawer.h).
            JUCE_WEB_BROWSER=$<IF:$<BOOL:${OPENTUNE_IOS}>,1,0>
            JUCE_USE_CURL=0
            JUCE_VST3_CAN_REPLACE_VST2=0
            JUCE_REPORT_APP_USAGE=0
            JUCE_STRICT_REFCOUNTEDPOINTER=1
            JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1

        PUBLIC
            # 自报产品版本：Control API appVersion、工程持久化头、启动日志、
            # Standalone 应用身份。PUBLIC 使链接共享代码的 exe 目标同样可见。
            OPENTUNE_VERSION="${OPENTUNE_PRODUCT_VERSION}"

        PRIVATE
            # OpenTune specific
            OPENTUNE_D3D12_AGILITY_SDK_VERSION=${OPENTUNE_D3D12_SDK_VERSION}
            ORT_API_MANUAL_INIT
            # Both products decode the embedded MP3 piano samples.
            JUCE_USE_MP3AUDIOFORMAT=1
    )
endforeach()

# File import and audio-device backends belong only to the Standalone product.
target_compile_definitions(OpenTuneStandalone PRIVATE
    JUCE_USE_FLAC=1
    JUCE_USE_OGGVORBIS=1
)
if(NOT OPENTUNE_IOS)
    target_compile_definitions(OpenTune PRIVATE
        JUCE_USE_FLAC=0
        JUCE_USE_OGGVORBIS=0
    )
endif()
if(OPENTUNE_MACOS)
    target_compile_definitions(OpenTuneAU PRIVATE
        JUCE_USE_FLAC=0
        JUCE_USE_OGGVORBIS=0
    )
endif()

if(WIN32)
    target_compile_definitions(OpenTuneStandalone PUBLIC JUCE_ASIO=1 JUCE_WASAPI=1)
    target_compile_definitions(OpenTuneStandalone PRIVATE JUCE_USE_WINDOWS_MEDIA_FORMAT=1)
    target_compile_definitions(OpenTune PUBLIC JUCE_ASIO=0 JUCE_WASAPI=0)
    target_compile_definitions(OpenTune PRIVATE JUCE_USE_WINDOWS_MEDIA_FORMAT=0)
endif()

# ==============================================================================
# Platform-specific Settings
# ==============================================================================
if(WIN32)
    if(MSVC)
        foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
            target_compile_options(${_opentune_target} PRIVATE /utf-8 /wd4100 /wd4127)
        endforeach()
        # MelSpectrogram/SimdAccelerator 保持基线指令集：/arch:AVX2 会把 vmovaps 等指令
        # 编进 pre-Haswell CPU 无法执行的代码路径，触发 0xC000001D 闪退；
        # FFT 性能由 juce::dsp::FFT 自身实现保证，与编译旗标无关
        # Delay load the renamed ONNX Runtime DLL for the Standalone application
        target_link_options(OpenTuneStandalone_Standalone PRIVATE "/DELAYLOAD:${OPENTUNE_ORT_DLL_NAME}")
        target_link_libraries(OpenTuneStandalone_Standalone PRIVATE delayimp)
        target_compile_options(OpenTuneStandalone_Standalone PRIVATE /wd4100)
        add_dependencies(OpenTuneStandalone_Standalone OpenTuneOnnxRuntimeImportLib)

        # Delay load the renamed ONNX Runtime DLL for VST3 plugin
        target_link_options(OpenTune_VST3 PRIVATE "/DELAYLOAD:${OPENTUNE_ORT_DLL_NAME}")
        target_link_libraries(OpenTune_VST3 PRIVATE delayimp)
        target_compile_options(OpenTune_VST3 PRIVATE /wd4100)
        add_dependencies(OpenTune_VST3 OpenTuneOnnxRuntimeImportLib)
    endif()
elseif(APPLE)
    foreach(_opentune_target IN LISTS OPENTUNE_SHARED_CODE_TARGETS)
        target_compile_options(${_opentune_target} PRIVATE -Wno-unused-parameter)
    endforeach()

    # Product-specific Info.plist metadata is injected by each juce_add_plugin
    # declaration above; no second pass is needed here.

    if(OPENTUNE_MACOS)
        # Build distributable bundles with only bundle-relative runtime search paths.
        # BUILD_WITH_INSTALL_RPATH prevents CMake from embedding ONNXRUNTIME_LIB_DIR.
        set_target_properties(OpenTuneStandalone_Standalone PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "@executable_path/../Frameworks"
        )
        set_target_properties(OpenTune_VST3 PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "@loader_path/../Frameworks"
        )
        set_target_properties(OpenTuneAU_AU PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "@loader_path/../Frameworks"
        )

        set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide.html" PROPERTIES
            HEADER_FILE_ONLY TRUE
            MACOSX_PACKAGE_LOCATION "Resources/docs"
        )
        target_sources(OpenTuneStandalone_Standalone PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide.html")
    endif()
endif()

# ==============================================================================
# Standalone Bundle Resources
# ==============================================================================
# Define model files
# 社区声码器权重（默认）
set(HIFIGAN_MODEL_COMMUNITY "${CMAKE_CURRENT_SOURCE_DIR}/pc_nsf_hifigan_44.1k_ONNX/pc_nsf_hifigan_44.1k_hop512_128bin_2025.02.onnx")
set(FCPE_MODEL              "${CMAKE_CURRENT_SOURCE_DIR}/models/fcpe.onnx")

# First-run demo (Source/Utils/DemoProject.cpp): the audio stays inside the bundle/dir,
# only the project file is generated under Documents/Projects.
file(GLOB OPENTUNE_DEMO_AUDIO "${CMAKE_CURRENT_SOURCE_DIR}/assets/*.wav")
list(LENGTH OPENTUNE_DEMO_AUDIO OPENTUNE_DEMO_AUDIO_COUNT)
if(NOT OPENTUNE_DEMO_AUDIO_COUNT EQUAL 1 OR NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/Demo.otproj")
    message(FATAL_ERROR "assets/ must contain Demo.otproj and exactly one demo .wav")
endif()

# --- ONNX Runtime library copying ---
if(WIN32)
    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -f
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/onnxruntime.dll"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/onnxruntime_providers_shared.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${ONNXRUNTIME_DLL}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/${OPENTUNE_ORT_DLL_NAME}"
        COMMENT "Copying ONNX Runtime DLL (renamed) to Standalone..."
    )

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${DIRECTML_DLL}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/DirectML.dll"
        COMMENT "Copying DirectML runtime DLL to Standalone..."
    )

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/D3D12"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${D3D12_CORE_DLL}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/D3D12/D3D12Core.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${D3D12_SDK_LAYERS_DLL}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/D3D12/D3D12SDKLayers.dll"
        COMMENT "Copying DirectX Agility runtime to Standalone..."
    )

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/models"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${HIFIGAN_MODEL_COMMUNITY}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/models/hifigan.onnx"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FCPE_MODEL}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/models/fcpe.onnx"
        COMMENT "Copying AI models to Standalone..."
    )

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/Demo"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/Demo.otproj"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/Demo/Demo.otproj"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${OPENTUNE_DEMO_AUDIO}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/Demo/Demo.wav"
        COMMENT "Copying the demo project to Standalone directory..."
    )

elseif(OPENTUNE_IOS)
    # iOS bundles are flat: ModelPathResolver finds <executable dir>/models, the
    # first-run demo lives in Demo/ (Source/Utils/DemoProject.cpp; only the project
    # file is generated under Documents/Projects) and the User Guide in docs/.
    # CopyIntoIosBundle.cmake also targets the right bundle during Xcode Archive.
    set(OPENTUNE_IOS_BUNDLE_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/ios-bundle-resources.txt")
    set(_opentune_ios_resources
        "${FCPE_MODEL}\tmodels/fcpe.onnx")
    # 模拟器不加载修音声码器（回放无声），音符识别仍需要 fcpe.onnx。
    if(NOT OPENTUNE_IOS_SIMULATOR)
        list(APPEND _opentune_ios_resources
            "${HIFIGAN_MODEL_COMMUNITY}\tmodels/hifigan.onnx")
    endif()
    list(APPEND _opentune_ios_resources
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/Demo.otproj\tDemo/Demo.otproj"
        "${OPENTUNE_DEMO_AUDIO}\tDemo/Demo.wav")
    foreach(_opentune_guide UserGuide UserGuide_en UserGuide_ja UserGuide_ru UserGuide_es)
        list(APPEND _opentune_ios_resources
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/${_opentune_guide}.html\tdocs/${_opentune_guide}.html")
    endforeach()
    foreach(_opentune_lang IN LISTS OPENTUNE_IOS_LAUNCH_LANGUAGES)
        list(APPEND _opentune_ios_resources
            "${CMAKE_CURRENT_SOURCE_DIR}/Resources/ios/${_opentune_lang}.lproj/LaunchScreen.strings\t${_opentune_lang}.lproj/LaunchScreen.strings")
    endforeach()
    list(JOIN _opentune_ios_resources "\n" _opentune_ios_manifest)
    file(WRITE "${OPENTUNE_IOS_BUNDLE_MANIFEST}" "${_opentune_ios_manifest}\n")

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            "-DBUNDLE_DIR=$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>"
            "-DMANIFEST=${OPENTUNE_IOS_BUNDLE_MANIFEST}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyIntoIosBundle.cmake"
        COMMENT "Copying models, demo and User Guide into the iOS app bundle..."
        VERBATIM
    )

    # Product > Archive must install only the app, otherwise Xcode produces a
    # "Generic Xcode Archive" (scripts/makeXcodeProject.sh sets SKIP_INSTALL=YES
    # for every other target).
    set_target_properties(OpenTuneStandalone_Standalone PROPERTIES
        XCODE_ATTRIBUTE_SKIP_INSTALL NO
        XCODE_ATTRIBUTE_INSTALL_PATH "$(LOCAL_APPS_DIR)")

elseif(APPLE)
    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Frameworks"
        COMMAND ${CMAKE_COMMAND}
            "-DORT_FRAMEWORKS_DIR=$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Frameworks"
            "-DORT_KEEP_FILENAME=libonnxruntime.${OPENTUNE_ONNXRUNTIME_VERSION}.dylib"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CleanStaleOrtDylibs.cmake"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${ONNXRUNTIME_DYLIB}"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Frameworks/"
        COMMENT "Copying ONNX Runtime dylib to app bundle Frameworks (removing stale versions)..."
    )

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/models"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${HIFIGAN_MODEL_COMMUNITY}"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/models/hifigan.onnx"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FCPE_MODEL}"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/models/fcpe.onnx"
        COMMENT "Copying AI models to app bundle Resources..."
    )

    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/Demo"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/Demo.otproj"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/Demo/Demo.otproj"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${OPENTUNE_DEMO_AUDIO}"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/Demo/Demo.wav"
        COMMENT "Copying the demo project to macOS app bundle Resources..."
    )
else()
    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/Demo"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/Demo.otproj"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/Demo/Demo.otproj"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${OPENTUNE_DEMO_AUDIO}"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/Demo/Demo.wav"
        COMMENT "Copying the demo project alongside the Standalone executable..."
    )
endif()

if(OPENTUNE_MACOS)
    # macOS: docs go in Contents/Resources/docs/ (bundle standard)
    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/docs"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide.html"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/docs/UserGuide.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_en.html"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/docs/UserGuide_en.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_ja.html"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/docs/UserGuide_ja.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_ru.html"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/docs/UserGuide_ru.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_es.html"
            "$<TARGET_BUNDLE_DIR:OpenTuneStandalone_Standalone>/Contents/Resources/docs/UserGuide_es.html"
        COMMENT "Copying UserGuide translations to app bundle Resources..."
    )
elseif(NOT OPENTUNE_IOS)  # iOS copies docs with its other bundle resources
    # Windows: docs go alongside the executable. iOS copies them with the bundle manifest.
    add_custom_command(TARGET OpenTuneStandalone_Standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/docs"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide.html"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/docs/UserGuide.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_en.html"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/docs/UserGuide_en.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_ja.html"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/docs/UserGuide_ja.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_ru.html"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/docs/UserGuide_ru.html"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_es.html"
            "$<TARGET_FILE_DIR:OpenTuneStandalone_Standalone>/docs/UserGuide_es.html"
        COMMENT "Copying UserGuide translations to Standalone..."
    )
endif()

# ==============================================================================
# AU Bundle Resources
# ==============================================================================
if(APPLE AND TARGET OpenTuneAU_AU)
    add_custom_command(TARGET OpenTuneAU_AU POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Frameworks"
        COMMAND ${CMAKE_COMMAND}
            "-DORT_FRAMEWORKS_DIR=$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Frameworks"
            "-DORT_KEEP_FILENAME=libonnxruntime.${OPENTUNE_ONNXRUNTIME_VERSION}.dylib"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CleanStaleOrtDylibs.cmake"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${ONNXRUNTIME_DYLIB}"
            "$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Frameworks/"
        COMMENT "Copying ONNX Runtime dylib to AU component Frameworks (removing stale versions)..."
    )

    add_custom_command(TARGET OpenTuneAU_AU POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Resources/models"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${HIFIGAN_MODEL_COMMUNITY}"
            "$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Resources/models/hifigan.onnx"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FCPE_MODEL}"
            "$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Resources/models/fcpe.onnx"
        COMMENT "Copying AI models to AU component Resources..."
    )

    # JUCE emits only "ARA", while the ARA SDK AUv2 example lists both
    # "Effect" and "ARA". Apply the required tags before packaging signs the AU.
    add_custom_command(TARGET OpenTuneAU_AU POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            "-DAU_INFO_PLIST=$<TARGET_BUNDLE_DIR:OpenTuneAU_AU>/Contents/Info.plist"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SetAUV2Metadata.cmake"
        COMMENT "Patching AUv2 ARA AudioComponents metadata..."
    )
endif()

# ==============================================================================
# VST3-Specific POST_BUILD Commands
# ==============================================================================
# Copy runtime libraries and AI models into the VST3 plugin bundle.
# Windows lays files alongside the .vst3, macOS embeds them in the bundle.
if(TARGET OpenTune_VST3)
    if(WIN32)
        # ONNX Runtime DLL (renamed)
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -f
                "$<TARGET_FILE_DIR:OpenTune_VST3>/onnxruntime.dll"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/onnxruntime_providers_shared.dll"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${ONNXRUNTIME_DLL}"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/${OPENTUNE_ORT_DLL_NAME}"
            COMMENT "Copying ONNX Runtime DLL (renamed) to VST3 plugin..."
        )

        # DirectML DLL
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${DIRECTML_DLL}"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/DirectML.dll"
            COMMENT "Copying DirectML runtime DLL to VST3 plugin..."
        )

        # D3D12 Agility SDK
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:OpenTune_VST3>/D3D12"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${D3D12_CORE_DLL}"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/D3D12/D3D12Core.dll"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${D3D12_SDK_LAYERS_DLL}"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/D3D12/D3D12SDKLayers.dll"
            COMMENT "Copying DirectX Agility runtime to VST3 plugin..."
        )

        # AI Models (alongside the .vst3)
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:OpenTune_VST3>/models"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${HIFIGAN_MODEL_COMMUNITY}"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/models/hifigan.onnx"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FCPE_MODEL}"
                "$<TARGET_FILE_DIR:OpenTune_VST3>/models/fcpe.onnx"
            COMMENT "Copying AI models to VST3 plugin..."
        )

    elseif(APPLE)
        # ONNX Runtime dylib → Contents/Frameworks/
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Frameworks"
            COMMAND ${CMAKE_COMMAND}
                "-DORT_FRAMEWORKS_DIR=$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Frameworks"
                "-DORT_KEEP_FILENAME=libonnxruntime.${OPENTUNE_ONNXRUNTIME_VERSION}.dylib"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CleanStaleOrtDylibs.cmake"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${ONNXRUNTIME_DYLIB}"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Frameworks/"
            COMMENT "Copying ONNX Runtime dylib to VST3 bundle Frameworks (removing stale versions)..."
        )

        # AI Models → Contents/Resources/models/
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/models"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${HIFIGAN_MODEL_COMMUNITY}"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/models/hifigan.onnx"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FCPE_MODEL}"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/models/fcpe.onnx"
            COMMENT "Copying AI models to VST3 bundle Resources..."
        )

        # UserGuide translations → Contents/Resources/docs/
        add_custom_command(TARGET OpenTune_VST3 POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/docs"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide.html"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/docs/UserGuide.html"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_en.html"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/docs/UserGuide_en.html"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_ja.html"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/docs/UserGuide_ja.html"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_ru.html"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/docs/UserGuide_ru.html"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/userguide/UserGuide_es.html"
                "$<TARGET_BUNDLE_DIR:OpenTune_VST3>/Contents/Resources/docs/UserGuide_es.html"
            COMMENT "Copying UserGuide translations to VST3 bundle Resources..."
        )
    endif()
endif()

# ==============================================================================
# Installation
# ==============================================================================
if(NOT OPENTUNE_IOS)
    install(TARGETS OpenTune
        RUNTIME DESTINATION bin
        LIBRARY DESTINATION lib
        ARCHIVE DESTINATION lib
        RESOURCE DESTINATION bin
    )
endif()

# ==============================================================================
# Summary
# ==============================================================================
message(STATUS "")
message(STATUS "========================================")
message(STATUS "OpenTune Build Configuration")
message(STATUS "========================================")
message(STATUS "Version:          ${PROJECT_VERSION}")
message(STATUS "C++ Standard:     ${CMAKE_CXX_STANDARD}")
message(STATUS "Company:          DAYA")
message(STATUS "Manufacturer Code: DAYA")
message(STATUS "Plugin Code:      De77")
message(STATUS "ONNX Runtime:     ${ONNXRUNTIME_ROOT}")
message(STATUS "JUCE Path:        ${OPENTUNE_JUCE_DIR}")
if(OPENTUNE_IOS)
    message(STATUS "Plugin Formats:   Standalone (iOS)")
else()
    message(STATUS "Plugin Formats:   Standalone + VST3")
endif()
message(STATUS "========================================")
message(STATUS "")

# Optional local Control API entry point for Standalone.
option(OPENTUNE_ENABLE_CONTROL_API "Build the local control API (OTCP v2) into OpenTune Standalone" OFF)

# ==============================================================================
# Tests (optional; the state-codec test links JUCE Core only)
# ==============================================================================
option(OPENTUNE_BUILD_TESTS "Build OpenTune tests" OFF)
if(OPENTUNE_IOS AND OPENTUNE_BUILD_TESTS)
    message(FATAL_ERROR "OPENTUNE_BUILD_TESTS links the VST3/ARA target and is not available for iPadOS builds.")
endif()
if(OPENTUNE_BUILD_TESTS)
    enable_testing()
    target_compile_definitions(OpenTune PRIVATE OPENTUNE_LIFECYCLE_TEST_DATA_DIR=1)
    if(OPENTUNE_MACOS)
        target_compile_definitions(OpenTuneAU PRIVATE OPENTUNE_LIFECYCLE_TEST_DATA_DIR=1)
    endif()

    # 测试二进制统一编译选项：与产品目标一致（源文件为 UTF-8，/EHsc 为标准异常模型）。
    if(MSVC)
        add_compile_options(/utf-8 /EHsc)
    endif()

    add_executable(OpenTuneRealtimeSnapshotTests Tests/RealtimeSnapshotTests.cpp)
    target_include_directories(OpenTuneRealtimeSnapshotTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME RealtimeSnapshotTests COMMAND OpenTuneRealtimeSnapshotTests)

    add_executable(OpenTuneBeatLengthTests Tests/BeatLengthTests.cpp)
    target_include_directories(OpenTuneBeatLengthTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME BeatLengthTests COMMAND OpenTuneBeatLengthTests)

    # PlayHeadState header-only contract test (projection publish entry, read boundaries)
    add_executable(OpenTunePlayHeadStateTests
        Tests/PlayHeadStateTests.cpp
        Source/Utils/TimeCoordinate.cpp
    )
    target_include_directories(OpenTunePlayHeadStateTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTunePlayHeadStateTests PRIVATE juce::juce_audio_processors)
    add_test(NAME PlayHeadStateTests COMMAND OpenTunePlayHeadStateTests)

    add_executable(OpenTuneComponentListenerSubscriptionTests
        Tests/ComponentListenerSubscriptionTests.cpp
    )
    target_include_directories(OpenTuneComponentListenerSubscriptionTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneComponentListenerSubscriptionTests PRIVATE
        juce::juce_gui_basics)
    add_test(NAME ComponentListenerSubscriptionTests
        COMMAND OpenTuneComponentListenerSubscriptionTests)

    add_executable(OpenTuneAutoTunePitchShifterTests
        Tests/AutoTunePitchShifterTests.cpp
        Source/DSP/AutoTunePitchShifter.cpp
        Source/DSP/AutoTunePeriodDetector.cpp
    )
    target_include_directories(OpenTuneAutoTunePitchShifterTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME AutoTunePitchShifterTests COMMAND OpenTuneAutoTunePitchShifterTests)

    add_executable(OpenTunePhaseVocoderPitchShifterTests
        Tests/PhaseVocoderPitchShifterTests.cpp
        Source/DSP/PhaseVocoderPitchShifter.cpp
    )
    target_include_directories(OpenTunePhaseVocoderPitchShifterTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTunePhaseVocoderPitchShifterTests PRIVATE
        juce::juce_dsp)
    add_test(NAME PhaseVocoderPitchShifterTests COMMAND OpenTunePhaseVocoderPitchShifterTests)

    add_executable(OpenTuneSilentGapDetectorTests
        Tests/SilentGapDetectorTests.cpp
        Source/Utils/SilentGapDetector.cpp
    )
    target_include_directories(OpenTuneSilentGapDetectorTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneSilentGapDetectorTests PRIVATE juce::juce_dsp)
    add_test(NAME SilentGapDetectorTests COMMAND OpenTuneSilentGapDetectorTests)

    add_executable(OpenTuneNoteGeneratorTests
        Tests/NoteGeneratorTests.cpp
        Source/Utils/NoteGenerator.cpp
        Source/Utils/PitchCurve.cpp
        Source/Utils/TimeCoordinate.cpp
    )
    target_include_directories(OpenTuneNoteGeneratorTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneNoteGeneratorTests PRIVATE juce::juce_core)
    add_test(NAME NoteGeneratorTests COMMAND OpenTuneNoteGeneratorTests)

    add_executable(OpenTuneNotePitchAuditionTests
        Tests/NotePitchAuditionTests.cpp
        Source/Audio/NotePitchAudition.cpp
        Source/DSP/PhaseVocoderPitchShifter.cpp
        Source/DSP/ResamplingManager.cpp
        Source/Utils/NoteAudition.cpp
        Source/Utils/TimeCoordinate.cpp
    )
    target_include_directories(OpenTuneNotePitchAuditionTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/r8brain-free-src-master
    )
    target_link_libraries(OpenTuneNotePitchAuditionTests PRIVATE
        juce::juce_audio_basics juce::juce_dsp juce::juce_events)
    target_compile_definitions(OpenTuneNotePitchAuditionTests PRIVATE
        OPENTUNE_AUDITION_TEST_HOOKS=1)
    add_test(NAME NotePitchAuditionTests COMMAND OpenTuneNotePitchAuditionTests)

    add_executable(OpenTunePianoKeyAuditionTests
        Tests/PianoKeyAuditionTests.cpp
        Source/Utils/PianoKeyAudition.cpp
    )
    target_include_directories(OpenTunePianoKeyAuditionTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTunePianoKeyAuditionTests PRIVATE
        OpenTuneResources
        juce::juce_audio_formats
        juce::juce_audio_basics)
    add_test(NAME PianoKeyAuditionTests COMMAND OpenTunePianoKeyAuditionTests)

    # 真实 include 生产 Note/PitchControlConfig/PitchUtils/AudioEditingScheme 的契约测试（纯标准库）：字段/常量漂移即编译失败
    add_executable(OpenTunePitchParameterContractTests
        Tests/PitchParameterContractTests.cpp
    )
    target_include_directories(OpenTunePitchParameterContractTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME PitchParameterContractTests COMMAND OpenTunePitchParameterContractTests)

    add_executable(OpenTuneSelectedNoteParameterEditTests
        Tests/SelectedNoteParameterEditTests.cpp
    )
    target_include_directories(OpenTuneSelectedNoteParameterEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneSelectedNoteParameterEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME SelectedNoteParameterEditTests COMMAND OpenTuneSelectedNoteParameterEditTests)

    add_executable(OpenTuneSelectedNoteEqEditTests
        Tests/SelectedNoteEqEditTests.cpp
        Source/Utils/SelectedNoteEqEdit.cpp
        Source/Utils/TimeGrid.cpp
        Source/Utils/AppLogger.cpp
    )
    target_include_directories(OpenTuneSelectedNoteEqEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_compile_definitions(OpenTuneSelectedNoteEqEditTests PRIVATE
        JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1 JUCE_USE_CURL=0)
    target_link_libraries(OpenTuneSelectedNoteEqEditTests PRIVATE
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME SelectedNoteEqEditTests COMMAND OpenTuneSelectedNoteEqEditTests)

    add_executable(OpenTuneEqFilterEditOpsTests
        Tests/EqFilterEditOpsTests.cpp
        Source/Utils/EqFilterEditOps.cpp
    )
    target_include_directories(OpenTuneEqFilterEditOpsTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME EqFilterEditOpsTests COMMAND OpenTuneEqFilterEditOpsTests)

    # VolumeEnvelope region-gain planner + undo action tests — pure planner, no plugin runtime
    add_executable(OpenTuneVolumeEnvelopeRegionEditTests
        Tests/VolumeEnvelopeRegionEditTests.cpp
    )
    target_include_directories(OpenTuneVolumeEnvelopeRegionEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneVolumeEnvelopeRegionEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME VolumeEnvelopeRegionEditTests COMMAND OpenTuneVolumeEnvelopeRegionEditTests)

    add_executable(OpenTuneEraserStrokeEditTests
        Tests/EraserStrokeEditTests.cpp
    )
    target_include_directories(OpenTuneEraserStrokeEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneEraserStrokeEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME EraserStrokeEditTests COMMAND OpenTuneEraserStrokeEditTests)

    add_executable(OpenTuneSelectedNoteDeleteEditTests
        Tests/SelectedNoteDeleteEditTests.cpp
    )
    target_include_directories(OpenTuneSelectedNoteDeleteEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneSelectedNoteDeleteEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME SelectedNoteDeleteEditTests COMMAND OpenTuneSelectedNoteDeleteEditTests)

    add_executable(OpenTunePasteTopologyEditTests
        Tests/PasteTopologyEditTests.cpp
    )
    target_include_directories(OpenTunePasteTopologyEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTunePasteTopologyEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME PasteTopologyEditTests COMMAND OpenTunePasteTopologyEditTests)

    add_executable(OpenTuneDrawNoteEditTests
        Tests/DrawNoteEditTests.cpp
    )
    target_include_directories(OpenTuneDrawNoteEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneDrawNoteEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME DrawNoteEditTests COMMAND OpenTuneDrawNoteEditTests)

    add_executable(OpenTuneNoteResizeEditTests
        Tests/NoteResizeEditTests.cpp
        Source/Utils/NoteResizeEdit.cpp
    )
    target_include_directories(OpenTuneNoteResizeEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME NoteResizeEditTests COMMAND OpenTuneNoteResizeEditTests)

    add_executable(OpenTuneTimeGridEditTests
        Tests/TimeGridEditTests.cpp
    )
    target_include_directories(OpenTuneTimeGridEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneTimeGridEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME TimeGridEditTests COMMAND OpenTuneTimeGridEditTests)

    # Scissors topology planner + undo action tests — pure planner, no plugin runtime
    add_executable(OpenTuneScissorsTopologyEditTests
        Tests/ScissorsTopologyEditTests.cpp
    )
    target_include_directories(OpenTuneScissorsTopologyEditTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneScissorsTopologyEditTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME ScissorsTopologyEditTests COMMAND OpenTuneScissorsTopologyEditTests)

    add_executable(OpenTuneManualCorrectionEditTests
        Tests/ManualCorrectionEditTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTuneManualCorrectionEditTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${ONNXRUNTIME_INCLUDE_DIR})
    target_compile_definitions(OpenTuneManualCorrectionEditTests PRIVATE
        JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1 JUCE_USE_CURL=0
        JucePlugin_Build_Standalone=1)
    target_link_libraries(OpenTuneManualCorrectionEditTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_gui_basics
        juce::juce_core
    )
    add_test(NAME ManualCorrectionEditTests COMMAND OpenTuneManualCorrectionEditTests)

    # PitchLaneVisualPolicy tests — pure standard library, no JUCE linkage
    add_executable(OpenTunePitchLaneVisualPolicyTests
        Tests/PitchLaneVisualPolicyTests.cpp
    )
    target_include_directories(OpenTunePitchLaneVisualPolicyTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME PitchLaneVisualPolicyTests COMMAND OpenTunePitchLaneVisualPolicyTests)

    # Spoken note pitch text for screen readers - standard library only
    add_executable(OpenTuneNoteSpeechTests
        Tests/NoteSpeechTests.cpp
    )
    target_include_directories(OpenTuneNoteSpeechTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME NoteSpeechTests COMMAND OpenTuneNoteSpeechTests)

    add_executable(OpenTuneHostTransportTests
        Tests/HostTransportTests.cpp
    )
    target_include_directories(OpenTuneHostTransportTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME HostTransportTests COMMAND OpenTuneHostTransportTests)

    add_executable(OpenTuneViewCapturePlanTests
        Tests/ViewCapturePlanTests.cpp
    )
    target_include_directories(OpenTuneViewCapturePlanTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME ViewCapturePlanTests COMMAND OpenTuneViewCapturePlanTests)

    # Arrangement composite cache keeps independent per-tile, per-layer generations.
    add_executable(OpenTuneTimelineCompositeCacheTests
        Tests/TimelineCompositeCacheTests.cpp
        Source/Standalone/UI/TimelineCompositeCache.cpp
    )
    target_include_directories(OpenTuneTimelineCompositeCacheTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneTimelineCompositeCacheTests PRIVATE
        juce::juce_gui_basics)
    add_test(NAME TimelineCompositeCacheTests COMMAND OpenTuneTimelineCompositeCacheTests)

    # Timeline viewport policy keeps zoom anchors stable under PianoRoll zoom.
    add_executable(OpenTuneTimelineViewportPolicyTests
        Tests/TimelineViewportPolicyTests.cpp
        Source/Standalone/UI/TimelineViewportPolicy.cpp
    )
    target_include_directories(OpenTuneTimelineViewportPolicyTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME TimelineViewportPolicyTests COMMAND OpenTuneTimelineViewportPolicyTests)

    add_executable(OpenTuneMelSpectrogramTests
        Tests/MelSpectrogramTests.cpp
    )
    target_include_directories(OpenTuneMelSpectrogramTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${ara_sdk_overlay}
            ${ARA_SDK_PATH})
    target_link_libraries(OpenTuneMelSpectrogramTests PRIVATE
        OpenTune)
    target_sources(OpenTuneMelSpectrogramTests PRIVATE
        "${ARA_SDK_PATH}/ARA_Library/Dispatch/ARAPlugInDispatch.cpp"
        "${ara_plugin_source}"
        "${ARA_SDK_PATH}/ARA_Library/Utilities/ARAPitchInterpretation.cpp"
        "${ARA_SDK_PATH}/ARA_Library/Utilities/ARAChannelFormat.cpp")
    add_test(NAME MelSpectrogramTests COMMAND OpenTuneMelSpectrogramTests)

    # VST3 processor outer-state codec (OTST v11 / legacy v10/v9 skip) tests.
    # Links juce_core for MemoryBlock / stream I/O.
    add_executable(OpenTuneVst3ProcessorStateCodecTests
        Tests/Vst3ProcessorStateCodecTests.cpp
        Source/Plugin/Vst3ProcessorStateCodec.cpp
    )
    target_include_directories(OpenTuneVst3ProcessorStateCodecTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneVst3ProcessorStateCodecTests PRIVATE juce::juce_core)
    add_test(NAME Vst3ProcessorStateCodecTests COMMAND OpenTuneVst3ProcessorStateCodecTests)

    add_executable(OpenTuneVisibleTrackCountTests
        Tests/VisibleTrackCountTests.cpp
    )
    target_include_directories(OpenTuneVisibleTrackCountTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME VisibleTrackCountTests COMMAND OpenTuneVisibleTrackCountTests)

    # Demo-tour load gate: a not-yet-started open is not a failed open.
    add_executable(OpenTuneDemoTourGateTests
        Tests/DemoTourGateTests.cpp
    )
    target_include_directories(OpenTuneDemoTourGateTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME DemoTourGateTests COMMAND OpenTuneDemoTourGateTests)

    add_executable(OpenTunePianoRollNoteEntryTests
        Tests/PianoRollNoteEntryTests.cpp
    )
    target_include_directories(OpenTunePianoRollNoteEntryTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME PianoRollNoteEntryTests COMMAND OpenTunePianoRollNoteEntryTests)

    # Standalone processor settings codec (OTSS v3 / legacy v2) tests.
    add_executable(OpenTuneStandaloneProcessorStateCodecTests
        Tests/StandaloneProcessorStateCodecTests.cpp
        Source/Plugin/StandaloneProcessorStateCodec.cpp
    )
    target_include_directories(OpenTuneStandaloneProcessorStateCodecTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneStandaloneProcessorStateCodecTests PRIVATE juce::juce_core)
    add_test(NAME StandaloneProcessorStateCodecTests COMMAND OpenTuneStandaloneProcessorStateCodecTests)

    # TransportBar External Edit slot availability (pure layout, links juce_gui_basics only).
    add_executable(OpenTuneTransportBarExternalEditLayoutTests
        Tests/TransportBarExternalEditLayoutTests.cpp
        Source/Standalone/UI/TransportBarComponent.cpp
    )
    target_include_directories(OpenTuneTransportBarExternalEditLayoutTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone)
    target_link_libraries(OpenTuneTransportBarExternalEditLayoutTests PRIVATE
        OpenTuneResources
        juce::juce_gui_basics
        juce::juce_audio_processors
        juce::juce_data_structures
        juce::juce_core)
    add_test(NAME TransportBarExternalEditLayoutTests COMMAND OpenTuneTransportBarExternalEditLayoutTests)

    # UI-07: level meters share one panel tick — verify the meter owns no timer
    # and advance() decay equals the legacy timerCallback.
    add_executable(OpenTuneLevelMeterTickTests
        Tests/LevelMeterTickTests.cpp
    )
    target_include_directories(OpenTuneLevelMeterTickTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone)
    target_link_libraries(OpenTuneLevelMeterTickTests PRIVATE
        OpenTuneResources
        juce::juce_gui_basics
        juce::juce_audio_processors
        juce::juce_data_structures
        juce::juce_graphics
        juce::juce_events
        juce::juce_core)
    add_test(NAME LevelMeterTickTests COMMAND OpenTuneLevelMeterTickTests)

    # External edit session file contract: Pending / Ok / CorruptCurve detection.
    add_executable(OpenTuneExternalEditSessionTests
        Tests/ExternalEditSessionTests.cpp
        Source/Utils/ExternalEditSession.cpp
        Source/Utils/PitchCurve.cpp
        Source/Utils/AutomationLane.cpp
        Source/Utils/TimeGrid.cpp
        Source/Utils/AppLogger.cpp
    )
    target_include_directories(OpenTuneExternalEditSessionTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneExternalEditSessionTests PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_core
        juce::juce_events
    )
    add_test(NAME ExternalEditSessionTests COMMAND OpenTuneExternalEditSessionTests)
    # 会话夹具经 JUCE tempDirectory（GetTempPath → TEMP/TMP）落盘。与 render 合同
    # 套件的 ot-test-data 注入同一机制：把临时根收敛到本套件自有的构建树目录，
    # 不依赖系统临时目录对 freshly-built 测试进程的写权限。
    set_tests_properties(ExternalEditSessionTests PROPERTIES
        ENVIRONMENT "TEMP=${CMAKE_CURRENT_BINARY_DIR}/ot-test-data/ExternalEditSessionTests;TMP=${CMAKE_CURRENT_BINARY_DIR}/ot-test-data/ExternalEditSessionTests")

    # Shared VST3 editor size preference survives stale per-instance preference saves.
    add_executable(OpenTuneAppPreferencesEditorSizeTests
        Tests/AppPreferencesEditorSizeTests.cpp
    )
    target_include_directories(OpenTuneAppPreferencesEditorSizeTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneAppPreferencesEditorSizeTests PRIVATE
        OpenTune
        OpenTuneResources
        juce::juce_core)
    add_test(NAME AppPreferencesEditorSizeTests COMMAND OpenTuneAppPreferencesEditorSizeTests)

    # Product-level preference apply: the message-thread operation shared by UI and Control jobs.
    add_executable(OpenTunePreferenceApplyOperationTests
        Tests/PreferenceApplyOperationTests.cpp
    )
    target_include_directories(OpenTunePreferenceApplyOperationTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTunePreferenceApplyOperationTests PRIVATE
        OpenTune
        OpenTuneResources
        juce::juce_core)
    add_test(NAME PreferenceApplyOperationTests COMMAND OpenTunePreferenceApplyOperationTests)

    # GPU inference failure prompt policy: retry only after a live runtime switch.
    add_executable(OpenTuneGpuInferenceFailurePromptTests
        Tests/GpuInferenceFailurePromptTests.cpp
    )
    target_include_directories(OpenTuneGpuInferenceFailurePromptTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneGpuInferenceFailurePromptTests PRIVATE
        OpenTune
        OpenTuneResources
        juce::juce_gui_basics)
    add_test(NAME GpuInferenceFailurePromptTests COMMAND OpenTuneGpuInferenceFailurePromptTests)

    # Product-level project operation: the prepare/worker/commit/admission lifecycle shared by the editor
    # and the Control API's project jobs.
    add_executable(OpenTuneProjectOperationTests
        Tests/ProjectOperationTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTuneProjectOperationTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
            ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTuneProjectOperationTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_core)
    target_compile_definitions(OpenTuneProjectOperationTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME ProjectOperationTests COMMAND OpenTuneProjectOperationTests)

    # Regression: a structurally valid CAPz archive may contain zero segments.
    add_executable(OpenTuneCapturePersistenceTests
        Tests/CapturePersistenceTests.cpp
    )
    target_include_directories(OpenTuneCapturePersistenceTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneCapturePersistenceTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME CapturePersistenceTests COMMAND OpenTuneCapturePersistenceTests)

    # CaptureSession span-budget exhaustion + scan-coverage lifecycle tests.
    add_executable(OpenTuneCaptureSessionSpanBudgetTests
        Tests/CaptureSessionSpanBudgetTests.cpp
    )
    target_include_directories(OpenTuneCaptureSessionSpanBudgetTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneCaptureSessionSpanBudgetTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME CaptureSessionSpanBudgetTests COMMAND OpenTuneCaptureSessionSpanBudgetTests)

    add_executable(OpenTuneContentSnapshotProjectionTests
        Tests/ContentSnapshotProjectionTests.cpp
        Source/Content/StandaloneClipContent.cpp
    )
    target_include_directories(OpenTuneContentSnapshotProjectionTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneContentSnapshotProjectionTests PRIVATE
        OpenTune
        juce::juce_audio_basics
        juce::juce_core
    )
    add_test(NAME ContentSnapshotProjectionTests COMMAND OpenTuneContentSnapshotProjectionTests)

    add_executable(OpenTuneNoteIndexTests
        Tests/NoteIndexTests.cpp
        Source/Content/NoteIndex.cpp
    )
    target_include_directories(OpenTuneNoteIndexTests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    add_test(NAME NoteIndexTests COMMAND OpenTuneNoteIndexTests)

    add_executable(OpenTuneStandaloneArrangementMoveTests
        Tests/StandaloneArrangementMoveTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTuneStandaloneArrangementMoveTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
            ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTuneStandaloneArrangementMoveTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_core
    )
    target_compile_definitions(OpenTuneStandaloneArrangementMoveTests PRIVATE
        JucePlugin_Build_Standalone=1)
    add_test(NAME StandaloneArrangementMoveTests COMMAND OpenTuneStandaloneArrangementMoveTests)

    add_executable(OpenTunePlayFromLastStartTests
        Tests/PlayFromLastStartTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTunePlayFromLastStartTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
            ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTunePlayFromLastStartTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_gui_basics)
    target_compile_definitions(OpenTunePlayFromLastStartTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME PlayFromLastStartTests COMMAND OpenTunePlayFromLastStartTests)

    add_executable(OpenTuneProcessorStaticNotifyTests
        Tests/ProcessorStaticNotifyTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTuneProcessorStaticNotifyTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
            ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTuneProcessorStaticNotifyTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_events
        juce::juce_audio_basics
        juce::juce_gui_basics)
    target_compile_definitions(OpenTuneProcessorStaticNotifyTests PRIVATE
        JucePlugin_Build_Standalone=1
        JUCE_MODAL_LOOPS_PERMITTED=1)
    add_test(NAME ProcessorStaticNotifyTests COMMAND OpenTuneProcessorStaticNotifyTests)

    add_executable(OpenTuneArrangementPlayheadCommitTests
        Tests/ArrangementPlayheadCommitTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTuneArrangementPlayheadCommitTests
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
            ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTuneArrangementPlayheadCommitTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_gui_basics)
    target_compile_definitions(OpenTuneArrangementPlayheadCommitTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME ArrangementPlayheadCommitTests COMMAND OpenTuneArrangementPlayheadCommitTests)

    add_executable(OpenTunePianoRollZoomRenderTests
        Tests/PianoRollZoomRenderTests.cpp
        Tests/HeadlessEditorFactory.cpp
    )
    target_include_directories(OpenTunePianoRollZoomRenderTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
        ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTunePianoRollZoomRenderTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_gui_basics)
    target_compile_definitions(OpenTunePianoRollZoomRenderTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME PianoRollZoomRenderTests COMMAND OpenTunePianoRollZoomRenderTests)

    add_executable(OpenTunePianoRollLineAnchorInteractionTests
        Tests/PianoRollLineAnchorInteractionTests.cpp
    )
    target_include_directories(OpenTunePianoRollLineAnchorInteractionTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone
        ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(OpenTunePianoRollLineAnchorInteractionTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_gui_basics)
    target_compile_definitions(OpenTunePianoRollLineAnchorInteractionTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME PianoRollLineAnchorInteractionTests COMMAND OpenTunePianoRollLineAnchorInteractionTests)

    add_executable(OpenTuneF0VisualCacheTests
        Tests/F0VisualCacheTests.cpp
    )
    target_include_directories(OpenTuneF0VisualCacheTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone)
    target_link_libraries(OpenTuneF0VisualCacheTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_audio_basics
        juce::juce_core
        juce::juce_gui_basics)
    target_compile_definitions(OpenTuneF0VisualCacheTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME F0VisualCacheTests COMMAND OpenTuneF0VisualCacheTests)

    add_executable(OpenTuneWaveformRangePeakTests
        Tests/WaveformRangePeakTests.cpp
        Source/Standalone/UI/WaveformMipmap.cpp
        Source/Utils/TimeCoordinate.cpp
    )
    target_include_directories(OpenTuneWaveformRangePeakTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneWaveformRangePeakTests PRIVATE juce::juce_audio_basics)
    add_test(NAME WaveformRangePeakTests COMMAND OpenTuneWaveformRangePeakTests)

    # Note gesture W/N derivation (keyboard/double-click vs drag empty-write rules).
    add_executable(OpenTuneNoteGestureRangesTests
        Tests/NoteGestureRangesTests.cpp
    )
    target_include_directories(OpenTuneNoteGestureRangesTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone)
    target_link_libraries(OpenTuneNoteGestureRangesTests PRIVATE
        juce::juce_core)
    add_test(NAME NoteGestureRangesTests COMMAND OpenTuneNoteGestureRangesTests)

    # CT5 timeout race: late message-thread callback vs deadline worker (old reference in Tests).
    add_executable(OpenTuneControlTimeoutRaceTests
        Tests/ControlTimeoutRaceTests.cpp
        Source/Control/ControlMessageThread.cpp
    )
    target_include_directories(OpenTuneControlTimeoutRaceTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_link_libraries(OpenTuneControlTimeoutRaceTests PRIVATE
        juce::juce_events
        juce::juce_core)
    add_test(NAME ControlTimeoutRaceTests COMMAND OpenTuneControlTimeoutRaceTests)

    # UI-07: panel level timer starts/stops from real showing state (parent hide / minimise).
    add_executable(OpenTuneTrackPanelLevelTimerTests
        Tests/TrackPanelLevelTimerTests.cpp
    )
    target_include_directories(OpenTuneTrackPanelLevelTimerTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_CURRENT_SOURCE_DIR}/Source/Standalone)
    target_link_libraries(OpenTuneTrackPanelLevelTimerTests PRIVATE
        OpenTuneStandalone
        OpenTuneResources
        juce::juce_gui_basics
        juce::juce_audio_basics)
    target_compile_definitions(OpenTuneTrackPanelLevelTimerTests PRIVATE JucePlugin_Build_Standalone=1)
    add_test(NAME TrackPanelLevelTimerTests COMMAND OpenTuneTrackPanelLevelTimerTests)

    # 测试运行时 DLL 落地：两个 render 契约测试共用同一个输出目录，推理运行时由
    # 这一条自定义命令产出，构建图里只有唯一生产者，并行构建下不会两条 POST_BUILD
    # 同时写同一个 DLL。
    if(WIN32)
        set(OPENTUNE_TEST_RUNTIME_DIR "${CMAKE_CURRENT_BINARY_DIR}")
        add_custom_command(
            OUTPUT
                "${OPENTUNE_TEST_RUNTIME_DIR}/${OPENTUNE_ORT_DLL_NAME}"
                "${OPENTUNE_TEST_RUNTIME_DIR}/DirectML.dll"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ONNXRUNTIME_DLL}"
                "${OPENTUNE_TEST_RUNTIME_DIR}/${OPENTUNE_ORT_DLL_NAME}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${DIRECTML_DLL}"
                "${OPENTUNE_TEST_RUNTIME_DIR}/DirectML.dll"
            DEPENDS "${ONNXRUNTIME_DLL}" "${DIRECTML_DLL}"
            COMMENT "Copying Windows test inference runtimes (ORT / DirectML)"
            VERBATIM)
        add_custom_target(OpenTuneTestRuntimes ALL
            DEPENDS
                "${OPENTUNE_TEST_RUNTIME_DIR}/${OPENTUNE_ORT_DLL_NAME}"
                "${OPENTUNE_TEST_RUNTIME_DIR}/DirectML.dll")
    endif()

    # Render/ARA contract tests use the production objects and their real worker
    # threads.  They intentionally link the application target instead of
    # providing test doubles for the render backends.
    foreach(render_contract IN ITEMS
            RenderRuntimeLifecycleTests
            ARALifecycleContractTests)
        add_executable(${render_contract} Tests/${render_contract}.cpp)
        target_include_directories(${render_contract} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Source
            ${ONNXRUNTIME_INCLUDE_DIR}
            ${ONNXRUNTIME_DML_GENERATED_INCLUDE_DIR}
            ${ara_sdk_overlay}
            ${ARA_SDK_PATH})
        target_link_libraries(${render_contract} PRIVATE
            OpenTune
            juce::juce_audio_basics
            juce::juce_core
            juce::juce_events)
        add_test(NAME ${render_contract} COMMAND ${render_contract})
        set_tests_properties(${render_contract} PROPERTIES
            TIMEOUT 4
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            ENVIRONMENT "OPENTUNE_DATA_DIR=${CMAKE_CURRENT_BINARY_DIR}/ot-test-data/${render_contract};OPENTUNE_LIFECYCLE_TRACE_DIR=${CMAKE_CURRENT_BINARY_DIR}/lifecycle-traces")
        if(WIN32)
            add_dependencies(${render_contract} OpenTuneTestRuntimes)
        endif()
    endforeach()

    # Three watchdog-guarded child scenarios run sequentially (3 s each).
    set_tests_properties(ARALifecycleContractTests PROPERTIES TIMEOUT 15)

    # Linking the production SharedCode into the runtime lifecycle tests pulls
    # the JUCE ARA model object implementations.  Keep the SDK plug-in side
    # dispatch test-only, just as for the dedicated ARA host harness.
    target_compile_definitions(RenderRuntimeLifecycleTests PRIVATE OPENTUNE_RENDER_COMMIT_TEST_HOOKS=1)
    target_sources(RenderRuntimeLifecycleTests PRIVATE
        Source/Runtime/ProcessRenderRuntime.cpp
        Source/Inference/RenderCache.cpp
        "${ARA_SDK_PATH}/ARA_Library/Dispatch/ARAPlugInDispatch.cpp"
        "${ara_plugin_source}"
        "${ARA_SDK_PATH}/ARA_Library/Utilities/ARAPitchInterpretation.cpp"
        "${ARA_SDK_PATH}/ARA_Library/Utilities/ARAChannelFormat.cpp")

    # Real SDK host/plugin-dispatch lifecycle harness.  This is deliberately a
    # test-only link; the shipping targets do not enable JUCE_PLUGINHOST_ARA or
    # JUCE_PLUGINHOST_VST3.
    target_sources(ARALifecycleContractTests PRIVATE
        Tests/HeadlessEditorFactory.cpp
        Tests/ArchiveLegacyXmlFixture.cpp
        Tests/ExternalEditReturnNotifyTests.cpp
        "${ARA_SDK_PATH}/ARA_Library/Dispatch/ARAHostDispatch.cpp"
        "${ARA_SDK_PATH}/ARA_Library/Dispatch/ARAPlugInDispatch.cpp"
        "${ara_plugin_source}"
        "${ARA_SDK_PATH}/ARA_Library/Utilities/ARAPitchInterpretation.cpp"
        "${ARA_SDK_PATH}/ARA_Library/Utilities/ARAChannelFormat.cpp"
    )
    target_include_directories(ARALifecycleContractTests PRIVATE
        "${ARA_SDK_PATH}/ARA_Library"
        "${ARA_SDK_PATH}/ARA_API"
    )
    target_link_libraries(ARALifecycleContractTests PRIVATE OpenTuneResources)

    if(OPENTUNE_ENABLE_CONTROL_API)
        foreach(control_test IN ITEMS
                ControlDispatchTests
                ControlJobSkeletonTests
                ControlProjectJobTests
                ControlMethodRegistryTests
                ContentEditOpsTests
                ContentReadOpsTests
                ControlServerNetworkTests)
            add_executable(OpenTune${control_test}
                Tests/${control_test}.cpp
                Tests/HeadlessEditorFactory.cpp)
            target_include_directories(OpenTune${control_test} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/Source
                ${ONNXRUNTIME_INCLUDE_DIR})
            target_compile_definitions(OpenTune${control_test} PRIVATE
                JUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1 JUCE_USE_CURL=0
                JucePlugin_Build_Standalone=1)
            target_link_libraries(OpenTune${control_test} PRIVATE
                OpenTuneStandalone
                OpenTuneResources
                juce::juce_audio_basics
                juce::juce_gui_basics
                juce::juce_core
                juce::juce_events)
            add_test(NAME ${control_test} COMMAND OpenTune${control_test})
            set_tests_properties(${control_test} PROPERTIES TIMEOUT 60)
        endforeach()
    endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/OpenTuneControl.cmake")
