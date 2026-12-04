#!/bin/bash
set -e

echo "Installing NSK build dependencies..."

# Update package lists
apt-get update

# Install build toolchain
apt-get install -y \
  clang \
  lld \
  llvm \
  qemu-system-aarch64 \
  gdb-multiarch \
  telnet \
  git \
  make \
  python3

# Verify installations
echo "Verifying build tools..."
clang --version
ld.lld --version
qemu-system-aarch64 --version || true
gdb-multiarch --version || true

echo "Build environment ready!"
echo ""
echo "Quick start:"
echo "  make BOARD=virt                    # Build for QEMU virt board"
echo "  make BOARD=rpi4                    # Build for Raspberry Pi 4"
echo "  make BOARD=rpi5                    # Build for Raspberry Pi 5"
echo "  ./run.sh virt                      # Run on QEMU virt (4 CPUs by default)"
echo "  ./run.sh virt gdb                  # Run on QEMU with GDB debugger"
echo "  SMP=2 ./run.sh virt                # Run with 2 CPUs"
