# Sourced by build_graphics.sh, which records what it built from, and by the tests that link the result.
# By content, not by time: a copied build/ has new times.
graphics_revision() {
    (cd "$1" && find malum-air2v3d/runtime malum-metal -type f \
        \( -name '*.[ch]' -o -name '*.cpp' -o -name '*.inc' -o -name '*.py' -o -name '*.sh' \) -print0 |
        LC_ALL=C sort -z | xargs -0 shasum -a 256 | shasum -a 256 | cut -d' ' -f1)
}

require_current_graphics_libs() {
    if [[ "$(cat "$1/build/graphics/out/graphics.revision" 2>/dev/null)" != "$(graphics_revision "$1")" ]]; then
        echo "build/graphics/out is not built from these sources: run malum-metal/mesa/build.sh," \
            "then malum-metal/build_graphics.sh" >&2
        return 1
    fi
}
