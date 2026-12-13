cmake_minimum_required(VERSION 3.16)
project(AetherClient CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

option(AETHER_WITH_OPENCV "Show the received stream in an OpenCV window" ON)
option(AETHER_WITH_NVML "Report GPU usage via NVML (NVIDIA driver)" ON)

# FFmpeg via pkg-config. build_libs.sh installs into $HOME, so look there too.
list(APPEND CMAKE_PREFIX_PATH "$ENV{HOME}" "$ENV{HOME}/ffmpeg_build")
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavformat libavutil libswscale)

add_executable(AetherClient main.cpp resource_monitor.cpp)
target_link_libraries(AetherClient PRIVATE PkgConfig::FFMPEG)

if(AETHER_WITH_OPENCV)
  # build_libs.sh puts OpenCV's CMake config here.
  list(APPEND CMAKE_PREFIX_PATH "$ENV{HOME}/opencv_build")
  find_package(OpenCV QUIET COMPONENTS core imgproc highgui)
  if(OpenCV_FOUND)
    target_compile_definitions(AetherClient PRIVATE AETHER_WITH_OPENCV)
    target_include_directories(AetherClient PRIVATE ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(AetherClient PRIVATE ${OpenCV_LIBS})
    message(STATUS "Aether: OpenCV ${OpenCV_VERSION} found, client can display video")
  else()
    message(STATUS "Aether: OpenCV not found, client will run headless")
  endif()
endif()

if(AETHER_WITH_NVML)
  # NVML ships with the NVIDIA driver (library) and the CUDA toolkit (header).
  find_package(CUDAToolkit QUIET)
  find_path(NVML_INCLUDE_DIR nvml.h HINTS ${CUDAToolkit_INCLUDE_DIRS} $ENV{CUDA_HOME}/include $ENV{HOME}/cuda/include)
  find_library(NVML_LIBRARY nvidia-ml HINTS ${CUDAToolkit_LIBRARY_DIR} ${CUDAToolkit_LIBRARY_DIR}/stubs $ENV{CUDA_HOME}/lib64/stubs)
  if(NVML_INCLUDE_DIR AND NVML_LIBRARY)
    target_compile_definitions(AetherClient PRIVATE AETHER_WITH_NVML)
    target_include_directories(AetherClient PRIVATE ${NVML_INCLUDE_DIR})
    target_link_libraries(AetherClient PRIVATE ${NVML_LIBRARY})
    message(STATUS "Aether: NVML found, GPU usage enabled")
  else()
    message(STATUS "Aether: NVML not found, GPU usage will read 0%")
  endif()
endif()
