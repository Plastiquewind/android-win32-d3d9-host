"""Record what Windows' MoveFileExW answers, for tests/test_move_file_ex.c.

Works only inside a fresh temporary folder and removes that folder afterwards.
usage: python move_file_ex_windows_oracle.py
"""
import ctypes
import json
import os
from pathlib import Path
import stat
import tempfile

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
move = kernel32.MoveFileExW
move.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint32]
move.restype = ctypes.c_int
REPLACE, COPY_ALLOWED, WRITE_THROUGH = 1, 2, 8


def run(source, target, flags, files=(), folders=(), read_only=()):
    """One call in a folder of its own: [result, last error, what each name holds afterwards]."""
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        for name in folders:
            (root / name).mkdir()
        for name in files:
            (root / name).write_text(name)
        for name in read_only:
            os.chmod(root / name, stat.S_IREAD)
        ctypes.set_last_error(0)
        ok = move(None if source is None else str(root / source), None if target is None else str(root / target), flags)
        error = 0 if ok else ctypes.get_last_error()
        after = {}
        for path in sorted(root.iterdir()):
            after[path.name] = "<folder>" if path.is_dir() else path.read_text()
            os.chmod(path, stat.S_IWRITE | stat.S_IREAD)
        return [int(bool(ok)), error, after]


def main():
    ab = {"files": ("a", "b")}
    print(json.dumps({
        "exists_no_replace": run("a", "b", 0, **ab),
        "exists_write_through_only": run("a", "b", WRITE_THROUGH, **ab),
        "replace": run("a", "b", REPLACE | WRITE_THROUGH, **ab),
        "new_name": run("a", "c", REPLACE, **ab),
        "copy_allowed": run("a", "b", REPLACE | COPY_ALLOWED, **ab),
        "missing_source": run("none", "b", REPLACE, **ab),
        "missing_source_folder": run("none/x", "b", REPLACE, **ab),
        "missing_target_folder": run("a", "none/x", REPLACE, **ab),
        "same_name": run("a", "a", REPLACE, **ab),
        "same_name_no_replace": run("a", "a", 0, **ab),
        "null_source": run(None, "b", REPLACE, **ab),
        "null_target": run("a", None, REPLACE, **ab),
        "replace_read_only": run("a", "b", REPLACE, read_only=("b",), **ab),
        "file_over_folder": run("a", "d", REPLACE, files=("a",), folders=("d",)),
        "folder_over_file": run("d", "a", REPLACE, files=("a",), folders=("d",)),
        "folder_over_empty_folder": run("d", "e", REPLACE, folders=("d", "e")),
        "folder_new_name": run("d", "e", REPLACE, folders=("d",)),
        "folder_into_itself": run("d", "d/new", REPLACE, folders=("d",)),
        "folder_onto_its_own_file": run("d", "d/x", REPLACE, files=("d/x",), folders=("d",)),
    }, indent=1))


if __name__ == "__main__":
    main()
