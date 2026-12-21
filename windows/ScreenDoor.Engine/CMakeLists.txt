cmake_minimum_required(VERSION 3.24)
project(ScreenDoorEngine VERSION 1.4.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(DEFINED ENV{NUGET_PACKAGES})
    set(DEFAULT_NUGET_DIR "$ENV{NUGET_PACKAGES}")
else()
    set(DEFAULT_NUGET_DIR "$ENV{USERPROFILE}/.nuget/packages")
endif()
file(TO_CMAKE_PATH "${DEFAULT_NUGET_DIR}" DEFAULT_NUGET_DIR)
set(SD_PACKAGES_DIR "${DEFAULT_NUGET_DIR}" CACHE PATH "NuGet packages root")

# Locate restored Microsoft.ML.OnnxRuntime.DirectML and Microsoft.AI.DirectML NuGet packages
file(GLOB ORT_DML_DIRS "${SD_PACKAGES_DIR}/microsoft.ml.onnxruntime.directml/*")
file(GLOB DML_DIRS     "${SD_PACKAGES_DIR}/microsoft.ai.directml/*")

list(SORT ORT_DML_DIRS ORDER DESCENDING)
list(SORT DML_DIRS ORDER DESCENDING)

if(NOT ORT_DML_DIRS)
    message(FATAL_ERROR "Microsoft.ML.OnnxRuntime.DirectML not found in ${SD_PACKAGES_DIR}. Run: dotnet restore ScreenDoor.Engine/NativeDeps.csproj")
endif()
if(NOT DML_DIRS)
    message(FATAL_ERROR "Microsoft.AI.DirectML not found in ${SD_PACKAGES_DIR}. Run: dotnet restore ScreenDoor.Engine/NativeDeps.csproj")
endif()

list(GET ORT_DML_DIRS 0 ORT_ROOT)
list(GET DML_DIRS 0 DML_ROOT)

message(STATUS "Using ONNX Runtime DirectML: ${ORT_ROOT}")
message(STATUS "Using DirectML:              ${DML_ROOT}")

add_library(ScreenDoor.Engine SHARED
    include/ScreenDoorEngine.h
    src/Common.h
    src/RifeInterpolator.h
    src/RifeInterpolator.cpp
    src/D3D12Renderer.h
    src/D3D12Renderer.cpp
    src/VideoCaptureEngine.h
    src/VideoCaptureEngine.cpp
    src/AudioPassthroughEngine.h
    src/AudioPassthroughEngine.cpp
    src/TestPatternGenerator.h
    src/TestPatternGenerator.cpp
    src/EngineController.h
    src/EngineController.cpp
    src/EngineExports.cpp
)

target_compile_definitions(ScreenDoor.Engine PRIVATE
    SCREENDOOR_ENGINE_EXPORTS
    UNICODE
    _UNICODE
)

target_include_directories(ScreenDoor.Engine
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${ORT_ROOT}/build/native/include"
        "${DML_ROOT}/include"
)

target_link_libraries(ScreenDoor.Engine PRIVATE
    d3d12.lib
    dxgi.lib
    d3dcompiler.lib
    dxguid.lib
    mf.lib
    mfplat.lib
    mfreadwrite.lib
    mfuuid.lib
    ole32.lib
    setupapi.lib
    avrt.lib
    winmm.lib
    "${ORT_ROOT}/runtimes/win-x64/native/onnxruntime.lib"
    "${DML_ROOT}/bin/x64-win/DirectML.lib"
)

# Copy native runtime DLLs & HLSL shaders beside ScreenDoor.Engine.dll
add_custom_command(TARGET ScreenDoor.Engine POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${ORT_ROOT}/runtimes/win-x64/native/onnxruntime.dll"
        "$<TARGET_FILE_DIR:ScreenDoor.Engine>/onnxruntime.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${DML_ROOT}/bin/x64-win/DirectML.dll"
        "$<TARGET_FILE_DIR:ScreenDoor.Engine>/DirectML.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders"
        "$<TARGET_FILE_DIR:ScreenDoor.Engine>/shaders"
)

# Optional standalone headless CLI benchmark runner for fast GPU/DirectML verification
add_executable(ScreenDoor.SelfTest
    src/SelfTestMain.cpp
)
target_include_directories(ScreenDoor.SelfTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(ScreenDoor.SelfTest PRIVATE ScreenDoor.Engine)
