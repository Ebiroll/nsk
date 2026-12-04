# NSK Development Environment Setup

This guide explains the workspace configuration for building and testing the NSK microkernel with SMP (Symmetric Multi-Processing) support.

## What's been configured

### 1. GitHub Actions Workflow (`.github/workflows/build.yml`)
- **Automated builds** for all three boards (virt, rpi4, rpi5)
- **Dependency installation** using apt-get
- **Build verification** step
- **Test execution** using QEMU virt
- **Code linting** with clang-format
- **Artifact archival** for build outputs

### 2. Development Container (`.devcontainer/`)

#### `devcontainer.json`
- VS Code development container configuration
- Pre-configured VS Code extensions for C/C++ development
- Settings for assembly files (.S) and linker scripts
- Automatic setup via `post-create.sh`

#### `post-create.sh`
- Installs build dependencies: clang, lld, llvm, qemu-system-aarch64, gdb-multiarch
- Verifies tool installation
- Provides quick start commands

#### `Dockerfile`
- Multi-purpose development image
- Contains all build tools pre-installed
- Ready for Docker Compose or standalone use

#### `docker-compose.yml`
- Local development setup with Docker
- Two services: `nsk-dev` (interactive) and `qemu-virt` (testing)
- Shared volume for live code editing

### 3. Workspace Configuration (`nsk.code-workspace`)
- Multi-folder workspace definition
- VS Code extensions recommendations
- Editor settings for C, Makefile, and assembly
- File exclusions for faster indexing

## Quick Start

### Option 1: Local Build (Recommended)
```bash
# Install dependencies (one time)
sudo apt-get update
sudo apt-get install -y clang lld llvm qemu-system-aarch64 gdb-multiarch

# Build for QEMU virt (4 CPUs by default)
make BOARD=virt

# Run with QEMU
./run.sh virt

# To quit QEMU, press Ctrl-A then x
```

### Option 2: GitHub Codespaces
1. Click "Code" on the GitHub repository
2. Select "Codespaces" tab
3. Click "Create codespace on main"
4. Wait for the devcontainer to initialize
5. Run build commands in the terminal

### Option 3: Docker Compose
```bash
# Interactive development
docker-compose -f .devcontainer/docker-compose.yml run --rm nsk-dev

# Inside container:
make BOARD=virt
./run.sh virt
```

### Option 4: VSCode Dev Container
1. Install "Dev Containers" extension in VS Code
2. Open `/workspaces/nsk` folder
3. Click "Reopen in Container" (bottom-left corner)
4. Wait for setup to complete
5. Use integrated terminal

## Building for Different Boards

```bash
# QEMU virt (4 CPUs by default, adjust with SMP=1,2,3,or 4)
make BOARD=virt
SMP=2 ./run.sh virt

# Raspberry Pi 4
make BOARD=rpi4

# Raspberry Pi 5
make BOARD=rpi5
```

## Debugging with GDB

```bash
# Terminal 1: Start QEMU with GDB server
./run.sh virt gdb

# Terminal 2: Connect GDB debugger
gdb-multiarch -x gdbinit build/virt/nsk.elf
```

## Running Tests

```bash
# Automated test with 60-second timeout
timeout 60 ./run.sh virt

# Or let it run naturally
./run.sh virt
```

The kernel will print test results at boot. Look for:
- **SMP boot (4 CPUs)**: "init: 46 tests, all passed (0 failures)"
- **Single-core boot**: "init: 45 tests, all passed (0 failures)"

## Available Make Targets

```bash
make BOARD=virt            # Build kernel image
make BOARD=virt clean      # Clean build artifacts
make BOARD=virt run        # Equivalent to ./run.sh virt
make BOARD=virt gdb        # Equivalent to ./run.sh virt gdb
```

## SMP Features (Post-patch)

The patch added:
- **src/smp.c** - SMP core functionality
- **include/smp.h** - SMP API definitions
- **user/smptest.c** - SMP test program
- Updated boot code to support multiple CPUs
- Ticket lock serialization for kernel calls
- Per-CPU kernel stacks and idle threads
- Thread affinity control via `nsk_runmask()`

## CI/CD Workflow

GitHub Actions automatically:
1. Builds for all three boards on every push/PR
2. Runs tests with QEMU
3. Lints code with clang-format
4. Archives build artifacts

Check `.github/workflows/build.yml` to modify build settings.

## Important Files

| File | Purpose |
|------|---------|
| `Makefile` | Main build rules, includes smp.c |
| `README.md` | Updated with SMP information |
| `run.sh` | Test/run script with QEMU support |
| `src/smp.c` | SMP scheduler and CPU management |
| `include/smp.h` | SMP API header |
| `user/smptest.c` | SMP functionality tests |

## Troubleshooting

### Build fails with "clang: command not found"
```bash
# Install LLVM toolchain
sudo apt-get install -y clang lld llvm
```

### QEMU not found
```bash
# Install QEMU
sudo apt-get install -y qemu-system-aarch64
```

### "Permission denied" on scripts
```bash
chmod +x ./run.sh
chmod +x .devcontainer/post-create.sh
```

### Build succeeds but tests timeout
- Increase timeout in `run.sh` or `.github/workflows/build.yml`
- Check QEMU is installed: `qemu-system-aarch64 --version`
- Try verbose mode: `./run.sh virt 2>&1 | head -50`

## Documentation References

- **Main README**: [README.md](../README.md) - Project overview and features
- **Build instructions**: See "Quick start" section in README
- **SMP documentation**: See "SMP scheduling and affinity" section in README
- **Test details**: See "Tests" section in README

## Support

For issues with the workspace setup:
1. Check tool versions match requirements (LLVM 14+)
2. Verify all tools installed: `clang --version && ld.lld --version`
3. Try `make clean` before rebuilding
4. Check GitHub Actions logs for CI/CD issues
