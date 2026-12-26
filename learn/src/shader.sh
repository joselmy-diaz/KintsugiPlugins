#!/bin/sh
# layer.comp -> layer_spv.h. uso: shader.sh [glslc]
cd "$(dirname "$0")" || exit 1
{
    echo "// Generado de layer.comp por shader.sh: no editar."
    echo "static const uint32_t LAYER_SPV[] ="
    "${1:-glslc}" --target-env=vulkan1.0 -O -mfmt=c layer.comp -o - || exit 1
    echo ";"
} > layer_spv.h.tmp && mv layer_spv.h.tmp layer_spv.h
