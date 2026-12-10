"""Generate MonoBridgePackageManifest.cmake and print the package identity."""
import hashlib
import pathlib
import sys

stage = pathlib.Path(sys.argv[1])
entries = []
for root in (stage / "include", stage / "lib"):
    for path in root.rglob("*"):
        if path.is_file():
            rel = path.relative_to(stage).as_posix()
            entries.append(rel + "|" + hashlib.sha256(path.read_bytes()).hexdigest())
entries.sort()
content = "\n".join(entries)
identity = hashlib.sha256(content.encode("utf-8")).hexdigest()
lines = [
    'set(MonoBridge_PACKAGE_ID "' + identity + '")',
    "set(MonoBridge_PACKAGE_FILES",
]
lines.extend('    "' + entry + '"' for entry in entries)
lines.append(")")
manifest = stage / "lib/cmake/MonoBridge/MonoBridgePackageManifest.cmake"
manifest.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
print(identity)
