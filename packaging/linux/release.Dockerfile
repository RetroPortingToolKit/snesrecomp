# Linux release build image for any engine and game. Ubuntu 22.04 (glibc 2.35)
# sets the oldest system that a release starts on. Nothing here belongs to one
# engine: what an engine needs beyond the defaults is a build argument.
# tools/linux_container.py builds and runs it; by hand:
#
#   docker build -t release - < release.Dockerfile
#   docker build -t release --build-arg RUST=1.97.1 --build-arg "EXTRA_PACKAGES=libgtk-3-dev" - < release.Dockerfile
ARG BASE=ubuntu:22.04@sha256:f8094bc50f643efc04935a4bc01e4050c7e117cfaefc6653c8215aa876f7762f
FROM ${BASE}

ENV DEBIAN_FRONTEND=noninteractive

# Tools, then the display, sound and controller backends that SDL loads at run
# time: an SDL built without their headers lacks them without an error.
ARG GCC=12
ARG PACKAGES="autoconf automake binutils bzip2 ca-certificates ccache curl file git libtool make nasm ninja-build \
    patchelf pkg-config python3 unzip xz-utils zip \
    libasound2-dev libdbus-1-dev libdecor-0-dev libdrm-dev libegl-dev libfribidi-dev libgbm-dev libgl1-mesa-dev \
    libgles-dev libibus-1.0-dev libjack-dev libpipewire-0.3-dev libpulse-dev libsndio-dev libthai-dev libudev-dev libusb-1.0-0-dev \
    libvulkan-dev libwayland-dev libx11-dev libxcursor-dev libxext-dev libxfixes-dev libxi-dev libxkbcommon-dev \
    libxrandr-dev libxrender-dev libxss-dev libxtst-dev wayland-protocols"
RUN apt-get update && apt-get install -y --no-install-recommends "g++-$GCC" "gcc-$GCC" $PACKAGES \
  && rm -rf /var/lib/apt/lists/* \
  && for tool in gcc g++; do ln -s "/usr/bin/$tool-$GCC" "/usr/local/bin/$tool"; done \
  && ln -s gcc /usr/local/bin/cc && ln -s g++ /usr/local/bin/c++

# A current Python that needs no newer glibc, and CMake.
ARG PYTHON_URL=https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.12.16%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz
ARG PYTHON_SHA256=482ab7e324d42b0701f9ae88a8a86e9591b84a9a89d69e91d760796474609aad
ARG CMAKE=3.31.6
RUN curl -fsSL "$PYTHON_URL" -o /tmp/python.tar.gz \
  && echo "$PYTHON_SHA256  /tmp/python.tar.gz" | sha256sum -c - \
  && tar -xzf /tmp/python.tar.gz -C /opt && rm /tmp/python.tar.gz \
  && ln -s /opt/python/bin/python3 /usr/local/bin/python3 \
  && /opt/python/bin/python3 -m pip install --no-cache-dir --only-binary :all: "cmake==$CMAKE" \
  && ln -s /opt/python/bin/cmake /opt/python/bin/ctest /usr/local/bin/

# SDL2 and SDL3, shared and static. Ubuntu 22.04 has only SDL 2.0.20. They are
# in /opt/sdl, where nothing looks by itself: an engine that builds its own SDL
# keeps doing so, and another one asks with -DCMAKE_PREFIX_PATH=/opt/sdl or
# PKG_CONFIG_PATH=/opt/sdl/lib/pkgconfig. An empty version leaves one out.
ARG SDL2=2.32.10
ARG SDL2_SHA256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
ARG SDL3=3.4.14
ARG SDL3_SHA256=30d4aa2b3037718142b32dffd4e72f917ebb6cc5227150e7bb9c45efb2153aeb
RUN set -e; build() { \
      [ -n "$2" ] || return 0; \
      curl -fsSL "https://github.com/libsdl-org/SDL/releases/download/release-$2/$1-$2.tar.gz" -o /tmp/sdl.tar.gz; \
      echo "$3  /tmp/sdl.tar.gz" | sha256sum -c -; mkdir /tmp/sdl; tar -xzf /tmp/sdl.tar.gz -C /tmp/sdl --strip-components 1; \
      cmake -S /tmp/sdl -B /tmp/sdl/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/sdl \
        -DCMAKE_INSTALL_LIBDIR=lib -DSDL_SHARED=ON -DSDL_STATIC=ON -DSDL_STATIC_PIC=ON -DSDL_TESTS=OFF; \
      cmake --build /tmp/sdl/build; cmake --install /tmp/sdl/build; rm -rf /tmp/sdl /tmp/sdl.tar.gz; }; \
    build SDL2 "$SDL2" "$SDL2_SHA256"; build SDL3 "$SDL3" "$SDL3_SHA256"

# Rust toolchains, such as "1.97.1": the first one is the default. Empty: none.
ARG RUST=
ENV RUSTUP_HOME=/opt/rustup PATH=/opt/cargo/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
RUN set -e; [ -n "$RUST" ] || exit 0; export CARGO_HOME=/opt/cargo; \
    curl -fsSL https://static.rust-lang.org/rustup/archive/1.28.2/x86_64-unknown-linux-gnu/rustup-init -o /tmp/rustup-init; \
    echo "20a06e644b0d9bd2fbdbfd52d42540bdde820ea7df86e92e533c073da0cdd43c  /tmp/rustup-init" | sha256sum -c -; \
    chmod +x /tmp/rustup-init; /tmp/rustup-init -y --no-modify-path --profile minimal --default-toolchain none; rm /tmp/rustup-init; \
    for version in $RUST; do rustup toolchain install "$version" --profile minimal -c clippy -c rustfmt; done; \
    rustup default "${RUST%% *}"; chmod -R a+rX /opt/rustup /opt/cargo

# What one engine or game links or runs besides. Last, so that images share the rest.
ARG EXTRA_PACKAGES=
RUN [ -z "$EXTRA_PACKAGES" ] || { apt-get update && apt-get install -y --no-install-recommends $EXTRA_PACKAGES \
  && rm -rf /var/lib/apt/lists/*; }

# A tool that is missing or the wrong one fails here, not in a build.
RUN set -e; [ "$(cc -dumpversion)" = "$GCC" ]; [ "$(c++ -dumpversion)" = "$GCC" ]; cmake --version; ninja --version; \
    python3 -c "import sys; assert sys.version_info >= (3, 12)"; [ -z "$RUST" ] || cargo --version; \
    export PKG_CONFIG_PATH=/opt/sdl/lib/pkgconfig; \
    [ -z "$SDL2" ] || pkg-config --exact-version "$SDL2" sdl2; [ -z "$SDL3" ] || pkg-config --exact-version "$SDL3" sdl3

WORKDIR /work
