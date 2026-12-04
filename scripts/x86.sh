#!/usr/bin/env bash
# Copies the tree to the rented x86 box (IP in build/server_ip) and runs one command there inside a
# container built from scripts/Dockerfile.clang (gcc:16 plus Clang, CMake, Ninja, llvm and Mull --
# needed for the FuzzTest-based test suite's CMakeLists.txt and scripts/mutate_header.sh), in the
# repo root. The Mac cannot build or run this code (no AVX-512).
# Usage: scripts/x86.sh 'g++ -std=c++26 -march=native -Iinclude -fsyntax-only tests/x.cpp'
# The box needs docker: apt-get install -y docker.io
set -euo pipefail
cd "$(dirname "$0")/.."
IP=$(cat build/server_ip)
SSH="ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=20 -i $HOME/.ssh/id_ed25519"
rsync -az -e "$SSH" --exclude .git --exclude results --exclude build --exclude out ./ "root@${IP}:lob/"
IMG=lob-toolchain:3  # bump when scripts/Dockerfile.clang changes, so the box rebuilds it
$SSH "root@${IP}" "cd lob && docker image inspect $IMG >/dev/null 2>&1 || docker build -t $IMG -f scripts/Dockerfile.clang scripts"
$SSH "root@${IP}" "cd lob && docker run --rm --cap-add=SYS_PTRACE --security-opt seccomp=unconfined -v /root/lob:/w -w /w $IMG sh -c $(printf '%q' "$*")"
