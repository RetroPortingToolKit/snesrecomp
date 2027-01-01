# Linux release build image. Ubuntu 22.04 (glibc 2.35) sets the oldest system
# that a release starts on. tools/linux_container.py builds and runs it; by hand,
# with the engine root as context:
#
#   docker build -t snesrecomp-linux-release:ubuntu22.04 -f packaging/linux/release.Dockerfile .
FROM ubuntu:22.04@sha256:f8094bc50f643efc04935a4bc01e4050c7e117cfaefc6653c8215aa876f7762f

ENV DEBIAN_FRONTEND=noninteractive

# First the tools, then what the titles link, then the display, sound and
# controller backends that the packager requires of the pinned SDL3.
RUN apt-get update && apt-get install -y --no-install-recommends \
    binutils ca-certificates ccache curl file g++-12 gcc-12 git imagemagick \
    make ninja-build patchelf pkg-config python3 \
    libarchive-dev libfreetype-dev libharfbuzz-dev libopengl-dev rapidjson-dev zlib1g-dev \
    libasound2-dev libdbus-1-dev libdecor-0-dev libdrm-dev libegl-dev libgbm-dev \
    libgl1-mesa-dev libgles-dev libibus-1.0-dev libpipewire-0.3-dev libpulse-dev \
    libudev-dev libwayland-dev libx11-dev libxcursor-dev libxext-dev libxfixes-dev \
    libxi-dev libxkbcommon-dev libxrandr-dev libxrender-dev libxss-dev libxtst-dev \
    wayland-protocols \
  && rm -rf /var/lib/apt/lists/* \
  && for tool in gcc g++; do ln -s "/usr/bin/$tool-12" "/usr/local/bin/$tool"; done \
  && ln -s gcc /usr/local/bin/cc && ln -s g++ /usr/local/bin/c++

# The interpreter that the packager already trusts to freeze content helpers
# also runs the build: the system's Python 3.10 is too old for the tools.
COPY tools/release/licenses/content-helpers/SOURCES.json /opt/pins/
RUN python3 -c "import json; p = json.load(open('/opt/pins/SOURCES.json'))['pythons']['linux-x86_64']; print(p['url'], p['sha256'])" > /opt/pins/python \
  && read -r url digest < /opt/pins/python \
  && curl -fsSL "$url" -o /tmp/python.tar.gz \
  && echo "$digest  /tmp/python.tar.gz" | sha256sum -c - \
  && tar -xzf /tmp/python.tar.gz -C /opt && rm /tmp/python.tar.gz \
  && ln -s /opt/python/bin/python3 /usr/local/bin/python3 \
  && /opt/python/bin/python3 -m pip install --no-cache-dir --only-binary :all: cmake==3.31.6 \
  && ln -s /opt/python/bin/cmake /usr/local/bin/cmake

# The analyzer's own Rust version, read from its toolchain file.
ENV RUSTUP_HOME=/opt/rustup
COPY recompiler-rs/rust-toolchain.toml /opt/pins/
RUN curl -fsSL https://static.rust-lang.org/rustup/archive/1.28.2/x86_64-unknown-linux-gnu/rustup-init -o /tmp/rustup-init \
  && echo "20a06e644b0d9bd2fbdbfd52d42540bdde820ea7df86e92e533c073da0cdd43c  /tmp/rustup-init" | sha256sum -c - \
  && chmod +x /tmp/rustup-init \
  && CARGO_HOME=/opt/cargo /tmp/rustup-init -y --no-modify-path --profile minimal --default-toolchain none \
  && rm /tmp/rustup-init \
  && cd /opt/pins && CARGO_HOME=/opt/cargo /opt/cargo/bin/rustup toolchain install \
  && chmod -R a+rX /opt/rustup /opt/cargo
ENV PATH=/opt/cargo/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

# A tool that is missing or the wrong one fails here, not in a build.
RUN cc -dumpversion && c++ -dumpversion && cmake --version && ninja --version \
  && python3 -c "import sys; assert sys.version_info >= (3, 12)" && cd /opt/pins && cargo --version

WORKDIR /work
