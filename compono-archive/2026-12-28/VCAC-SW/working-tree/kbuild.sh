#!/bin/sh
# Build the VCA host modules out of tree against a given kernel's headers.
# usage: ./kbuild.sh [kernel-release] [extra make args]   (default: running kernel)
K=${1:-$(uname -r)}; [ $# -gt 0 ] && shift
cd "$(dirname "$0")/modules" || exit 1
make -k -j"$(nproc)" VCA_CARD_ARCH=l1om KERNWARNFLAGS= \
     KERNEL_SRC=/lib/modules/$K/build KERNEL_VERSION=$K KERNELRELEASE=$K "$@"
