cmake_minimum_required(VERSION 3.10)
project(AetherClient)

# Set C++ standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

# Define paths
set(FFMPEG_DIR "$ENV{HOME}/ffmpeg_build")
set(OpenCV_DIR "$ENV{HOME}/opencv_build/lib/cmake/opencv4")
set(CUDA_DIR "$ENV{HOME}/cuda")
set(HPC_SDK_DIR "$ENV{HOME}/nvidia/hpc_sdk")

# Include directories
include_directories(${FFMPEG_DIR}/include ${CUDA_DIR}/include ${HPC_SDK_DIR}/Linux_x86_64/23.7/cuda/include)
include_directories(${OpenCV_INCLUDE_DIRS})

# Link directories
link_directories(${FFMPEG_DIR}/lib ${CUDA_DIR}/lib64 ${HPC_SDK_DIR}/Linux_x86_64/23.7/cuda/lib64)

# Find packages
find_package(CUDA REQUIRED)
find_package(OpenCV REQUIRED)

# Source files
set(SOURCE_FILES
    main.cpp
    resource_monitor.cpp
)

# Create executable
add_executable(AetherClient ${SOURCE_FILES})

# Link libraries
target_link_libraries(AetherClient
    -lnvidia-ml
    -lavcodec -lavformat -lavutil -lswscale
    ${CUDA_LIBRARIES}
)
target_link_libraries(AetherClient 
    ${OpenCV_LIBS}
)

# Print debug info
message(STATUS "FFmpeg Directory: ${FFMPEG_DIR}")
message(STATUS "CUDA Directory: ${CUDA_DIR}")
message(STATUS "HPC SDK Directory: ${HPC_SDK_DIR}")
