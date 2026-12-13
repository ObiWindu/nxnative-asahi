#!/bin/sh
# Builds the repository's two C# tools as native executables (NativeAOT), so running them needs no .NET:
#   dmsh_xlate → dm/gfx/tools/dmsh_xlate_bin/dmsh_xlate   the shader translator (Ryujinx's shader library, dm/third_party/ryujinx), part of the translation chain
#   nx_extract → dm/tools/nx_extract_bin/nx_extract        NSP extraction (LibHac)
# The tools are native AArch64 ELF executables.
# dmsh_xlate's source digest is stamped into it at publish time from dmsh_chain.py --xlate-source-sha (over Program.cs, the csproj and the vendored Ryujinx sources); nx_extract embeds its own sources. tool_lock.py refuses a translator not stamped from the in-repo sources, and the NSP script an nx_extract not built from the sources in the repository.
# The build is not byte-reproducible (the linker gives each build its own UUID): a rebuild of the same sources has another fingerprint. So rebuild only after changing a tool's sources, then:
#   dmsh_xlate: tool_lock.py --update-lock and dmsh_chain.py --header, commit the binary with the lock and the header (a chain change: rebuild the shaders);
#   nx_extract: commit the binary with the sources.
# Usage: native_tools.sh [dmsh_xlate] [nx_extract]   (default: both)   Environment: WORK=folder for the intermediate files, DOTNET=dotnet
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${WORK:-$(mktemp -d -t native_tools.XXXXXXXXXX)}
DOTNET=${DOTNET:-dotnet}
mkdir -p "$WORK"
command -v "$DOTNET" > /dev/null || { echo '[RED] building the native tools needs the .NET SDK 10 (https://dotnet.microsoft.com/download/dotnet/10.0); running them does not' >&2; exit 1; }

build_linux() {   # <name> <csproj> <output executable> [extra dotnet publish args...]
    name=$1; csproj=$2; out=$3; shift 3
    "$DOTNET" publish "$csproj" -c Release -r linux-arm64 -nologo -v quiet --artifacts-path "$WORK/$name-artifacts" -o "$WORK/$name-linux-arm64" "$@" > "$WORK/$name-linux-arm64.log" 2>&1 \
        || { tail -20 "$WORK/$name-linux-arm64.log" >&2; echo "[RED] $name did not build (log: $WORK/$name-linux-arm64.log)" >&2; exit 1; }
    cp "$WORK/$name-linux-arm64/$name" "$out"
    chmod 755 "$out"
    echo "$name: $(sha256sum "$out" | cut -c1-64), $(wc -c < "$out" | tr -d ' ') bytes"
}

for t in ${*:-dmsh_xlate nx_extract}; do
    case $t in
        dmsh_xlate)
            xlate_sha=$(python3 "$REPO/dm/gfx/tools/dmsh_chain.py" --xlate-source-sha)
            build_linux dmsh_xlate "$REPO/dm/gfx/tools/dmsh_xlate/dmsh_xlate.csproj" "$REPO/dm/gfx/tools/dmsh_xlate_bin/dmsh_xlate" "-p:XlateSourceSha=$xlate_sha"
            ;;
        nx_extract) build_linux nx_extract "$REPO/dm/tools/nx_extract/nx_extract.csproj" "$REPO/dm/tools/nx_extract_bin/nx_extract" ;;
        *) echo "usage: native_tools.sh [dmsh_xlate] [nx_extract]" >&2; exit 2 ;;
    esac
done
