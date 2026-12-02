"""Add the executable name expected by DDFile Client 0.1.6 and older."""

import argparse
from pathlib import Path
import shutil
from zipfile import ZIP_DEFLATED, ZipFile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("portable", type=Path)
    parser.add_argument("update", type=Path)
    args = parser.parse_args()
    if args.portable.resolve() == args.update.resolve():
        parser.error("the update output must differ from the portable archive")
    with ZipFile(args.portable) as archive:
        candidates = [name for name in archive.namelist() if name.count("/") == 1 and name.endswith("/DDNet.exe")]
        if len(candidates) != 1:
            parser.error("expected one DDNet.exe at the root of the Windows package")
        executable = candidates[0]
        alias = executable.removesuffix("DDNet.exe") + "DDFile-Client.exe"
        if alias in archive.namelist():
            parser.error("the portable package already contains the old executable name")
        contents = archive.read(executable)

    shutil.copyfile(args.portable, args.update)
    with ZipFile(args.update, "a", compression=ZIP_DEFLATED) as archive:
        archive.writestr(alias, contents)


if __name__ == "__main__":
    main()
