#!/bin/bash
# This script runs after GitHub Codespaces creates the environment

set -e

echo "Setting up NSK workspace for GitHub Codespaces..."

# Install build dependencies
apt-get update
apt-get install -y \
  clang \
  lld \
  llvm \
  qemu-system-aarch64 \
  gdb-multiarch \
  telnet \
  make \
  python3

echo "✓ Build tools installed"
echo ""
echo "NSK workspace is ready!"
echo ""
echo "Available commands:"
echo "  make BOARD=virt                    # Build for QEMU virt (4 CPUs)"
echo "  make BOARD=rpi4                    # Build for Raspberry Pi 4"
echo "  make BOARD=rpi5                    # Build for Raspberry Pi 5"
echo "  ./run.sh virt                      # Run on QEMU (press Ctrl-A then x to quit)"
echo "  ./run.sh virt gdb                  # Run with GDB debugger"
echo "  SMP=2 ./run.sh virt                # Run with 2 CPUs instead of 4"
echo ""
