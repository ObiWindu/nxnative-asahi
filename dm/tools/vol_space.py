"""Free space on the filesystem where a build will write."""
from pathlib import Path
import shutil


def free_bytes(path):
    """Report available bytes for a path or its nearest existing parent."""
    p = Path(path)
    while not p.exists() and p != p.parent:
        p = p.parent
    return shutil.disk_usage(p).free
