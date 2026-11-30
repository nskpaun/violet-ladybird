# Alpine Linux (aarch64-alpine-linux-musl) builder for Violet Ladybird.
# Runs natively on Apple Silicon via Colima/Docker (linux/arm64).
FROM alpine:edge

RUN apk add --no-cache \
    autoconf \
    automake \
    bash \
    bison \
    build-base \
    ca-certificates \
    ccache \
    clang \
    clang-extra-tools \
    cmake \
    curl \
    flex \
    fontconfig-dev \
    git \
    gperf \
    libdrm-dev \
    libtool \
    linux-headers \
    lld \
    llvm \
    nasm \
    ninja-build \
    nodejs \
    patchelf \
    perl \
    pkgconf \
    python3 \
    py3-pip \
    tar \
    unzip \
    xz \
    zip \
    zstd

# Install rustup (Ladybird pins its own Rust toolchain in rust-toolchain.toml).
ENV RUSTUP_HOME=/opt/rustup \
    CARGO_HOME=/opt/cargo \
    PATH=/opt/cargo/bin:/usr/lib/ccache/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

RUN curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | \
    sh -s -- -y --no-modify-path --profile minimal --default-toolchain stable && \
    rustup toolchain install 1.98.0 --profile minimal

RUN ln -sf /usr/lib/ninja-build/bin/ninja /usr/local/bin/ninja

WORKDIR /workspace
