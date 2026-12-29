# Build environment for the Debian packages. Used by build-deb.sh.
ARG UBUNTU=26.10
FROM ubuntu:${UBUNTU}
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential g++-multilib gcc-multilib libc6-dev-i386 pkg-config kmod bc libelf-dev git ca-certificates file \
        debhelper dh-python fakeroot lsb-release po-debconf dpkg-dev \
        python3 python3-dev python3-setuptools acpica-tools chrpath nasm yasm makeself glslang-tools \
        xsltproc libxml2-utils libxml2-dev libxslt1-dev zlib1g-dev liblzma-dev libzstd-dev libssl-dev libcurl4-openssl-dev \
        libcap-dev libcrypt-dev libdevmapper-dev libpam0g-dev libasound2-dev libpulse-dev libvpx-dev libopus-dev \
        libogg-dev libvorbis-dev libpng-dev libjpeg-turbo8-dev libtpms-dev libssh-dev libvncserver-dev \
        libsdl2-dev libsdl2-ttf-dev libx11-dev libxext-dev libxmu-dev libxrandr-dev libxinerama-dev \
        libxcursor-dev libxt-dev libgl-dev mesa-common-dev \
        linux-headers-generic \
    && rm -rf /var/lib/apt/lists/*
