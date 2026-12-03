# Alpine Linux (aarch64-alpine-linux-musl) builder for Violet Ladybird.
# Runs natively on Apple Silicon via Colima/Docker (linux/arm64).
FROM alpine:edge

# gcompat: vcpkg's vcpkg-tool-gn port downloads a glibc-linked prebuilt gn (used to build skia).
RUN apk add --no-cache \
    autoconf \
    autoconf-archive \
    automake \
    bash \
    bison \
    build-base \
    ca-certificates \
    ccache \
    clang \
    clang-extra-tools \
    cmake \
    coreutils \
    curl \
    diffutils \
    file \
    findutils \
    flex \
    gawk \
    gcompat \
    gettext-dev \
    fontconfig-dev \
    git \
    gperf \
    grep \
    libdrm-dev \
    libtool \
    linux-headers \
    m4 \
    lld \
    llvm \
    nasm \
    ncurses-dev \
    ninja-build \
    nodejs \
    patch \
    patchelf \
    perl \
    pkgconf \
    python3 \
    sed \
    py3-pip \
    tar \
    texinfo \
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

# Fonts the bundle ships (scripts/build-ladybird.sh stage): the phone has no system fonts, and WebContent aborts
# without a monospace and a sans-serif face. Liberation is metric-compatible with Arial/Times/Courier (and is in
# FontPlugin's fallback lists); DejaVu adds wide Unicode coverage. Both are freely redistributable.
RUN apk add --no-cache font-liberation font-dejavu
