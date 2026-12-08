"""Stage third-party notices in the standalone NRO's RomFS."""
from pathlib import Path
from shutil import copy2, copytree

dest = Path("target/notices")
dest.mkdir(parents=True, exist_ok=True)
for name in ("LICENSE", "CREDITS.md", "toolchain.txt"):
    copy2(name, dest / name)
copytree("licenses", dest / "licenses", dirs_exist_ok=True)
for path in Path("vendor").rglob("*"):
    if path.is_file() and path.name.lower().startswith(("license", "copying", "notice", "copyright")):
        output = dest / path
        output.parent.mkdir(parents=True, exist_ok=True)
        copy2(path, output)
