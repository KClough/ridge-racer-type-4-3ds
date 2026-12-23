FROM --platform=linux/arm64 debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake ninja-build ca-certificates curl pkg-config python3 \
    libdrm-dev libgbm-dev libegl-dev libgles-dev libasound2-dev libudev-dev \
    && rm -rf /var/lib/apt/lists/*
# a static SDL 3 for a console without a window system
RUN set -e; cd /tmp; V=3.4.18; \
    curl -fsSLO https://github.com/libsdl-org/SDL/releases/download/release-$V/SDL3-$V.tar.gz; \
    echo "9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3  SDL3-$V.tar.gz" | sha256sum -c; \
    tar xf SDL3-$V.tar.gz; \
    cmake -S SDL3-$V -B b -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/sdl -DCMAKE_INSTALL_LIBDIR=lib \
      -DCMAKE_C_FLAGS=-mcpu=cortex-a55 -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF -DSDL_UNIX_CONSOLE_BUILD=ON \
      -DSDL_KMSDRM=ON -DSDL_OPENGLES=ON -DSDL_ALSA=ON -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_OPENGL=OFF -DSDL_VULKAN=OFF \
      -DSDL_PIPEWIRE=OFF -DSDL_PULSEAUDIO=OFF -DSDL_JACK=OFF -DSDL_SNDIO=OFF; \
    ninja -C b install; rm -rf /tmp/*
