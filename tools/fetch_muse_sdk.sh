#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Fetch the Meta Muse Gadget SDK revision Muse AI builds against into ../muse_ai/sdk.
set -eu
REV=e03fbcc2bd1b9a9c32e4a384c6c0f285d2f0a1e3
DEST="$(cd "$(dirname "$0")/.." && pwd)/../muse_ai/sdk"
if [ -e "$DEST" ]; then
    echo "$DEST already exists; leaving it unchanged." >&2
    exit 1
fi
mkdir -p "$DEST"
git -C "$DEST" init -q
git -C "$DEST" remote add origin https://github.com/meta/muse-gadget-sdk.git
git -C "$DEST" fetch -q --depth 1 origin "$REV"
git -C "$DEST" checkout -q --detach FETCH_HEAD
echo "Muse Gadget SDK ready in $DEST"
