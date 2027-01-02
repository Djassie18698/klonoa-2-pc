#!/usr/bin/env python3
"""Makes or extends a game's list of known graphics pipelines (Direct3D 12, PCSX2's renderer), port/<game>/gs_pipelines.cpp.

    PS2_GS=pcsx2 PS2_GS_PIPELINES=rec.bin ps2run ...      # play: every pipeline made during play is added to rec.bin
    python3 scripts/gs_pipelines.py klonoa2 rec.bin ...   # adds what is new to the list

The renderer makes the listed pipelines before the first picture (GSDevice12::WarmTFXPipelines), so that no scene stops for a shader the first
time it is seen. An entry is GSDevice12::PipelineSelector, 32 bytes of render settings (blending, texture format, ...): nothing of the game's
files. When that struct changes, delete the list and record it again.
"""
import pathlib
import re
import sys

SIZE = 32


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    out = pathlib.Path(__file__).resolve().parent.parent / "port" / sys.argv[1] / "gs_pipelines.cpp"
    known = set()
    if out.exists():
        for line in re.findall(r"^    ((?:0x[0-9a-f]{2},){%d})$" % SIZE, out.read_text(encoding="utf-8"), re.M):
            known.add(bytes(int(b, 16) for b in line.strip(",").split(",")))
    before = len(known)
    for name in sys.argv[2:]:
        data = pathlib.Path(name).read_bytes()
        if len(data) % SIZE:
            print(f"{name}: {len(data)} bytes, not a whole number of {SIZE}-byte entries", file=sys.stderr)
            return 1
        known.update(data[i:i + SIZE] for i in range(0, len(data), SIZE))
    rows = "\n".join("    " + "".join(f"0x{b:02x}," for b in entry) for entry in sorted(known))
    out.write_text(f"""// Made by scripts/gs_pipelines.py, which says what this is; do not edit. {len(known)} pipelines.
#ifdef PS2_GS_PCSX2
#ifdef _WIN32
#include <cstddef>

extern const unsigned char *ps2_gs_warm_list;
extern std::size_t ps2_gs_warm_bytes;

namespace {{

constexpr unsigned char kList[] = {{
{rows}
}};

const bool g_set = [] {{
    ps2_gs_warm_list = kList;
    ps2_gs_warm_bytes = sizeof kList;
    return true;
}}();

}}  // namespace
#endif
#endif
""", encoding="utf-8", newline="\n")
    print(f"{out}: {len(known)} pipelines, {len(known) - before} new")
    return 0


if __name__ == "__main__":
    sys.exit(main())
