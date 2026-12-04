FROM ubuntu:22.04

LABEL description="NSK Microkernel Development Environment"

# Avoid interactive prompts during installation
ENV DEBIAN_FRONTEND=noninteractive

# Install build dependencies
RUN apt-get update && apt-get install -y \
    clang \
    lld \
    llvm \
    qemu-system-aarch64 \
    gdb-multiarch \
    telnet \
    git \
    make \
    python3 \
    wget \
    curl \
    vim \
    nano \
    && rm -rf /var/lib/apt/lists/*

# Verify installations
RUN clang --version && \
    ld.lld --version && \
    qemu-system-aarch64 --version || true

WORKDIR /workspace/nsk

CMD ["/bin/bash"]
