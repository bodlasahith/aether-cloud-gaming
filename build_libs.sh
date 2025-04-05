#!/bin/bash

# Set the installation directory
INSTALL_DIR=$HOME
mkdir -p $INSTALL_DIR

# Number of parallel jobs for make
JOBS=$(nproc)

# Function to download, build, and install NASM
build_nasm() {
    echo "Building NASM..."
    cd $HOME
    wget https://www.nasm.us/pub/nasm/releasebuilds/2.16.01/nasm-2.16.01.tar.gz
    tar -xvzf nasm-2.16.01.tar.gz
    cd nasm-2.16.01
    ./configure --prefix=$INSTALL_DIR
    make -j$JOBS
    make install
    export PATH=$INSTALL_DIR/bin:$PATH
    echo "NASM installed in $INSTALL_DIR"
}

# Function to download, build, and install FFmpeg
build_ffmpeg() {
    echo "Building FFmpeg..."
    cd $HOME
    git clone https://git.ffmpeg.org/ffmpeg.git ffmpeg
    cd ffmpeg
    ./configure --prefix=$INSTALL_DIR \
                --pkg-config-flags="--static" \
                --extra-cflags="-I$INSTALL_DIR/include" \
                --extra-ldflags="-L$INSTALL_DIR/lib" \
                --extra-libs="-lpthread -lm" \
                --enable-gpl \
                --enable-libx264 \
                --enable-shared
    make -j$JOBS
    make install
    echo "FFmpeg installed in $INSTALL_DIR"
}

# Function to download, build, and install OpenCV
build_opencv() {
    echo "Building OpenCV..."
    cd $HOME
    wget -O opencv.zip https://github.com/opencv/opencv/archive/refs/heads/4.x.zip
    unzip opencv.zip
    mv opencv-4.x opencv
    cd opencv
    mkdir build && cd build
    cmake -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_INSTALL_PREFIX=$INSTALL_DIR \
          -DBUILD_SHARED_LIBS=ON \
          -DBUILD_EXAMPLES=OFF \
          -DBUILD_TESTS=OFF \
          -DBUILD_DOCS=OFF \
          -DWITH_FFMPEG=ON \
          -DWITH_OPENGL=ON \
          ..
    make -j$JOBS
    make install
    echo "OpenCV installed in $INSTALL_DIR"
}

# Function to set up NVIDIA HPC SDK (if applicable)
setup_nvidia_sdk() {
    echo "Setting up NVIDIA HPC SDK..."
    # Assuming NVIDIA HPC SDK is already downloaded and extracted
    NVIDIA_SDK_DIR=$HOME/nvidia/hpc_sdk
    if [ -d "$NVIDIA_SDK_DIR" ]; then
        export PATH=$NVIDIA_SDK_DIR/Linux_x86_64/23.7/compilers/bin:$PATH
        export LD_LIBRARY_PATH=$NVIDIA_SDK_DIR/Linux_x86_64/23.7/compilers/lib:$LD_LIBRARY_PATH
        echo "NVIDIA HPC SDK environment variables set."
    else
        echo "NVIDIA HPC SDK directory not found. Please download and extract it to $HOME/nvidia/hpc_sdk."
    fi
}

# Build all libraries
build_nasm
build_ffmpeg
build_opencv
setup_nvidia_sdk

# Update environment variables
echo "Updating environment variables..."
echo "export PATH=$INSTALL_DIR/bin:\$PATH" >> $HOME/.bashrc
echo "export LD_LIBRARY_PATH=$INSTALL_DIR/lib:\$LD_LIBRARY_PATH" >> $HOME/.bashrc
source $HOME/.bashrc

echo "All libraries have been built and installed in $INSTALL_DIR."