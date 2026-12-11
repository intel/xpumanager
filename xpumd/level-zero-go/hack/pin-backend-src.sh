#!/bin/bash -e
#
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT

# Pins the backend-src stage of the examples/ Dockerfile to a compute-runtime source
# tree, and the dependencies to the versions its manifest pins.

set -o pipefail

SCRIPT=$(basename "$0")
ROOT_DIR=$(realpath "$(dirname "$0")/..")
SRC_DIR="$1"
REV="${2:-HEAD}"

MANIFEST="manifests/manifest.yml"
DOCKERFILE="$ROOT_DIR/examples/Dockerfile"

if [ ! -d "$SRC_DIR" ]; then
    echo "Usage: hack/$SCRIPT <compute-runtime-dir> [<rev>]" 1>&2
    exit 1
fi

if ! command -v yq > /dev/null; then
    echo "ERROR: yq is required, install it with 'dnf install yq' or 'apt-get install yq'" 1>&2
    exit 1
fi

if ! SHA=$(git -C "$SRC_DIR" rev-parse --verify --quiet "$REV^{commit}"); then
    echo "ERROR: no commit $REV in $SRC_DIR" 1>&2
    exit 1
fi

# Date (committer date) of the revision.
DATE=$(git -C "$SRC_DIR" show -s --format=%cs "$SHA")

# Read the manifest from the commit, no checkout needed.
MANIFEST_YAML=$(git -C "$SRC_DIR" show "$SHA:$MANIFEST")

# For now, the Graphics Compiler is left out to avoid building it from sources, too (if the manifest pins it to a commit).
GMMLIB_REPO=$(yq -e '.components.gmmlib.repository' <<< "$MANIFEST_YAML")
GMMLIB_REV=$(yq -e '.components.gmmlib.revision' <<< "$MANIFEST_YAML")
LEVEL_ZERO_REV=$(yq -e '.components.level_zero.revision' <<< "$MANIFEST_YAML")

# GmmLib is pinned to a tag by the manifest but built from a git clone. Pin us to the commit the tag points to.
GMMLIB_SHA=$(git ls-remote "$GMMLIB_REPO" "refs/tags/$GMMLIB_REV" "refs/tags/$GMMLIB_REV^{}" | tail -n1 | cut -f1)
if [ -z "$GMMLIB_SHA" ]; then
    echo "ERROR: cannot resolve GmmLib $GMMLIB_REV in $GMMLIB_REPO" 1>&2
    exit 1
fi

# Substitute only between the "backend-src" FROM line and the next FROM line,
# i.e. the build args of that stage and the comment recording the revision.
sed -i -E "/^FROM .* AS backend-src\$/,/^FROM /{
    s|^# Compute-runtime commit date .*|# Compute-runtime commit date $DATE|
    s|^ARG COMPUTE_RUNTIME_COMMIT=.*|ARG COMPUTE_RUNTIME_COMMIT=$SHA|
    s|^ARG LIBIGDGMM12_VERSION=.*|ARG LIBIGDGMM12_VERSION=${GMMLIB_REV#intel-gmmlib-}|
    s|^ARG LIBIGDGMM12_COMMIT=.*|ARG LIBIGDGMM12_COMMIT=$GMMLIB_SHA|
    s|^ARG LEVEL_ZERO_VERSION=.*|ARG LEVEL_ZERO_VERSION=${LEVEL_ZERO_REV#v}|
}" "$DOCKERFILE"

echo "Pinned the backend-src stage of ${DOCKERFILE#"$ROOT_DIR"/} to compute-runtime $SHA ($DATE), check the diff."
echo "NOTE: refresh level-zero/checksums-loader-src.txt if the loader version changed."
echo "NOTE: run 'make generate-dockerfile-args' in xpumd/ to sync its Dockerfile."
