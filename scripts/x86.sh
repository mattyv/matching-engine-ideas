#!/usr/bin/env bash
# Copies the tree to the rented x86 box (IP in build/server_ip) and runs one command there inside a
# GCC 16 container, in the repo root. The Mac cannot build or run this code (no AVX-512, no contracts).
# Usage: scripts/x86.sh 'g++ -std=c++26 -fcontracts -march=native -Iinclude -fsyntax-only tests/x.cpp'
# The box needs docker and the image once: apt-get install -y docker.io && docker pull gcc:16
set -euo pipefail
cd "$(dirname "$0")/.."
IP=$(cat build/server_ip)
SSH="ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=20 -i $HOME/.ssh/id_ed25519"
rsync -az -e "$SSH" --exclude .git --exclude results --exclude build --exclude out ./ "root@${IP}:lob/"
$SSH "root@${IP}" "cd lob && docker run --rm --cap-add=SYS_PTRACE --security-opt seccomp=unconfined -v /root/lob:/w -w /w gcc:16 sh -c $(printf '%q' "$*")"
