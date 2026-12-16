#!/usr/bin/env python3
import functools
import gzip
import hashlib
import io
import json
import mmap
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
import tarfile

IDENT = re.compile(r"^[A-Za-z_]\w*$")
SOURCE_SUFFIXES = (".o", ".obj", ".cpp", ".cc", ".cxx", ".c++", ".c", ".S", ".s")


def load_compile_commands(binary_dir: Path, source_dir: Path):
    for cand in (binary_dir / "compile_commands.json", source_dir / "build" / "compile_commands.json"):
        if cand.is_file():
            return json.loads(cand.read_text(encoding="utf-8"))
    raise SystemExit(f"component_as_lib: compile_commands.json not found under {binary_dir}")


def strip_io(args):
    out, skip = [], False
    for arg in args:
        if skip:
            skip = False
            continue
        if arg in ("-o", "-c"):
            skip = arg == "-o"
            continue
        if arg.endswith(SOURCE_SUFFIXES) and not arg.startswith("-"):
            continue
        out.append(arg)
    return out


def donor(cc, source_dir: Path, suffix: str):
    main = str(source_dir / "src" / "main.cpp")
    for entry in cc:
        if suffix == ".cpp" and entry.get("file", "") == main:
            return entry
    for entry in cc:
        file = entry.get("file", "")
        if file.endswith(suffix) and "/src/esphome/" in file.replace("\\", "/"):
            return entry
    for entry in cc:
        if entry.get("file", "").endswith(suffix):
            return entry
    return None


def command(entry):
    if "arguments" in entry:
        return list(entry["arguments"])
    return shlex.split(entry["command"])


def expand_responses(args):
    out = []
    for arg in args:
        path = Path(arg[1:]) if arg.startswith("@") else None
        if path is not None and path.is_file():
            out += shlex.split(path.read_text(encoding="utf-8"))
        else:
            out.append(arg)
    return out


sdkconfig_stamp = ""


def up_to_date(cmd, obj: Path, cwd) -> bool:
    stamp = obj.with_suffix(".cmd")
    deps = obj.with_suffix(".d")
    if not obj.is_file() or not stamp.is_file() or not deps.is_file():
        return False
    if stamp.read_text(encoding="utf-8") != "\0".join(cmd):
        return False
    built = obj.stat().st_mtime
    text = deps.read_text(encoding="utf-8").replace("\\\n", " ")
    for path in shlex.split(text.split(":", 1)[1] if ":" in text else ""):
        try:
            if (Path(cwd or ".") / path).stat().st_mtime > built:
                return False
        except OSError:
            return False
    return True


def compile_groups(groups):
    from concurrent.futures import ThreadPoolExecutor
    import shutil

    launcher = [ccache] if (ccache := shutil.which("ccache")) else []
    pending = []
    counts = {}
    for obj_dir, jobs in groups:
        waiting = 0
        for cmd, cwd, source, obj in jobs:
            full = [*cmd, f"-DCOMPONENT_AS_LIB_SDKCONFIG={sdkconfig_stamp}", "-MMD", "-MF", str(obj.with_suffix(".d"))]
            if not up_to_date(full, obj, cwd):
                pending.append((full, cwd, source, obj, obj_dir))
                waiting += 1
        if waiting:
            print(f"component_as_lib: {obj_dir.name}: compiling {waiting} of {len(jobs)} files", flush=True)
            counts[obj_dir] = [0, waiting, max(1, waiting // 4)]
    if not pending:
        return

    def run(job):
        full, cwd, source, obj, obj_dir = job
        result = subprocess.run([*launcher, *full], capture_output=True, text=True, cwd=cwd)
        if result.returncode != 0:
            return obj_dir, f"component_as_lib: compile {source} failed:\n{failure(obj_dir, source, result.stderr)}"
        obj.with_suffix(".cmd").write_text("\0".join(full), encoding="utf-8")
        return obj_dir, None

    with ThreadPoolExecutor(max_workers=os.cpu_count() or 1) as pool:
        for obj_dir, error in pool.map(run, pending):
            if error is not None:
                raise SystemExit(error)
            count = counts[obj_dir]
            count[0] += 1
            if count[0] % count[2] == 0 and count[0] < count[1]:
                print(f"component_as_lib: {obj_dir.name}: {count[0]} of {count[1]} compiled", flush=True)


def compile_all(jobs, obj_dir: Path):
    compile_groups([(obj_dir, jobs)])


def link_all(links):
    from concurrent.futures import ThreadPoolExecutor

    def run(job):
        link, so, obj_dir, inputs = job
        digest = hashlib.sha256("\0".join(link).encode("utf-8"))
        for path in inputs:
            digest.update(Path(path).read_bytes())
        stamp = so.with_suffix(".stamp")
        if so.is_file() and stamp.is_file() and stamp.read_text(encoding="utf-8") == digest.hexdigest():
            return None
        result = subprocess.run(link, capture_output=True, text=True)
        if result.returncode != 0:
            return f"component_as_lib: link {so.name} failed:\n{failure(obj_dir, so, result.stderr)}"
        stamp.write_text(digest.hexdigest(), encoding="utf-8")
        return None

    with ThreadPoolExecutor(max_workers=os.cpu_count() or 1) as pool:
        for error in pool.map(run, links):
            if error is not None:
                raise SystemExit(error)


def tool(compiler: str, name: str) -> str:
    base = Path(compiler).name
    if "-" not in base:
        return name
    return str(Path(compiler).with_name(base.rsplit("-", 1)[0] + "-" + name))


SHT_SYMTAB = 2
SHT_RELA = 4
SHT_REL = 9
SHT_DYNSYM = 11
STT_TLS = 6
STB_WEAK = 2
STORE_DEPENDS_MAX = 91
TPREL_RELOCATIONS = (29, 30, 31, 32)
ELF_MAGIC = b"\x7fELF\x01\x01"
AR_MAGIC = b"!<arch>\n"


def mapped(path: Path):
    with open(path, "rb") as file:
        return mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ)


def archive_members(data):
    at, names = len(AR_MAGIC), b""
    while at + 60 <= len(data):
        raw = data[at : at + 16].rstrip()
        size = int(data[at + 48 : at + 58])
        start = at + 60
        if raw == b"//":
            names = data[start : start + size]
        elif raw not in (b"/", b"/SYM64/"):
            if raw.startswith(b"/"):
                offset = int(raw[1:])
                raw = names[offset : names.index(b"/\n", offset)]
            yield raw.rstrip(b"/").decode("utf-8", "replace"), start
        at = start + size + (size & 1)


def elf_sections(data, base: int):
    if data[base : base + len(ELF_MAGIC)] != ELF_MAGIC:
        return []
    shoff = struct.unpack_from("<I", data, base + 32)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, base + 46)
    if not shoff:
        return []
    table = base + shoff
    first = struct.unpack_from("<10I", data, table)
    shnum = shnum or first[5]
    if shstrndx == 0xFFFF:
        shstrndx = first[6]
    headers = [struct.unpack_from("<10I", data, table + index * shentsize) for index in range(shnum)]
    names = base + headers[shstrndx][4]
    return [
        (data[names + header[0] : data.find(b"\0", names + header[0])].decode("latin-1"), header[1], base + header[4],
         header[5], header[6])
        for header in headers
    ]


def object_pinned(data, base: int) -> bool:
    for name, kind, offset, size, _link in elf_sections(data, base):
        if name.startswith(FIRMWARE_SECTIONS):
            return True
        if kind in (SHT_RELA, SHT_REL):
            kinds = data[offset + 4 : offset + size : 12 if kind == SHT_RELA else 8]
            if any(relocation in kinds for relocation in TPREL_RELOCATIONS):
                return True
    return False


def object_thread_local(data, base: int, names: set) -> None:
    sections = elf_sections(data, base)
    for _name, kind, offset, size, link in sections:
        if kind not in (SHT_SYMTAB, SHT_DYNSYM):
            continue
        strings = sections[link][2]
        for index, info in enumerate(data[offset + 12 : offset + size : 16]):
            if info & 0xF != STT_TLS:
                continue
            start = strings + struct.unpack_from("<I", data, offset + index * 16)[0]
            name = data[start : data.find(b"\0", start)].decode("latin-1").split("@", 1)[0]
            if name:
                names.add(name)


def thread_local_symbols(elf: Path):
    names = set()
    with mapped(elf) as data:
        if data[: len(AR_MAGIC)] == AR_MAGIC:
            for _member, base in archive_members(data):
                object_thread_local(data, base, names)
        else:
            object_thread_local(data, 0, names)
    return names


def global_symbols(nm: str, elf: Path, absolute: bool = True):
    result = subprocess.run([nm, "-g", "--defined-only", str(elf)], capture_output=True, text=True)
    thread_local = thread_local_symbols(elf)
    kinds = "TDBRWVGSA" if absolute else "TDBRWVGS"
    names = set()
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in kinds and IDENT.match(parts[2]) and parts[2] not in thread_local:
            names.add(parts[2])
    return sorted(names)


def undefined_symbols(nm: str, so: Path):
    result = subprocess.run([nm, "-u", str(so)], capture_output=True, text=True)
    return sorted({line.split()[-1] for line in result.stdout.splitlines() if line.strip()})


def write_if_changed(path: Path, text: str) -> bool:
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return False
    path.write_text(text, encoding="utf-8")
    return True


def symbol_table(source_dir: Path, names, weak=frozenset()):
    lines = [
        "#include <stddef.h>",
        "#include <stdint.h>",
        "#pragma GCC diagnostic push",
        '#pragma GCC diagnostic ignored "-Wbuiltin-declaration-mismatch"',
    ]
    lines += [f"extern int {name}{' __attribute__((weak))' if name in weak else ''};" for name in names]
    lines += [
        "#pragma GCC diagnostic pop",
        "typedef struct { const char *name; uintptr_t addr; } cal_sym_t;",
        "static const cal_sym_t cal_symbols[] = {",
    ]
    lines += [f'    {{"{name}", (uintptr_t) &{name}}},' for name in names]
    lines += [
        "};",
        "uintptr_t component_as_lib_find_symbol(const char *name) {",
        "    size_t low = 0;",
        "    size_t high = sizeof(cal_symbols) / sizeof(cal_symbols[0]);",
        "    while (low < high) {",
        "        size_t mid = (low + high) / 2;",
        "        int order = __builtin_strcmp(cal_symbols[mid].name, name);",
        "        if (order == 0)",
        "            return cal_symbols[mid].addr;",
        "        if (order < 0)",
        "            low = mid + 1;",
        "        else",
        "            high = mid;",
        "    }",
        "    return 0;",
        "}",
        "",
    ]
    out = source_dir / "component_libs" / "component_as_lib_symbols.c"
    out.parent.mkdir(parents=True, exist_ok=True)
    write_if_changed(out, "\n".join(lines))
    print(f"component_as_lib: symbol table {len(names)} symbols the packages need ({len(weak)} weak) -> {out}")


def failure(obj_dir: Path, source: Path, stderr: str) -> str:
    log = obj_dir / f"{Path(source).stem}.log"
    log.write_text(stderr, encoding="utf-8")
    errors = [line for line in stderr.splitlines() if "error:" in line or "undefined reference" in line]
    return "\n".join(errors[:60]) + f"\n({len(errors)} errors, full output {log})"


DATA_WINDOW = 0x00800000


@functools.cache
def default_linker_script(cxx: str) -> str:
    result = subprocess.run([cxx, "-shared", "-nostdlib", "-Wl,--verbose", "-o", os.devnull],
                            capture_output=True, text=True)
    parts = result.stdout.split("=" * 50)
    if len(parts) < 3:
        raise SystemExit("component_as_lib: no default linker script from the toolchain")
    return parts[1]


def window_script(cxx: str, obj_dir: Path, iram_as_code: bool = False) -> Path:
    script = default_linker_script(cxx)
    if iram_as_code:
        script = script.replace("*(.text.unlikely", "*(.iram1 .iram1.*)\n    *(.text.unlikely", 1)
    script = re.sub(r"\.\s*=\s*DATA_SEGMENT_ALIGN\s*\([^;]*\);", f". = {DATA_WINDOW:#x};", script)
    script = re.sub(r"\.\s*=\s*DATA_SEGMENT_RELRO_END\s*\([^;]*\);", "", script)
    script = re.sub(r"\.\s*=\s*DATA_SEGMENT_END\s*\(\s*\.\s*\);", "", script)
    rela = re.search(r"\n  \.rela\.dyn\s*:\s*\n\s*\{.*?\n    \}\n", script, re.S)
    plt = re.search(r"\n  \.rela\.plt\s*:\s*\n\s*\{.*?\n    \}\n", script, re.S)
    window = f". = {DATA_WINDOW:#x};"
    if rela is not None and window in script:
        script = script.replace(rela.group(0), "\n", 1)
        moved = rela.group(0).strip("\n")
        if plt is not None:
            script = script.replace(plt.group(0), "\n", 1)
            moved += "\n" + plt.group(0).strip("\n")
        script = script.replace(window, moved + "\n  " + window, 1)
    out = obj_dir / "package.ld"
    write_if_changed(out, script)
    return out


PAGE = 0x1000


def layout(so: Path):
    data = so.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit(f"component_as_lib: {so.name} is not a 32-bit little-endian ELF")
    phoff, shoff = struct.unpack_from("<II", data, 28)
    phentsize, phnum, shentsize, shnum, shstrndx = struct.unpack_from("<HHHHH", data, 42)
    if struct.unpack_from("<H", data, 16)[0] == 2:
        code, low, high = 0, None, 0
        for i in range(phnum):
            p_type, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, p_flags, _align = struct.unpack_from(
                "<IIIIIIII", data, phoff + i * phentsize
            )
            if p_type != 1:
                continue
            if p_flags & 1:
                code = max(code, p_offset + p_filesz)
            else:
                low = p_vaddr if low is None else min(low, p_vaddr)
                high = max(high, p_vaddr + p_memsz)
        psram = (code + PAGE - 1) // PAGE * PAGE + (high - low if low is not None else 0)
        return (len(data) + PAGE - 1) // PAGE * PAGE, psram, 0
    data_start, data_end, code_end = None, 0, 0
    for i in range(phnum):
        p_type, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, _flags, _align = struct.unpack_from(
            "<IIIIIIII", data, phoff + i * phentsize
        )
        if p_type == 2:
            for j in range(p_offset, p_offset + p_filesz, 8):
                tag, value = struct.unpack_from("<iI", data, j)
                if tag == 22 or (tag == 30 and value & 4):
                    raise SystemExit(f"component_as_lib: {so.name} needs relocations in its code")
                if tag == 0:
                    break
        if p_type != 1:
            continue
        if p_vaddr >= DATA_WINDOW:
            data_start = p_vaddr if data_start is None else min(data_start, p_vaddr)
            data_end = max(data_end, p_vaddr + p_memsz)
        elif p_offset != p_vaddr or p_memsz != p_filesz:
            raise SystemExit(f"component_as_lib: {so.name} code segment at {p_vaddr:#x} is not its file image")
        else:
            code_end = max(code_end, p_offset + p_filesz)
    if data_start is None:
        data_start = data_end = DATA_WINDOW
    internal = 0
    if shoff and shnum:
        names = struct.unpack_from("<IIIIIIIIII", data, shoff + shstrndx * shentsize)[4]
        for i in range(shnum):
            name, _type, _flags, _addr, _offset, size = struct.unpack_from("<IIIIII", data, shoff + i * shentsize)
            end = data.index(b"\0", names + name)
            if data[names + name : end].startswith((b".iram", b".dram")):
                internal += size
    flash = (max(len(data), data_end - DATA_WINDOW) + PAGE - 1) // PAGE * PAGE
    return flash, (code_end + PAGE - 1) // PAGE * PAGE + data_end - data_start, internal


DT_PLTRELSZ = 2
DT_RELA = 7
DT_RELASZ = 8
DT_JMPREL = 23
DT_RELR = 36
DT_RELACOUNT = 0x6FFFFFF9


def encode_relr(addresses):
    words, i = [], 0
    while i < len(addresses):
        start = addresses[i]
        words.append(start)
        where = start + 4
        i += 1
        while i < len(addresses):
            bitmap = 0
            while i < len(addresses) and addresses[i] - where < 31 * 4:
                bitmap |= 1 << ((addresses[i] - where) // 4 + 1)
                i += 1
            if bitmap == 0:
                break
            words.append(bitmap | 1)
            where += 31 * 4
    return words


def compact_image(src: Path, dst: Path) -> None:
    data = src.read_bytes()
    if struct.unpack_from("<H", data, 16)[0] != 3:
        dst.write_bytes(data)
        return
    phoff = struct.unpack_from("<I", data, 28)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 42)
    phdrs = [list(struct.unpack_from("<8I", data, phoff + i * phentsize)) for i in range(phnum)]
    code = [p for p in phdrs if p[0] == 1 and p[2] < DATA_WINDOW]
    segments = [p for p in phdrs if p[0] == 1 and p[2] >= DATA_WINDOW]
    if len(code) != 1 or code[0][1] != 0 or code[0][2] != 0 or len(segments) > 1 or phoff + phnum * phentsize > code[0][4]:
        dst.write_bytes(data)
        return
    code = code[0]
    text = bytearray(data[: code[4]])
    segment = segments[0] if segments else None
    blob = bytearray(data[segment[1] : segment[1] + segment[4]]) if segment else bytearray()
    dynamic = next((p for p in phdrs if p[0] == 2), None)
    if dynamic is not None and segment is not None and segment[2] <= dynamic[2] < segment[2] + segment[4]:
        start = dynamic[2] - segment[2]
        entries, index = [], 0
        while start + 8 * index + 8 <= len(blob):
            entries.append(list(struct.unpack_from("<iI", blob, start + 8 * index)))
            index += 1
            if entries[-1][0] == 0:
                break
        tags = {entry[0]: entry for entry in entries}
        if DT_RELA in tags and DT_RELASZ in tags and DT_RELACOUNT in tags:
            rela, size = tags[DT_RELA][1], tags[DT_RELASZ][1]
            if rela + size == len(text):
                keep, relative = [], []
                for k in range(size // 12):
                    offset, info, addend = struct.unpack_from("<IIi", text, rela + 12 * k)
                    place = offset - segment[2]
                    if info & 0xFF == 3 and offset % 4 == 0 and 0 <= place and place + 4 <= len(blob):
                        struct.pack_into("<I", blob, place, addend & 0xFFFFFFFF)
                        target = addend & 0xFFFFFFFF
                        if target < code[5] or segment[2] <= target < segment[2] + segment[5]:
                            relative.append(offset)
                    else:
                        keep.append((offset, info, addend))
                words = encode_relr(sorted(set(relative)))
                text = text[:rela] + b"".join(struct.pack("<IIi", *entry) for entry in keep)
                tags[DT_RELASZ][1] = len(keep) * 12
                if DT_JMPREL in tags and DT_PLTRELSZ in tags and rela <= tags[DT_JMPREL][1] < rela + size:
                    tags[DT_PLTRELSZ][1] = 0
                tags[DT_RELACOUNT][0] = DT_RELR
                tags[DT_RELACOUNT][1] = len(text)
                text += struct.pack("<I", len(words)) + b"".join(struct.pack("<I", w) for w in words)
                for index, entry in enumerate(entries):
                    struct.pack_into("<iI", blob, start + 8 * index, *entry)
    data_offset = (len(text) + 3) // 4 * 4
    for p in phdrs:
        if p is code:
            p[4] = p[5] = len(text)
        elif p is segment:
            p[1] = data_offset
        elif p is dynamic and segment is not None:
            p[1] = data_offset + (dynamic[2] - segment[2])
        else:
            p[1] = 0
            p[4] = 0
    for i, p in enumerate(phdrs):
        struct.pack_into("<8I", text, phoff + i * phentsize, *p)
    struct.pack_into("<I", text, 32, 0)
    struct.pack_into("<HH", text, 48, 0, 0)
    dst.write_bytes(bytes(text) + b"\0" * (data_offset - len(text)) + bytes(blob))


def source_roots(source_dir: Path):
    return [source_dir / "components-src", *sorted((source_dir / "component_libs").glob("*/pass/components-src")),
            source_dir / "managed_components", source_dir / "components"]


def lib_dir(item, source_dir: Path):
    if item.get("override_path") and Path(item["override_path"]).is_dir():
        return Path(item["override_path"]).resolve()
    name = item["lib"].replace("/", "__")
    for root in source_roots(source_dir):
        if (root / name).is_dir():
            return (root / name).resolve()
    raise SystemExit(f"component_as_lib: lib {item['lib']} not found under {source_dir}")


LIB_GLUE = "\n".join([
    '__attribute__((visibility("hidden"))) void *__dso_handle = &__dso_handle;',
    "MODULE_EXPORT uint32_t module_init(const module_host_api_t *host) {",
    "  return host != NULL && host->abi_version == ESPHOME_MODULE_ABI_VERSION ? ESPHOME_MODULE_ABI_VERSION : 0;",
    "}",
    "MODULE_EXPORT uint32_t module_stop(void) { return 1; }",
    "MODULE_EXPORT void module_deinit(void) {}",
    "",
])


def lib_glue(abi_header: Path) -> str:
    return f'#include "{abi_header.as_posix()}"\n' + LIB_GLUE


CACHE_SAFE_OPTIONS = {
    "espressif/esp_video": (
        "CAM_CTLR_MIPI_CSI_ISR_CACHE_SAFE",
        "CAM_CTLR_ISP_DVP_ISR_CACHE_SAFE",
        "CAM_CTLR_DVP_CAM_ISR_CACHE_SAFE",
    ),
}


def iram_as_code(item, binary_dir: Path) -> bool:
    options = CACHE_SAFE_OPTIONS.get(item["lib"])
    if options is None:
        return False
    config = json.loads((binary_dir / "config" / "sdkconfig.json").read_text(encoding="utf-8"))
    return not any(config.get(option) for option in options)


def prepare_lib(item, source_dir: Path, binary_dir: Path, cc):
    root = lib_dir(item, source_dir)
    arch = idf_target(binary_dir)
    archives = [path for path in sorted(root.rglob("*.a")) if arch in path.parts]
    if archives:
        return None
    obj_dir = source_dir / "component_libs" / f"{item['package']}.obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    objects = []
    jobs = []
    cxx = None
    for index, entry in enumerate(cc):
        source = Path(entry.get("file", ""))
        if not source.is_absolute():
            source = Path(entry.get("directory", "")) / source
        try:
            source.resolve().relative_to(root)
        except ValueError:
            continue
        args = command(entry)
        if cxx is None and Path(args[0]).name.endswith("g++"):
            cxx = args[0]
        obj = obj_dir / f"{index:04d}_{source.stem}.o"
        cmd = [args[0], *strip_io(args[1:]), "-fPIC", "-c", str(source), "-o", str(obj)]
        jobs.append((cmd, entry.get("directory") or None, source, obj))
        objects.append(str(obj))
    if not objects:
        raise SystemExit(f"component_as_lib: lib {item['lib']} has no sources in compile_commands.json")
    flags_entry = donor(cc, source_dir, ".c") or donor(cc, source_dir, ".cpp")
    gcc = tool(command(flags_entry)[0], "gcc")
    abi_header = source_dir / "src" / "esphome" / "components" / "package_manager" / "module_abi.h"
    glue = source_dir / "component_libs" / f"{item['package']}.glue.c"
    write_if_changed(glue, lib_glue(abi_header))
    glue_obj = obj_dir / "glue.o"
    jobs.append(([gcc, *strip_io(command(flags_entry)[1:]), "-fPIC", "-c", str(glue), "-o", str(glue_obj)], None, glue,
                 glue_obj))
    objects.append(str(glue_obj))
    if cxx is None:
        cxx = tool(command(donor(cc, source_dir, ".cpp"))[0], "g++")
    return {"item": item, "obj_dir": obj_dir, "jobs": jobs, "objects": objects, "cxx": cxx,
            "iram_as_code": iram_as_code(item, binary_dir)}


def lib_link(build, source_dir: Path):
    obj_dir, objects, cxx = build["obj_dir"], build["objects"], build["cxx"]
    so = source_dir / "component_libs" / f"{build['item']['package']}.so"
    script = window_script(cxx, obj_dir, build["iram_as_code"])
    link = [cxx, "-shared", "-fPIC", "-nostdlib", "-nostartfiles", f"-Wl,-T,{script}", "-o", str(so), *objects]
    return link, so, obj_dir, [*objects, script]


MODULE_SYMBOLS = ("module_init", "module_loop", "module_stop", "module_deinit", "module_add", "module_ctor_ran")


def version_script(obj_dir: Path, exports) -> Path:
    path = obj_dir / "exports.map"
    names = sorted(set(exports))
    body = "".join(f"    {name};\n" for name in names)
    write_if_changed(path, "{\n" + ("  global:\n" + body if names else "") + "  local: *;\n};\n")
    return path


def managed_include_flags(source_dir: Path) -> list[str]:
    path = source_dir / "build" / "project_description.json"
    if not path.is_file():
        return []
    info = json.loads(path.read_text(encoding="utf-8")).get("build_component_info", {})
    flags = []
    for component in info.values():
        directory = component.get("dir", "")
        if "managed_components" in directory:
            flags += ["-I" + str(Path(directory) / include) for include in component.get("include_dirs", [])]
    return flags


DEFINE_LINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+).*$", re.M)
ABSOLUTE_INCLUDE = re.compile(r'^#include "(/[^"]+)"', re.M)


def defines_chain(defines: Path, seen=None) -> list[Path]:
    seen = [] if seen is None else seen
    resolved = defines.resolve()
    if resolved in seen or not resolved.is_file():
        return seen
    seen.append(resolved)
    for included in ABSOLUTE_INCLUDE.findall(resolved.read_text(encoding="utf-8")):
        defines_chain(Path(included), seen)
    return seen


@functools.lru_cache(maxsize=None)
def core_header_tests(source_root: Path) -> dict:
    tests = {}
    for header in sorted(source_root.rglob("*")):
        if header.suffix not in (".h", ".hpp", ".tcc") or not header.is_file():
            continue
        for line in header.read_text(encoding="utf-8", errors="replace").splitlines():
            condition = line.lstrip()
            if not condition.startswith("#"):
                continue
            condition = condition[1:].lstrip()
            if condition.startswith(("if", "elif")):
                for macro in re.findall(r"[A-Za-z_]\w*", condition):
                    tests.setdefault(macro, set()).add(header)
    return tests


def core_first_header(item, defines: Path, source_dir: Path):
    target = Path(item["include"]) / "package_core_first.h"
    core_defines = (source_dir / "src" / "esphome" / "core" / "defines.h").resolve()
    extra = {}
    if core_defines.is_file():
        core = set(DEFINE_LINE.findall(core_defines.read_text(encoding="utf-8")))
        for path in defines_chain(defines):
            if path == core_defines:
                continue
            for found in DEFINE_LINE.finditer(path.read_text(encoding="utf-8")):
                if found.group(1) not in core:
                    extra[found.group(1)] = found.group(0).strip()
    tests = core_header_tests((source_dir / "src").resolve()) if extra else {}
    tested = sorted(macro for macro in extra if macro in tests)
    if not tested:
        if target.is_file():
            target.unlink()
        return None
    headers = sorted({header for macro in tested for header in tests[macro]})
    write_if_changed(
        target,
        "\n".join(
            [
                "#pragma once",
                f'#include "{defines.resolve().as_posix()}"',
                *(f"#undef {macro}" for macro in tested),
                *(f'#include "{header.as_posix()}"' for header in headers),
                *(extra[macro] for macro in tested),
                "",
            ]
        ),
    )
    return target


def prepare_package(item, source_dir: Path, cc):
    cpp_entry = donor(cc, source_dir, ".cpp")
    if cpp_entry is None:
        raise SystemExit("component_as_lib: no C++ compile command to take the flags from")
    cxx_args = command(cpp_entry)
    cxx = cxx_args[0]
    managed = managed_include_flags(source_dir)
    cxx_flags = ["-I" + item["include"], *strip_io(cxx_args[1:]), *managed]
    c_entry = donor(cc, source_dir, ".c")
    c_flags = ["-I" + item["include"], *strip_io(command(c_entry)[1:]), *managed] if c_entry else None
    gcc = tool(cxx, "gcc")
    sources = []
    source_root = Path(item.get("sources", source_dir / "src"))
    if "sources" in item:
        cxx_flags.insert(1, "-I" + str(source_root))
        if c_flags is not None:
            c_flags.insert(1, "-I" + str(source_root))
    for component in [*item["components"], *(["package_manager"] if item.get("manager_api") else [])]:
        directory = source_root / "esphome" / "components" / component
        if directory.is_dir():
            sources += sorted(p for p in directory.rglob("*") if p.suffix in (".cpp", ".c"))
    sources.append(Path(item["glue"]))
    obj_dir = source_dir / "component_libs" / f"{item['package']}.obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    objects = []
    jobs = []
    defines = Path(item["include"]) / "esphome" / "core" / "defines.h"
    defines_time = 0.0
    if defines.is_file():
        core_first = core_first_header(item, defines, source_dir)
        cxx_flags += ["-include", str(core_first or defines)]
        if c_flags is not None:
            c_flags += ["-include", str(defines)]
        chain = [defines]
        for included in re.findall(r'^#include "(/[^"]+)"', defines.read_text(encoding="utf-8"), re.M):
            if Path(included).is_file():
                chain.append(Path(included))
        if core_first is not None:
            chain.append(core_first)
        defines_time = max(path.stat().st_mtime for path in chain)
    for index, source in enumerate(sources):
        obj = obj_dir / f"{index:03d}_{source.stem}.o"
        if obj.is_file() and obj.stat().st_mtime < defines_time:
            obj.unlink()
        if source.suffix == ".c":
            if c_flags is None:
                raise SystemExit(f"component_as_lib: no C compile command for {source}")
            cmd = [gcc, *c_flags, "-fPIC", "-c", str(source), "-o", str(obj)]
        else:
            cmd = [cxx, *cxx_flags, "-fPIC", "-c", str(source), "-o", str(obj)]
        jobs.append((cmd, None, source, obj))
        objects.append(str(obj))
    return {"item": item, "obj_dir": obj_dir, "jobs": jobs, "objects": objects, "cxx": cxx}


def package_link(build, source_dir: Path, exports=None):
    obj_dir, objects, cxx = build["obj_dir"], build["objects"], build["cxx"]
    package = build["item"]["package"]
    so = source_dir / "component_libs" / (f"{package}.so" if exports is not None else f"{package}.first.so")
    script = window_script(cxx, obj_dir)
    link = [cxx, "-shared", "-fPIC", "-nostdlib", "-nostartfiles", "-Wl,--gc-sections", f"-Wl,-T,{script}",
            "-Wl,-z,max-page-size=16", "-Wl,-z,common-page-size=16", "-o", str(so), *objects]
    inputs = [*objects, script]
    if exports is not None:
        version = version_script(obj_dir, exports)
        link.insert(-len(objects) - 2, f"-Wl,--version-script={version}")
        inputs.append(version)
    return link, so, obj_dir, inputs


def tar_gz(members):
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode="wb", mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            for name, data in members:
                info = tarfile.TarInfo(name)
                info.size = len(data)
                info.mode = 0o644
                tar.addfile(info, io.BytesIO(data))
    return buf.getvalue()


def ar(members):
    out = bytearray(b"!<arch>\n")
    for name, data in members:
        out += f"{name + '/':<16}{0:<12}{0:<6}{0:<6}{100644:<8}{len(data):<10}`\n".encode("ascii")
        out += data
        if len(data) % 2:
            out += b"\n"
    return bytes(out)


def idf_target(binary_dir: Path) -> str:
    sdkconfig = binary_dir / "config" / "sdkconfig.json"
    return json.loads(sdkconfig.read_text(encoding="utf-8"))["IDF_TARGET"]


def check_depends(item) -> None:
    tokens = [dep.replace("-", "_") for dep in item.get("depends", [])]
    extra = []
    for feature in filter(None, item.get("features", "").split(";")):
        for token in filter(None, feature.split("=")[3].split(",")):
            if token not in tokens and token not in extra:
                extra.append(token)
    used = len(",".join(tokens)) + (1 + len(",".join(extra)) if extra else 0)
    if used > STORE_DEPENDS_MAX:
        raise SystemExit(f"component_as_lib: package {item['package']}: its dependencies with all features need "
                         f"{used} characters, the package store holds {STORE_DEPENDS_MAX}")


def depend_closure(names, by_package, alternatives: bool):
    seen, todo = set(), list(names)
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        for token in by_package.get(name, {}).get("depends", []):
            if "|" not in token or alternatives:
                todo += token.replace("-", "_").split("|")
    return seen


def optional_symbols(item, needs, exported, by_package):
    optional = set(item.get("optional", []))
    if not optional:
        return set()
    certain = {token.replace("-", "_") for token in item.get("depends", []) if "|" not in token} - optional
    hard = set().union(*(exported.get(name, set()) for name in depend_closure(certain, by_package, False)))
    soft = set().union(*(exported.get(name, set()) for name in depend_closure(optional, by_package, True)))
    return {name for name in needs if name in soft and name not in hard}


def weaken_symbols(path: Path, names) -> None:
    if not names:
        return
    data = bytearray(path.read_bytes())
    sections = elf_sections(data, 0)
    for _name, kind, offset, size, link in sections:
        if kind != SHT_DYNSYM:
            continue
        strings = sections[link][2]
        for at in range(offset, offset + size, 16):
            name, _value, _size, info, _other, shndx = struct.unpack_from("<IIIBBH", data, at)
            start = strings + name
            if shndx == 0 and data[start : data.find(b"\0", start)].decode("latin-1") in names:
                data[at + 12] = (STB_WEAK << 4) | (info & 0xF)
    path.write_bytes(bytes(data))


def write_ipk(item, so: Path, needs, arch: str, out_dir: Path, internal=None) -> Path:
    name = item["package"]
    package = name.replace("_", "-").lower()
    data = so.read_bytes()
    flash, psram, iram = layout(so)
    if internal is not None:
        iram = internal
    file_name = f"{name}.so"
    control = (
        f"Package: {package}\n"
        f"Version: {item['version']}\n"
        f"Architecture: {arch}\n"
        f"Installed-Size: {len(data)}\n"
        f"Description: {item.get('title') or 'ESPHome package ' + name}\n"
        f"Section: {item.get('section') or ('Libraries' if name.startswith(('lib_', 'comp_')) else 'Apps')}\n"
        f"ESPHome-ABI: {item['abi']}\n"
        f"ESPHome-Flash: {flash}\n"
        f"ESPHome-PSRAM: {psram}\n"
        f"ESPHome-IRAM: {iram}\n"
        + (f"Depends: {', '.join(item['depends'])}\n" if item.get("depends") else "")
        + (f"ESPHome-Features: {item['features']}\n" if item.get("features") else "")
        + ("ESPHome-Load: on-demand\n" if item.get("on_demand") else "")
        + (f"ESPHome-Icon: {ord(item['icon']):X}\n" if item.get("icon") else "")
    ).encode("ascii")
    sums = f"{hashlib.sha256(data).hexdigest()}  ./{file_name}\n".encode("ascii")
    optional_ids = set(item.get("optional_ids", []))
    ids = [entry for entry in item["ids"] if entry.split(" ")[0] not in optional_ids]
    control_tar = tar_gz(
        [
            ("./control", control),
            ("./sha256sums", sums),
            ("./needs", ("\n".join(needs) + "\n").encode("ascii")),
            ("./ids", ("\n".join(ids) + "\n").encode("ascii")),
            ("./options", ("\n".join(item.get("options", [])) + "\n").encode("utf-8")),
        ]
    )
    data_tar = tar_gz([(f"./{file_name}", data)])
    ipk = out_dir / f"{package}_{item['version']}_{arch}.ipk"
    ipk.write_bytes(ar([("debian-binary", b"2.0\n"), ("control.tar.gz", control_tar), ("data.tar.gz", data_tar)]))
    return ipk


def object_path(entry):
    out = entry.get("output")
    if not out:
        args = command(entry)
        out = args[args.index("-o") + 1] if "-o" in args[:-1] else None
    if not out:
        return None
    path = Path(out)
    if not path.is_absolute():
        path = Path(entry.get("directory", "")) / path
    return path.resolve()


def prebuilt_archives(source_dir: Path, binary_dir: Path):
    arch = idf_target(binary_dir)
    found = []
    for root in source_roots(source_dir):
        if root.is_dir():
            found += [path for path in sorted(root.rglob("*.a")) if arch in path.parts]
    return found


def archive_index(nm: str, binary_dir: Path, cc, source_dir: Path):
    by_name = {}
    for index, entry in enumerate(cc):
        obj = object_path(entry)
        if obj is not None:
            by_name.setdefault(obj.name, []).append((obj, index))
    defs, undefined = {}, {}
    line_re = re.compile(r"^(.*)\[(.*)\]: (\S+) (\S)")
    built = sorted((binary_dir / "esp-idf").rglob("*.a"))
    prebuilt = set(prebuilt_archives(source_dir, binary_dir))
    for archive in [*built, *sorted(prebuilt)]:
        root = archive.parent.resolve()
        result = subprocess.run([nm, "-A", "-P", str(archive)], capture_output=True, text=True)
        for line in result.stdout.splitlines():
            match = line_re.match(line)
            if match is None:
                continue
            member, name, kind = match.group(2), match.group(3), match.group(4)
            key = (str(archive), member)
            if kind in "Uwv":
                undefined.setdefault(key, set()).add(name)
                continue
            if not kind.isupper() or not IDENT.match(name):
                continue
            if name in defs and defs[name][3] not in "WV":
                continue
            sources = [i for obj, i in by_name.get(member, []) if obj.is_relative_to(root)]
            source = sources[0] if len(sources) == 1 and archive not in prebuilt else None
            defs[name] = (str(archive), member, source, kind, archive in prebuilt)
    return defs, undefined


CORE_ONLY_ARCHIVES = ("liblvgl",)


def packageable(found) -> bool:
    return (found is not None and (found[2] is not None or found[4])
            and not Path(found[0]).name.startswith(CORE_ONLY_ARCHIVES))


def core_members(defs, core_syms):
    return {(found[0], found[1]) for name, found in defs.items() if name in core_syms}


def internal_placements(binary_dir: Path):
    sections = binary_dir / "esp-idf" / "esp_system" / "ld" / "sections.ld"
    found = []
    if not sections.is_file():
        return found
    internal = False
    for line in sections.read_text(encoding="utf-8", errors="replace").splitlines():
        head = re.match(r"^  (\.\S+)\s*(\(NOLOAD\))?\s*:", line)
        if head is not None:
            internal = not head.group(1).startswith(".flash")
            continue
        if internal:
            found += re.findall(r"\*(lib[\w.+-]*\.a):([\w.+-]*)", line)
    return found


def pin_check(binary_dir: Path):
    placements = internal_placements(binary_dir)
    cache = {}

    def sections_of(archive):
        if archive not in cache:
            with mapped(archive) as data:
                cache[archive] = {member for member, base in archive_members(data) if object_pinned(data, base)}
        return cache[archive]

    def pinned(archive, member):
        name = Path(archive).name
        if any(lib == name and member.startswith(obj) for lib, obj in placements):
            return True
        return member in sections_of(archive)

    return pinned


def flash_only(defs, undefined, pinned, root, core_syms=frozenset()):
    seen, queue = set(), [root]
    while queue:
        name = queue.pop()
        if name in core_syms:
            continue
        found = defs.get(name)
        if found is None:
            continue
        if not packageable(found):
            return False
        key = (found[0], found[1])
        if key in seen:
            continue
        if pinned(*key):
            return False
        seen.add(key)
        queue += undefined.get(key, ())
    return True


def core_elf(binary_dir: Path) -> Path:
    description = json.loads((binary_dir / "project_description.json").read_text(encoding="utf-8"))
    return binary_dir / description["app_elf"]


def merged_groups(groups, edges):
    order, low, stack, on_stack, result = {}, {}, [], set(), []

    def visit(node):
        order[node] = low[node] = len(order)
        stack.append(node)
        on_stack.add(node)
        for other in edges.get(node, ()):
            if other not in order:
                visit(other)
                low[node] = min(low[node], low[other])
            elif other in on_stack:
                low[node] = min(low[node], order[other])
        if low[node] == order[node]:
            component = []
            while True:
                top = stack.pop()
                on_stack.discard(top)
                component.append(top)
                if top == node:
                    break
            result.append(sorted(component))

    for node in sorted(groups):
        if node not in order:
            visit(node)
    return result


WINDOW_BASE = 0x4A000000
CORE_WINDOW_BASE = 0x4A800000
WINDOW_LIMIT = 0x4B000000
MMU_PAGE = 0x10000


def window_linker_script(window: int) -> str:
    return "\n".join([
        "ENTRY(package_window)",
        "PHDRS { code PT_LOAD FILEHDR PHDRS FLAGS(5); data PT_LOAD FLAGS(6); }",
        "SECTIONS {",
        f"  . = {window:#x} + SIZEOF_HEADERS;",
        "  .text : { KEEP(*(.window_descriptor)) *(.text .text.* .literal .literal.*) } :code",
        "  .rodata : { *(.rodata .rodata.* .srodata .srodata.* .sdata2 .sdata2.*) } :code",
        "  .init_array : { __window_init_start = .; KEEP(*(SORT(.init_array.*))) KEEP(*(.init_array))"
        " __window_init_end = .; } :code",
        "  . = ALIGN(0x10000);",
        "  .data : { *(.data .data.* .sdata .sdata.*) } :data",
        "  .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) } :data",
        "  /DISCARD/ : { *(.eh_frame .eh_frame_hdr .comment .note .note.* .riscv.attributes .debug*) }",
        "}",
        "",
    ])


def window_glue(abi_header: Path, window_header: Path, exports) -> str:
    lines = [
        f'#include "{abi_header.as_posix()}"',
        f'#include "{window_header.as_posix()}"',
        '__attribute__((visibility("hidden"))) void *__dso_handle = &__dso_handle;',
        "extern void (*const __window_init_start[])(void);",
        "extern void (*const __window_init_end[])(void);",
    ]
    lines += [f'extern char window_export_{i}[] __asm__("{name}");' for i, name in enumerate(exports)]
    lines.append("static const package_window_export_t window_exports[] = {")
    lines += [f'  {{"{name}", window_export_{i}}},' for i, name in enumerate(exports)] or ["  {0, 0},"]
    lines += [
        "};",
        "static uint32_t window_init(const void *host) {",
        "  const module_host_api_t *api = (const module_host_api_t *) host;",
        "  return api != 0 && api->abi_version == ESPHOME_MODULE_ABI_VERSION ? ESPHOME_MODULE_ABI_VERSION : 0;",
        "}",
        "static uint32_t window_stop(void) { return 1; }",
        "static void window_deinit(void) {}",
        '__attribute__((used, section(".window_descriptor"))) const package_window_t package_window = {',
        "  PACKAGE_WINDOW_MAGIC, ESPHOME_MODULE_ABI_VERSION, window_init, window_stop, window_deinit,",
        f"  __window_init_start, __window_init_end, window_exports, {len(exports)}u,",
        "};",
        "",
    ]
    return "\n".join(lines)


def segments_end(path: Path) -> int:
    data = path.read_bytes()
    phoff = struct.unpack_from("<I", data, 28)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 42)
    end = 0
    for i in range(phnum):
        p_type, _offset, p_vaddr, _paddr, _filesz, p_memsz = struct.unpack_from("<IIIIII", data, phoff + i * phentsize)
        if p_type == 1:
            end = max(end, p_vaddr + p_memsz)
    return end


def build_windows(source_dir: Path, binary_dir: Path, cc, nm: str, core: Path, defs, undefined, groups, source_of,
                  missing_of, wanted, owner, abi):
    if not groups:
        return []
    libs = source_dir / "component_libs"
    cpp_entry = donor(cc, source_dir, ".cpp")
    c_entry = donor(cc, source_dir, ".c")
    cxx = command(cpp_entry)[0]
    gcc = tool(cxx, "gcc")
    ar_tool = tool(cxx, "ar")
    c_flags = strip_io(command(c_entry)[1:]) if c_entry else strip_io(command(cpp_entry)[1:])
    headers = source_dir / "src" / "esphome" / "components" / "package_manager"
    needed = set()
    for names in missing_of.values():
        needed |= set(names)
    for key in wanted:
        needed |= set(undefined.get(key, ()))
    window = WINDOW_BASE
    built = []
    for group in groups:
        members = set(group)
        stems = sorted({Path(archive).stem.removeprefix("lib") for archive, _member in group})
        name = lib_package_name("_".join(stems))
        obj_dir = libs / f"{name}.obj"
        obj_dir.mkdir(parents=True, exist_ok=True)
        objects, digest = [], hashlib.sha256()
        for archive, member in group:
            digest.update(f"{archive}:{member}\n".encode())
            if (archive, member) in source_of:
                objects.append(str(object_path(cc[source_of[(archive, member)]])))
                continue
            target = obj_dir / Path(archive).stem
            target.mkdir(exist_ok=True)
            result = subprocess.run([ar_tool, "x", archive, member], cwd=target, capture_output=True, text=True)
            if result.returncode != 0:
                raise SystemExit(f"component_as_lib: extracting {member} from {archive} failed:\n{result.stderr}")
            objects.append(str(target / member))
        exports = sorted(n for n in needed if n in defs and (defs[n][0], defs[n][1]) in members)
        glue = libs / f"{name}.window.c"
        write_if_changed(glue, window_glue(headers / "module_abi.h", headers / "package_window.h", exports))
        glue_obj = obj_dir / "window.o"
        compile_all([([gcc, *c_flags, "-c", str(glue), "-o", str(glue_obj)], None, glue, glue_obj)], obj_dir)
        script = obj_dir / "window.ld"
        write_if_changed(script, window_linker_script(window))
        so = libs / f"{name}.so"
        link = [cxx, "-nostdlib", "-nostartfiles", "-static", "-Wl,--gc-sections", "-Wl,--no-relax",
                f"-Wl,-T,{script}", f"-Wl,--just-symbols={core}", "-o", str(so), *objects, str(glue_obj)]
        result = subprocess.run(link, capture_output=True, text=True)
        if result.returncode != 0:
            raise SystemExit(f"component_as_lib: link window {so.name} failed:\n{failure(obj_dir, so, result.stderr)}")
        end = (segments_end(so) + MMU_PAGE - 1) // MMU_PAGE * MMU_PAGE
        if end > CORE_WINDOW_BASE:
            raise SystemExit(f"component_as_lib: package windows exceed {WINDOW_BASE:#x}-{CORE_WINDOW_BASE:#x}")
        print(f"component_as_lib: window package {name} at {window:#x}-{end:#x} ({len(group)} members, "
              f"{len(exports)} exports)")
        window = end
        write_if_changed(libs / f"{name}.needs", "\n")
        for symbol in exports:
            owner.setdefault(symbol, name)
        built.append({
            "package": name,
            "version": "0+" + digest.hexdigest()[:8],
            "title": "Library " + ", ".join(stems),
            "ids": [],
            "options": [],
            "abi": abi,
            "depends": [],
        })
    return built


def write_file_ipk(item, files, arch: str, out_dir: Path, psram: int) -> Path:
    package = item["package"].replace("_", "-").lower()
    control = (
        f"Package: {package}\n"
        f"Version: {item['version']}\n"
        f"Architecture: {arch}\n"
        f"Installed-Size: {sum(len(data) for _name, data in files)}\n"
        f"Description: {item.get('title') or package}\n"
        f"Section: {item.get('section', 'Apps')}\n"
        f"ESPHome-ABI: {item['abi']}\n"
        f"ESPHome-Install: file\n"
        f"ESPHome-PSRAM: {psram}\n"
        + (f"Depends: {', '.join(item['depends'])}\n" if item.get("depends") else "")
    ).encode("ascii")
    sums = "".join(f"{hashlib.sha256(data).hexdigest()}  ./{name}\n" for name, data in files).encode("ascii")
    control_tar = tar_gz([
        ("./control", control),
        ("./sha256sums", sums),
        ("./needs", b"\n"),
        ("./ids", b"\n"),
        ("./options", b"\n"),
    ])
    data_tar = tar_gz([(f"./{name}", data) for name, data in files])
    ipk = out_dir / f"{package}_{item['version']}_{arch}.ipk"
    ipk.write_bytes(ar([("debian-binary", b"2.0\n"), ("control.tar.gz", control_tar), ("data.tar.gz", data_tar)]))
    return ipk


def build_core_files(source_dir: Path, binary_dir: Path, cc, files, core: Path, arch: str, out_dir: Path):
    if not files:
        return
    libs = source_dir / "component_libs"
    c_entry = donor(cc, source_dir, ".c") or donor(cc, source_dir, ".cpp")
    c_flags = strip_io(command(c_entry)[1:])
    gcc = tool(command(c_entry)[0], "gcc")
    cxx = tool(command(c_entry)[0], "g++")
    strip = tool(command(c_entry)[0], "strip")
    arch_flags = [flag for flag in expand_responses(c_flags)
                  if flag.startswith(("-march", "-mabi", "-mcmodel", "-specs", "--specs"))]
    archives = [str(path) for path in sorted((binary_dir / "esp-idf").rglob("*.a"))]
    headers = source_dir / "src" / "esphome" / "components" / "package_manager"
    window = CORE_WINDOW_BASE
    for item in files:
        if "core" not in item:
            continue
        name = item["package"]
        split = json.loads((libs / f"{name}.core.json").read_text(encoding="utf-8"))
        obj_dir = libs / f"{name}.obj"
        obj_dir.mkdir(parents=True, exist_ok=True)
        export = item["core"]["export"]
        glue = libs / f"{name}.window.c"
        write_if_changed(glue, window_glue(headers / "module_abi.h", headers / "package_window.h",
                                           [export, *item["core"].get("hooks", [])]))
        glue_obj = obj_dir / "window.o"
        compile_all([([gcc, *c_flags, "-c", str(glue), "-o", str(glue_obj)], None, glue, glue_obj)], obj_dir)
        script = obj_dir / "window.ld"
        write_if_changed(script, window_linker_script(window))
        so = libs / f"{name}.so"
        link = [cxx, *arch_flags, "-nostdlib", "-nostartfiles", "-static", "-Wl,--gc-sections", "-Wl,--no-relax",
                "-Wl,--allow-multiple-definition", "-T", str(script), f"-Wl,--just-symbols={core}", "-o", str(so),
                *split["code"], str(glue_obj), "-Wl,--start-group", *archives, "-lstdc++", "-lm", "-lc", "-lgcc",
                "-Wl,--end-group"]
        result = subprocess.run(link, capture_output=True, text=True)
        if result.returncode != 0:
            raise SystemExit(f"component_as_lib: link core {so.name} failed:\n{failure(obj_dir, so, result.stderr)}")
        end = (segments_end(so) + MMU_PAGE - 1) // MMU_PAGE * MMU_PAGE
        if end > WINDOW_LIMIT:
            raise SystemExit(f"component_as_lib: core windows exceed {CORE_WINDOW_BASE:#x}-{WINDOW_LIMIT:#x}")
        stripped = libs / f"{name}.stripped.so"
        result = subprocess.run([strip, "--strip-all", "-o", str(stripped), str(so)], capture_output=True, text=True)
        if result.returncode != 0:
            raise SystemExit(f"component_as_lib: strip {so.name} failed:\n{result.stderr[-2000:]}")
        image = stripped.read_bytes()
        _flash, psram, _iram = layout(stripped)
        item["version"] = "0+" + hashlib.sha256(image).hexdigest()[:8]
        payload = [(item["core"]["file"], image)]
        payload += [(file_name, Path(path).read_bytes()) for file_name, path in sorted(item.get("files", {}).items())]
        ipk = write_file_ipk(item, payload, arch, out_dir, psram)
        print(f"component_as_lib: core {name} {item['version']} at {window:#x}-{end:#x} "
              f"({len(split['code'])} objects, {len(split['internal'])} kept in the firmware, file {len(image)} B, "
              f"PSRAM {psram}) -> {ipk}")
        window = end


def build_lib_packages(source_dir: Path, binary_dir: Path, cc, nm: str, items, provided, abi):
    libs = source_dir / "component_libs"
    core = core_elf(binary_dir)
    core_syms = set(global_symbols(nm, core))
    defs, undefined = archive_index(nm, binary_dir, cc, source_dir)
    in_core = core_members(defs, core_syms)

    def packaged(name):
        found = defs.get(name)
        return (name not in core_syms and name not in provided and packageable(found)
                and (found[0], found[1]) not in in_core)

    def key_of(name):
        return defs[name][0], defs[name][1]

    members = {}
    links = {}
    queue = []
    missing_of = {}
    for item in items:
        needs_file = libs / f"{item['package']}.needs"
        needs = needs_file.read_text(encoding="utf-8").split() if needs_file.is_file() else []
        missing_of[item["package"]] = sorted(name for name in needs if packaged(name))
        queue += missing_of[item["package"]]
    while queue:
        key = key_of(queue.pop())
        if key in members:
            continue
        members[key] = True
        for name in undefined.get(key, ()):
            if packaged(name):
                other = key_of(name)
                links.setdefault(key, set()).add(other)
                links.setdefault(other, set()).add(key)
                queue.append(name)
    if not members:
        return []
    prebuilt_keys = {(found[0], found[1]) for found in defs.values() if found[4]}
    prebuilt_members = {key for key in members if key in prebuilt_keys}
    window_groups, seen = [], set()
    for start in sorted(prebuilt_members):
        if start in seen:
            continue
        group, todo = set(), [start]
        while todo:
            key = todo.pop()
            if key in group:
                continue
            group.add(key)
            todo += list(links.get(key, ()))
        seen |= group
        window_groups.append(sorted(group))
    windowed = set().union(*window_groups) if window_groups else set()
    source_of = {}
    for found in defs.values():
        if found[2] is not None:
            source_of[(found[0], found[1])] = found[2]
    wanted = {key: source_of[key] for key in members if key not in windowed}
    owner = {}
    built = build_windows(source_dir, binary_dir, cc, nm, core, defs, undefined, window_groups, source_of,
                          missing_of, wanted, owner, abi)
    if not wanted:
        for item in items:
            extra = {owner[n].replace("_", "-") for n in missing_of.get(item["package"], []) if n in owner}
            item["depends"] = [*item.get("depends", []), *sorted(extra - set(item.get("depends", [])))]
        return built
    archives = {}
    for archive, member in wanted:
        archives.setdefault(archive, []).append(member)
    edges = {}
    for (archive, member) in wanted:
        for name in undefined.get((archive, member), ()):
            if packaged(name) and defs[name][0] != archive:
                edges.setdefault(archive, set()).add(defs[name][0])
    cpp_entry = donor(cc, source_dir, ".cpp")
    c_entry = donor(cc, source_dir, ".c")
    cxx = command(cpp_entry)[0]
    gcc = tool(cxx, "gcc")
    c_flags = strip_io(command(c_entry)[1:]) if c_entry else strip_io(command(cpp_entry)[1:])
    abi_header = source_dir / "src" / "esphome" / "components" / "package_manager" / "module_abi.h"
    demanded = set()
    for names in missing_of.values():
        demanded |= set(names)
    groups = list(merged_groups(archives, edges))
    group_of = {(archive, member): index for index, group in enumerate(groups) for archive in group
                for member in archives[archive]}
    for key in wanted:
        demanded |= {name for name in undefined.get(key, ()) if name in defs and key_of(name) in group_of
                     and group_of[key_of(name)] != group_of[key]}
    for group in groups:
        group_keys = {(archive, member) for archive in group for member in archives[archive]}
        lib_exports = {n for n in demanded if n in defs and key_of(n) in group_keys} | set(MODULE_SYMBOLS)
        stems = [Path(archive).stem.removeprefix("lib") for archive in group]
        name = lib_package_name("_".join(stems))
        obj_dir = libs / f"{name}.obj"
        obj_dir.mkdir(parents=True, exist_ok=True)
        jobs, objects, digest = [], [], hashlib.sha256()
        for archive in group:
            for member in sorted(archives[archive]):
                entry = cc[wanted[(archive, member)]]
                args = command(entry)
                source = Path(entry["file"])
                if not source.is_absolute():
                    source = Path(entry.get("directory", "")) / source
                obj = obj_dir / f"{len(objects):04d}_{member}"
                jobs.append(([args[0], *strip_io(args[1:]), "-fPIC", "-c", str(source), "-o", str(obj)],
                             entry.get("directory") or None, source, obj))
                objects.append(str(obj))
                digest.update(f"{archive}:{member}\n".encode())
        glue = libs / f"{name}.glue.c"
        write_if_changed(glue, lib_glue(abi_header))
        digest.update(LIB_GLUE.encode())
        glue_obj = obj_dir / "glue.o"
        jobs.append(([gcc, *c_flags, "-fPIC", "-c", str(glue), "-o", str(glue_obj)], None, glue, glue_obj))
        objects.append(str(glue_obj))
        compile_all(jobs, obj_dir)
        so = libs / f"{name}.so"
        script = window_script(cxx, obj_dir)
        link = [cxx, "-shared", "-fPIC", "-nostdlib", "-nostartfiles", "-Wl,--gc-sections", f"-Wl,-T,{script}",
                "-Wl,-z,max-page-size=16", "-Wl,-z,common-page-size=16",
                f"-Wl,--version-script={version_script(obj_dir, lib_exports)}",
                "-o", str(so), *objects]
        result = subprocess.run(link, capture_output=True, text=True)
        if result.returncode != 0:
            raise SystemExit(f"component_as_lib: link {so.name} failed:\n{failure(obj_dir, so, result.stderr)}")
        needs = [n for n in undefined_symbols(nm, so) if IDENT.match(n)]
        write_if_changed(libs / f"{name}.needs", "\n".join(needs) + "\n")
        for symbol in global_symbols(nm, so):
            owner.setdefault(symbol, name)
        built.append({
            "package": name,
            "version": "0+" + digest.hexdigest()[:8],
            "title": "Library " + ", ".join(stems),
            "ids": [],
            "options": [],
            "abi": abi,
            "needs_list": needs,
        })
    for lib in built:
        lib["depends"] = sorted({owner[n].replace("_", "-") for n in lib.pop("needs_list", []) if n in owner} -
                                {lib["package"].replace("_", "-")})
    for item in items:
        extra = {owner[n].replace("_", "-") for n in missing_of.get(item["package"], []) if n in owner}
        item["depends"] = [*item.get("depends", []), *sorted(extra - set(item.get("depends", [])))]
    return built


def lib_package_name(stem: str) -> str:
    return "lib_" + re.sub(r"\W", "_", stem)[:19]


def in_base(libs: Path):
    path = libs / "libs_in_base.json"
    return set(json.loads(path.read_text(encoding="utf-8"))) if path.is_file() else set()


INTERNAL_SECTIONS = (".spm", ".iram", ".dram", ".tcm", ".rtc")
FIRMWARE_SECTIONS = (*INTERNAL_SECTIONS, ".tbss", ".tdata")


def core_objects(item, cc):
    sources = item["core"]["sources"]
    found = []
    for entry in cc:
        file = Path(entry.get("file", ""))
        if not file.is_absolute():
            file = Path(entry.get("directory", "")) / file
        path = str(file.resolve())
        if any(path == source or path.startswith(source.rstrip("/\\") + os.sep) for source in sources):
            obj = object_path(entry)
            if obj is not None and obj.is_file():
                found.append(obj)
    return sorted(set(found))


def internal_object(obj: Path) -> bool:
    with mapped(obj) as data:
        return object_pinned(data, 0)


def core_split(item, cc, nm: str, libs: Path):
    objects = core_objects(item, cc)
    internal = [obj for obj in objects if internal_object(obj)]
    code = [obj for obj in objects if obj not in internal]
    defined = set()
    for obj in code:
        defined |= set(global_symbols(nm, obj))
    needs = set()
    for obj in code:
        needs |= {name for name in undefined_symbols(nm, obj) if IDENT.match(name)}
    needs -= defined
    kept = set()
    for obj in internal:
        kept |= set(global_symbols(nm, obj))
    write_if_changed(libs / f"{item['package']}.core.json",
                     json.dumps({"code": [str(obj) for obj in code], "internal": [str(obj) for obj in internal]}))
    return needs & kept


def prelink(source_dir: Path, binary_dir: Path, items):
    cc = load_compile_commands(binary_dir, source_dir)
    nm = tool(command(cc[0])[0], "nm")
    libs = source_dir / "component_libs"
    provided, thread_local, needed = set(), set(), set()
    for item in items:
        if item.get("kind") == "file" and "core" in item:
            needed |= core_split(item, cc, nm, libs)
    items = [item for item in items if item.get("kind") != "file"]
    kept_in_base = []
    builds = []
    for item in items:
        if "lib" in item:
            build = prepare_lib(item, source_dir, binary_dir, cc)
            if build is None:
                kept_in_base.append(item["package"])
                print(f"component_as_lib: lib {item['lib']} ships prebuilt archives that are not position independent: "
                      "kept in base until the installer relocates package code")
                continue
        else:
            build = prepare_package(item, source_dir, cc)
        builds.append(build)
    compile_groups([(build["obj_dir"], build["jobs"]) for build in builds])
    links = [lib_link(build, source_dir) if "lib" in build["item"] else package_link(build, source_dir)
             for build in builds]
    link_all(links)
    first = {}
    for build, (_link, so, _obj_dir, _inputs) in zip(builds, links):
        first[build["item"]["package"]] = (build, so, set(undefined_symbols(nm, so)), set(global_symbols(nm, so)))
    final = []
    for package, (build, so, needs_first, defined) in first.items():
        if "lib" not in build["item"]:
            others = set()
            for other, entry in first.items():
                if other != package:
                    others |= entry[2]
            final.append(package_link(build, source_dir, (defined & others) | (defined & set(MODULE_SYMBOLS))))
    link_all(final)
    by_lib, by_package = set(), set()
    for build, *_rest in first.values():
        item = build["item"]
        so = libs / f"{item['package']}.so"
        needs = [name for name in undefined_symbols(nm, so) if IDENT.match(name)]
        write_if_changed(libs / f"{item['package']}.needs", "\n".join(needs) + "\n")
        provided |= set(global_symbols(nm, so, absolute=False))
        thread_local |= thread_local_symbols(so)
        needed |= set(needs)
        (by_lib if "lib" in item else by_package).update(needs)
    write_if_changed(libs / "libs_in_base.json", json.dumps(kept_in_base))
    names = sorted(needed - provided - thread_local)
    write_if_changed(libs / "table_names.json", json.dumps(names))
    write_if_changed(libs / "lib_only_names.json", json.dumps(sorted(set(names) & (by_lib - by_package))))
    symbol_table(source_dir, names)


def toolchain_symbols(compiler: str, nm: str, cc) -> set:
    arch = [flag for flag in command(cc[0])[1:] if flag.startswith(("-march=", "-mabi="))]
    found = set()
    for library in ("libc.a", "libm.a", "libgcc.a", "libstdc++.a"):
        located = subprocess.run([compiler, *arch, f"-print-file-name={library}"], capture_output=True, text=True)
        path = located.stdout.strip()
        if not Path(path).is_file():
            continue
        listed = subprocess.run([nm, "-g", "--defined-only", path], capture_output=True, text=True)
        for line in listed.stdout.splitlines():
            fields = line.split()
            if len(fields) >= 2 and len(fields[-2]) == 1:
                found.add(fields[-1])
    return found


def table(source_dir: Path, binary_dir: Path):
    libs = source_dir / "component_libs"
    names_file = libs / "table_names.json"
    if not names_file.is_file():
        return
    names = json.loads(names_file.read_text(encoding="utf-8"))
    cc = load_compile_commands(binary_dir, source_dir)
    compiler = command(cc[0])[0]
    nm = tool(compiler, "nm")
    defs, undefined = archive_index(nm, binary_dir, cc, source_dir)
    pinned = pin_check(binary_dir)
    replace_table(source_dir, binary_dir, cc, compiler, names, set(names))
    probe = probe_core(binary_dir, libs)
    core_syms = set(global_symbols(nm, probe)) if probe is not None else set()
    in_core = core_members(defs, core_syms)
    requested = set(names)
    thread_local = {}
    while True:
        todo = [n for n in requested if n not in core_syms and packageable(defs.get(n))
                and (defs[n][0], defs[n][1]) not in in_core]
        seen, extra = set(), set()
        while todo:
            found = defs[todo.pop()]
            key = (found[0], found[1])
            if key in seen:
                continue
            seen.add(key)
            for name in undefined.get(key, ()):
                other = defs.get(name)
                if other is None:
                    if name in core_syms:
                        extra.add(name)
                    continue
                if (other[0], other[1]) in in_core:
                    extra.add(name)
                elif packageable(other):
                    todo.append(name)
        for archive in sorted({defs[name][0] for name in extra if name in defs}):
            if archive not in thread_local:
                thread_local[archive] = thread_local_symbols(Path(archive))
            extra -= thread_local[archive]
        names = sorted(requested | extra)
        weak = {
            name
            for name in names
            if name in core_syms
            or (packageable(defs.get(name)) and (defs[name][0], defs[name][1]) not in in_core
                and flash_only(defs, undefined, pinned, name, core_syms))
        }
        linked = set()
        pulled = [(defs[name][0], defs[name][1]) for name in names if name not in weak and name in defs]
        while pulled:
            key = pulled.pop()
            if key in linked or key in in_core:
                continue
            linked.add(key)
            for name in undefined.get(key, ()):
                other = defs.get(name)
                if other is not None:
                    pulled.append((other[0], other[1]))
        if not linked:
            break
        in_core |= linked
    lib_only_file = libs / "lib_only_names.json"
    lib_only = set(json.loads(lib_only_file.read_text(encoding="utf-8"))) if lib_only_file.is_file() else set()
    dangling = {name for name in lib_only if name not in defs and name not in core_syms}
    if dangling:
        dangling -= toolchain_symbols(compiler, nm, cc)
    dangling = sorted(dangling)
    write_if_changed(libs / "lib_dangling.json", json.dumps(dangling))
    if dangling:
        print(f"component_as_lib: {len(dangling)} symbols of a library's unused code are defined nowhere, bound to 0: "
              + ", ".join(dangling))
    replace_table(source_dir, binary_dir, cc, compiler, names, weak | set(dangling))


def probe_core(binary_dir: Path, libs: Path):
    cache = (binary_dir / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    found = re.search(r"^CMAKE_MAKE_PROGRAM:[A-Z]+=(.+)$", cache, re.M)
    if found is None:
        return None
    elf = core_elf(binary_dir)
    result = subprocess.run([found.group(1).strip(), "-C", str(binary_dir), "-t", "commands", "-s", elf.name],
                            capture_output=True, text=True)
    lines = result.stdout.strip().splitlines()
    if result.returncode != 0 or not lines:
        return None
    parts = lines[-1].split(" && ")
    cwd, link = None, None
    for index, part in enumerate(parts):
        args = shlex.split(part)
        if "-o" in args and args[args.index("-o") + 1] == elf.name:
            link = args
            previous = shlex.split(parts[index - 1]) if index > 0 else []
            cwd = previous[1] if len(previous) == 2 and previous[0] == "cd" else str(binary_dir)
            break
    if link is None:
        return None
    probe = libs / "core_probe.elf"
    link[link.index("-o") + 1] = str(probe)
    fast = [link[0], "-Wl,--strip-debug", "-Wl,--no-relax",
            *(arg for arg in link[1:] if arg != "-Wl,--cref" and not arg.startswith("-Wl,--Map="))]
    result = subprocess.run(fast, cwd=cwd, capture_output=True, text=True)
    if result.returncode != 0:
        link = [f"-Wl,--Map={libs / 'core_probe.map'}" if arg.startswith("-Wl,--Map=") else arg for arg in link]
        result = subprocess.run(link, cwd=cwd, capture_output=True, text=True)
    if result.returncode != 0:
        print(f"component_as_lib: core probe link failed, the table keeps strong entries:\n{result.stderr[-1500:]}")
        return None
    return probe


def replace_table(source_dir: Path, binary_dir: Path, cc, compiler: str, names, weak):
    libs = source_dir / "component_libs"
    symbol_table(source_dir, names, weak)
    source = (libs / "component_as_lib_symbols.c").resolve()
    entry = None
    for candidate in cc:
        file = Path(candidate.get("file", ""))
        if not file.is_absolute():
            file = Path(candidate.get("directory", "")) / file
        if file.resolve() == source:
            entry = candidate
            break
    if entry is None:
        raise SystemExit("component_as_lib: no compile command for component_as_lib_symbols.c")
    obj = object_path(entry)
    result = subprocess.run(command(entry), cwd=entry.get("directory") or None, capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"component_as_lib: compile {source.name} failed:\n{result.stderr[-2000:]}")
    archives = sorted((binary_dir / "esp-idf").rglob("libpackage_manager_lib_builder.a"))
    if len(archives) != 1:
        raise SystemExit("component_as_lib: the lib builder archive was not found")
    result = subprocess.run([tool(compiler, "ar"), "rs", str(archives[0]), str(obj)], capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"component_as_lib: updating {archives[0].name} failed:\n{result.stderr[-2000:]}")


def main():
    if sys.argv[1] == "table":
        table(Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve())
        return
    prelink_mode = sys.argv[1] == "prelink"
    args = sys.argv[2:] if prelink_mode else sys.argv[1:]
    source_dir = Path(args[0]).resolve()
    binary_dir = Path(args[1]).resolve()
    global sdkconfig_stamp
    sdkconfig_stamp = hashlib.sha256((binary_dir / "config" / "sdkconfig.h").read_bytes()).hexdigest()[:16]
    libs = source_dir / "component_libs"
    manifest = libs / "manifest.json"
    items = json.loads(manifest.read_text(encoding="utf-8")) if manifest.is_file() else []
    if prelink_mode:
        prelink(source_dir, binary_dir, items)
        return
    if not items:
        return
    out_dir = binary_dir / "packages"
    out_dir.mkdir(exist_ok=True)
    arch = idf_target(binary_dir)
    cc = load_compile_commands(binary_dir, source_dir)
    strip = tool(command(cc[0])[0], "strip")
    nm = tool(command(cc[0])[0], "nm")
    base_libs = {name.replace("_", "-") for name in in_base(libs)}
    files = [item for item in items if item.get("kind") == "file"]
    items = [item for item in items if item.get("kind") != "file"]
    provided = set()
    exported = {}
    for item in items:
        so = libs / f"{item['package']}.so"
        if so.is_file():
            exported[item["package"]] = set(global_symbols(nm, so, absolute=False))
            provided |= exported[item["package"]]
    used = set()
    for item in items:
        needs_file = libs / f"{item['package']}.needs"
        if needs_file.is_file():
            used |= set(needs_file.read_text(encoding="utf-8").split()) - exported.get(item["package"], set())
    for item in items:
        if "lib" in item and item["package"] in exported and not exported[item["package"]] & used:
            print(f"component_as_lib: lib {item['lib']}: no package uses it, not packaged")
            base_libs.add(item["package"].replace("_", "-"))
    build_core_files(source_dir, binary_dir, cc, files, core_elf(binary_dir), arch, out_dir)
    users = [item for item in items if "lib" not in item or item["package"].replace("_", "-") not in base_libs]
    if items:
        built = build_lib_packages(source_dir, binary_dir, cc, nm, users, provided, items[0]["abi"])
        for item in built:
            so = libs / f"{item['package']}.so"
            if so.is_file():
                exported[item["package"]] = set(global_symbols(nm, so, absolute=False))
        items = [*built, *items]
    library_packages = {item["package"] for item in items if "lib" in item}
    by_package = {item["package"]: item for item in items}
    items = [item for item in items if item["package"].replace("_", "-") not in base_libs]
    for item in items:
        item["depends"] = [dep for dep in item.get("depends", []) if dep not in base_libs]
        wanted = set((libs / f"{item['package']}.needs").read_text(encoding="utf-8").split())
        optional = set(item.get("optional", []))
        item["depends"] += sorted(
            other.replace("_", "-")
            for other, symbols in exported.items()
            if other != item["package"] and other in library_packages and other not in optional
            and other.replace("_", "-") not in base_libs and other.replace("_", "-") not in item["depends"]
            and wanted & symbols
        )
        check_depends(item)
    verified = {}
    for item in items:
        so = libs / f"{item['package']}.so"
        needs = (libs / f"{item['package']}.needs").read_text(encoding="utf-8").split()
        soft_needs = optional_symbols(item, needs, exported, by_package)
        if "lib" in item and (libs / "lib_dangling.json").is_file():
            soft_needs |= set(needs) & set(json.loads((libs / "lib_dangling.json").read_text(encoding="utf-8")))
        needs = [name for name in needs if name not in soft_needs]
        verified[item["package"]] = {
            "version": item["version"],
            "depends": item["depends"],
            "needs": needs,
            "soft_needs": len(soft_needs),
            "ids": len(item["ids"]),
        }
        (out_dir / so.name).write_bytes(so.read_bytes())
        stripped = libs / f"{item['package']}.stripped.so"
        result = subprocess.run([strip, "--strip-all", "-o", str(stripped), str(so)], capture_output=True, text=True)
        if result.returncode != 0:
            raise SystemExit(f"component_as_lib: strip {so.name} failed:\n{result.stderr[-2000:]}")
        _flash, _psram, internal = layout(stripped)
        weaken_symbols(stripped, soft_needs)
        image = libs / f"{item['package']}.image.so"
        compact_image(stripped, image)
        ipk = write_ipk(item, image, needs, arch, out_dir, internal)
        flash, psram, iram = layout(image)
        iram = internal
        print(f"component_as_lib: package {item['package']} {item['version']} ({len(needs)} core symbols, "
              f"{len(item['ids'])} core ids, flash {flash}, PSRAM {psram}, IRAM {iram}) -> {ipk}")
    elf = core_elf(binary_dir)
    if verified and elf.is_file():
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import package_verify

        result = package_verify.check(libs, global_symbols(nm, elf), verified, exported)
        package_verify.write(libs, result)
        for line in package_verify.lines(result):
            print(f"component_as_lib: verify: {line}")
        print(f"component_as_lib: verify: {'PASS' if result['ok'] else 'FAIL'}, {len(verified)} packages, "
              f"{len(result['findings'])} findings -> {libs / package_verify.RESULT}")


if __name__ == "__main__":
    main()
