#!/bin/bash
set -e
export DEVKITPRO=/opt/devkitpro
export PATH="/opt/devkitpro/tools/bin:/opt/devkitpro/devkitA64/bin:/usr/bin:$PATH"
cd /z
make -j4
