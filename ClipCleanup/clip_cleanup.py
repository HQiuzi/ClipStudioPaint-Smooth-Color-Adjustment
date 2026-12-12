"""Compact a saved CLIP document into a new file. External chunks never move."""

import argparse
import contextlib
import hashlib
import os
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile


class Unsupported(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise Unsupported(message)


def read_exact(stream, size):
    data = stream.read(size)
    require(len(data) == size, "作品不完整或读取中断。")
    return data


def uint64(stream):
    return struct.unpack(">Q", read_exact(stream, 8))[0]


def transfer(source, size, destination=None, digest=None):
    while size:
        block = read_exact(source, min(size, 1024 * 1024))
        if destination is not None:
            destination.write(block)
        if digest is not None:
            digest.update(block)
        size -= len(block)


def open_source(path):
    if os.name != "nt":
        return path.open("rb")
    # Hold a read-only handle which excludes writers/renames for the entire operation.
    import ctypes
    from ctypes import wintypes
    import msvcrt
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    handle = create(str(path), 0x80000000, 1, None, 3, 0x80, None)
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except BaseException:
        kernel.CloseHandle(wintypes.HANDLE(handle))
        raise
    return os.fdopen(fd, "rb")


def inspect_container(stream):
    stream.seek(0, os.SEEK_END)
    total = stream.tell()
    stream.seek(0)
    require(read_exact(stream, 8) == b"CSFCHUNK" and uint64(stream) == total
            and uint64(stream) == 24, "无法识别此作品的文件头。")
    require(read_exact(stream, 8) == b"CHNKHead" and uint64(stream) == 40
            and uint64(stream) == 256, "此作品的容器版本暂不支持。")
    db_offset = uint64(stream)
    require(uint64(stream) == 16, "无法识别此作品的标识。")
    read_exact(stream, 16)
    external = {}
    while stream.tell() < db_offset:
        offset = stream.tell()
        require(read_exact(stream, 8) == b"CHNKExta", "作品中有未识别的数据块。")
        length = uint64(stream)
        require(56 <= length <= db_offset - stream.tell() and uint64(stream) == 40,
                "外部数据块的边界不匹配。")
        key = read_exact(stream, 40)
        require(key.startswith(b"extrnlid") and key not in external
                and uint64(stream) == length - 56, "外部数据标识或长度不匹配。")
        external[key] = offset
        stream.seek(offset + 16 + length)
    require(stream.tell() == db_offset and read_exact(stream, 8) == b"CHNKSQLi",
            "作品数据库位置不匹配。")
    db_size = uint64(stream)
    require(db_offset + 32 + db_size == total, "数据库后存在未识别的数据。")
    stream.seek(db_size, os.SEEK_CUR)
    require(read_exact(stream, 16) == b"CHNKFoot" + bytes(8), "作品结尾不匹配。")
    return total, db_offset, db_size, external


def check_db(db):
    require(db.execute("PRAGMA integrity_check").fetchall() == [("ok",)],
            "作品数据库完整性检查失败。")


def quote_name(name):
    return '"' + name.replace('"', '""') + '"'


def same_rows(left, right, sql):
    import itertools
    sentinel = object()
    for a, b in itertools.zip_longest(left.execute(sql), right.execute(sql), fillvalue=sentinel):
        require(a == b and all(type(x) is type(y) for x, y in zip(a, b)),
                "整理前后的记录有差异，已停止生成副本。")


def verify_records(original, compact):
    # The physical root pages may change. Everything used by the application,
    # including implicit rowids, schema, sequences and opaque BLOBs, must match.
    same_rows(original, compact, "SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY name,type")
    for pragma in ("application_id", "user_version", "encoding", "page_size", "auto_vacuum"):
        same_rows(original, compact, "PRAGMA " + pragma)
    for name, in original.execute("SELECT name FROM sqlite_schema WHERE type='table'"):
        table = quote_name(name)
        columns = original.execute("PRAGMA table_xinfo(" + table + ")").fetchall()
        require(all(c[1].lower() != "_rowid_" and c[6] == 0 for c in columns),
                "此作品使用了尚未支持的列类型。")
        same_rows(original, compact, "SELECT _rowid_, * FROM " + table + " ORDER BY _rowid_")


@contextlib.contextmanager
def read_db(path):
    with contextlib.closing(sqlite3.connect(path.as_uri() + "?mode=ro&immutable=1", uri=True)) as db:
        db.execute("PRAGMA trusted_schema=OFF")
        yield db


def clean_copy(source, output, report=lambda message: None):
    source, output = Path(source).resolve(), Path(output).absolute()
    require(source.suffix.lower() == output.suffix.lower() == ".clip", "请选择 .clip 作品和副本路径。")
    require(not output.exists() and not output.is_symlink(), "目标文件已存在，请换一个新文件名。")
    with open_source(source) as src, tempfile.TemporaryDirectory(dir=output.parent) as work:
        work = Path(work)
        total, offset, size, external = inspect_container(src)
        raw, packed = work / "source.db", work / "compact.db"
        src.seek(offset + 16)
        with raw.open("xb") as dst:
            transfer(src, size, dst)
        report("正在检查作品数据库…")
        with read_db(raw) as db:
            check_db(db)
            page_size = db.execute("PRAGMA page_size").fetchone()[0]
            require(db.execute("PRAGMA page_count").fetchone()[0] * page_size == size,
                    "数据库尾部有额外数据。")
            tables = {row[1] for row in db.execute("PRAGMA table_list")}
            require({"Canvas", "Layer", "ExternalChunk"} <= tables, "作品缺少预期的图层索引。")
            require(all(row[2] == "table" and not row[4] for row in db.execute("PRAGMA table_list")),
                    "此版本的作品数据库结构暂不支持。")
            remaining = external.copy()
            for key, position in db.execute("SELECT CAST(ExternalID AS BLOB), Offset FROM ExternalChunk"):
                require(remaining.pop(key, None) == position and position is not None,
                        "外部数据索引不匹配。")
            require(not remaining, "作品含有未登记的外部数据。")
            if db.execute("PRAGMA freelist_count").fetchone()[0] == 0:
                return 0
            report("正在回收数据库空闲空间…")
            db.execute("VACUUM INTO ?", (str(packed),))
            with read_db(packed) as compact:
                check_db(compact)
                verify_records(db, compact)
        new_size = packed.stat().st_size
        if new_size >= size:
            return 0
        report("正在复制并校验图层、缩时摄影和其他数据…")
        result = work / "result.clip"
        prefix_hash, db_hash = hashlib.sha256(), hashlib.sha256()
        with result.open("xb") as dst, packed.open("rb") as database:
            dst.write(b"CSFCHUNK" + struct.pack(">Q", total - size + new_size))
            src.seek(16)
            transfer(src, offset - 16, dst, prefix_hash)
            dst.write(b"CHNKSQLi" + struct.pack(">Q", new_size))
            transfer(database, new_size, dst, db_hash)
            dst.write(b"CHNKFoot" + bytes(8))
            dst.flush()
            os.fsync(dst.fileno())
        with result.open("rb") as copy:
            actual = inspect_container(copy)
            require(actual == (total - size + new_size, offset, new_size, external),
                    "副本的外部数据位置或长度发生变化。")
            copy.seek(16)
            prefix_check, db_check = hashlib.sha256(), hashlib.sha256()
            transfer(copy, offset - 16, digest=prefix_check)
            copy.seek(16, os.SEEK_CUR)
            transfer(copy, new_size, digest=db_check)
            require(prefix_check.digest() == prefix_hash.digest() and db_check.digest() == db_hash.digest(),
                    "副本的数据校验失败。")
        if os.name == "nt":
            os.rename(result, output)  # Atomic within a volume, fails if the name was taken.
        else:
            os.link(result, output)
        return size - new_size


def show_dialog():
    import queue
    import threading
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk
    title = "清理作品空闲空间"
    root = tk.Tk()
    root.withdraw()
    try:
        name = filedialog.askopenfilename(parent=root, title="选择已保存的作品", filetypes=[("CLIP 作品", "*.clip")])
        if not name:
            return
        source = Path(name)
        output = filedialog.asksaveasfilename(parent=root, title="将清理副本保存为新文件",
                    initialdir=source.parent, initialfile=source.stem + "-清理.clip",
                    defaultextension=".clip", filetypes=[("CLIP 作品", "*.clip")])
        if not output:
            return
        root.title(title)
        root.resizable(False, False)
        label = ttk.Label(root, text="正在读取作品…", padding=14, width=53)
        label.pack()
        bar = ttk.Progressbar(root, mode="indeterminate")
        bar.pack(fill="x", padx=14, pady=(0, 14))
        root.deiconify()
        bar.start()
        messages = queue.Queue()
        def run():
            try:
                saved = clean_copy(source, output, lambda message: messages.put(("status", message)))
                messages.put(("done", f"已节省 {saved:,} 字节。\n{output}" if saved else "没有可回收的数据库空间。未创建副本。"))
            except Exception as exc:
                messages.put(("error", str(exc)))
        def poll():
            while not messages.empty():
                event, message = messages.get()
                if event == "status":
                    label.configure(text=message)
                else:
                    bar.stop()
                    (messagebox.showinfo if event == "done" else messagebox.showerror)(title, message, parent=root)
                    root.quit()
                    return
            root.after(150, poll)
        root.protocol("WM_DELETE_WINDOW", lambda: messagebox.showinfo(title, "请等待副本校验完成。", parent=root))
        threading.Thread(target=run, daemon=True).start()
        root.after(150, poll)
        root.mainloop()
    finally:
        root.destroy()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", nargs="?")
    parser.add_argument("output", nargs="?")
    args = parser.parse_args()
    if args.source is None:
        show_dialog()
    elif args.output is None:
        parser.error("请指定新的副本路径")
    else:
        try:
            saved = clean_copy(args.source, args.output)
        except (OSError, sqlite3.Error, Unsupported) as exc:
            parser.exit(1, str(exc) + "\n")
        if sys.stdout:
            print(saved)
