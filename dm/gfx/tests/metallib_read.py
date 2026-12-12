"""Reading a .metallib's function list and function constants, for the dmsh_side / dmsh_fetch tests.
Moved from dm/gfx/tools/pso_offline.py (the Metal pipeline-archive tool, removed with the Apple
packaging paths); the Linux shader chain itself does not read metallibs."""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import romfs  # noqa: E402


def _constant_names(cnst):
    """The names in a CNST tag: a 16-bit count, then per constant its name (NUL-terminated), a type byte, a 16-bit index and a byte"""
    n, p, out = struct.unpack_from('<H', cnst, 0)[0], 2, []
    for _ in range(n):
        end = cnst.index(b'\0', p); out.append(cnst[p:end].decode()); p = end + 1 + 4
    if p > len(cnst): raise ValueError('a truncated CNST tag')
    return tuple(out)


def constants(path):
    """{entry name: the names of the function constants it declares, a tuple, empty for none} of a .metallib, from its header: the function list (NAME tags) and each function's public
    metadata (a CNST tag lists its constants). Raises ValueError on a file it cannot read"""
    with romfs.open(path, 'rb') as f: b = f.read(1 << 20)
    if b[:4] != b'MTLB' or len(b) < 0x58: raise ValueError(f'{path}: not a Metal library')
    fo, _, po, ps = struct.unpack_from('<QQQQ', b, 0x18)
    def tags(p, end):
        t = {}
        while p + 4 <= end:
            tag = b[p:p + 4]; p += 4
            if tag == b'ENDT': return t
            n = struct.unpack_from('<H', b, p)[0]; p += 2; t[tag] = b[p:p + n]; p += n
        raise ValueError(f'{path}: unterminated tag list')
    try:
        count = struct.unpack_from('<I', b, fo)[0]; p = fo + 4; names = []
        for _ in range(count):   # each entry: its size (counting the size field), then tags
            size = struct.unpack_from('<I', b, p)[0]; names.append(tags(p + 4, p + size)[b'NAME'].rstrip(b'\0').decode()); p += size
        consts, p = [], po
        for _ in range(count):   # each entry: its size (not counting the size field), then tags
            size = struct.unpack_from('<I', b, p)[0]; t = tags(p + 4, p + 4 + size); consts.append(_constant_names(t[b'CNST']) if b'CNST' in t else ()); p += 4 + size
        if p != po + ps: raise ValueError(f'{path}: public metadata does not match the function list')
    except (struct.error, KeyError, UnicodeDecodeError) as e: raise ValueError(f'{path}: unreadable function list ({e})') from e
    return dict(zip(names, consts))


def functions(path):
    """{entry name: declares function constants} of a .metallib (constants). Raises ValueError on a file it cannot read"""
    return {k: bool(v) for k, v in constants(path).items()}
