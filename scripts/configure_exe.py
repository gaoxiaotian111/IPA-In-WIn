"""Apply the build setting required by Unicorn 2.1.4 on Windows.

Unicorn's setjmp/longjmp execution loop is incompatible with a CFG-enabled
process. Python's ordinary Windows executable works; PyInstaller's bootloader
opts in to CFG. Match the ordinary interpreter for this application's PE file.
This edits only the newly built executable and does not change Windows policy.

Upstream report: https://github.com/unicorn-engine/unicorn/issues/2281
"""
from pathlib import Path
import sys

import pefile


def configure(path):
    path = Path(path)
    image = pefile.PE(str(path))
    image.OPTIONAL_HEADER.DllCharacteristics &= ~0x4000
    image.OPTIONAL_HEADER.CheckSum = image.generate_checksum()
    image.write(str(path))
    image.close()


if __name__ == "__main__":
    configure(sys.argv[1])
