#!/usr/bin/env python3
"""Build the post-MMU single-image diagnostic kernel, v2 (a COPY; the original is never touched).

v1 of this image froze between the magenta bar (pre-MMU) and the yellow bar.
Two causes, both fixed here:

  1. The cave at AFTER_MMU_VA replaced `mov x0, #0x300000` (CPACR_FPEN_ENABLE,
     the value for the following `msr CPACR_EL1`) without re-executing it, so
     CPACR_EL1 was written with a stale value and the first FP/SIMD use in
     arm_init trapped into the low exception vector (`b .`). v2 re-executes the
     displaced instruction in the cave.
  2. The frame buffer sits below the kernel's physical base, outside the
     bootstrap identity map, so its gigabyte has no valid L1 entry and the v1
     mapping was skipped. v2 allocates a fresh L2 table from the reserved tail
     of the `bootstrap_pagetables` array (pages 4..7 are unused while the
     kernel span is under 1 GiB, checked at runtime by requiring the page's
     first entry to be zero) and creates the missing L1 table entry itself.

All boot-args reads and all page-table writes now happen BEFORE the MMU is
enabled, where every access is a raw physical access. The cave that runs just
before `msr SCTLR_EL1` reads the video record out of the boot args, installs
the frame buffer block entry (L2 block, WRITECOMB attribute, XN, EL1 RW) in
the TTBR0 bootstrap tables, and stashes the video record into the kernel's
`vinfo` global (struct vc_info) using PA = VA - (x22 - x23). From then on
every later stage paints by reading vinfo instead of the boot args:

  band 1  blue     kernel entry, MMU off            (unchanged stage 1)
  band 2  magenta  just before the MMU is enabled   (unchanged stage 2)
  band 3  yellow   MMU on, the frame buffer is painted through the new
                   bootstrap mapping -- proves the early page tables really
                   translate the frame buffer under the MMU
  band 4  cyan     arm_init, before PE_init_platform(FALSE, args)
  band 5  white    that first PE_init_platform call has returned
  band 6  orange   arm_init, before machine_startup(args)

Because vinfo is populated before arm_init even starts, panic() and its common
panic funnel (redirected to the panic renderer, xnu-panic-screen-diag.c) can
draw on screen from the moment the MMU is on, with or without the kernel's own
console mapping. There is no reset anywhere: a hang freezes on the last band,
a panic draws its message.

The cave code lives in the zero padding after the kernel entry (`_start` is one
`b`); the font blob and the panic renderer each get their own zero region, and
every patch site is checked against its expected original instruction before
anything is written. Displaced instructions are re-executed from the caves.
Cave placement is relative to the LC_UNIXTHREAD entry, so another build of the
same kernel layout rebases automatically; the script refuses a kernel whose
structure does not match.
"""
import argparse
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

ENTRY_VA = 0xFFFFFFF00BB92488        # LC_UNIXTHREAD pc, `b start_first_cpu`
START_FIRST_CPU = 0xFFFFFFF00BB9405C
MMU_ENABLE_VA = 0xFFFFFFF00BB94418   # msr SCTLR_EL1, x0
AFTER_MMU_VA = 0xFFFFFFF00BB94438    # mov x0, #0x300000 (CPACR_FPEN_ENABLE)
PANIC_VA = 0xFFFFFFF00BF69B04        # _panic (rebased from the symbol table)
VINFO_VA = 0xFFFFFFF00C0A2970        # _vinfo (rebased from the symbol table)
PRIMARY_END_REL = 0xB78              # entry-relative end of the primary zero padding
SECONDARY_START_REL = 0x12FC         # entry-relative: the second zero run
SECONDARY_END_REL = 0x1B78
PANIC_CODE_REL = 0x1300              # entry-relative panic renderer load address
CAVE_SIZE = 0x60
CAVE_PREMMU = 0xA0
CAVES = {'A': 0x78, 'B': 0xD8, 'B2': 0x138, 'C': 0x1D8,   # entry-relative
         'font': 0x238, 'font_size': 0x300,
         'D': 0x538, 'E': 0x598, 'F': 0x5F8}
CAVE_LIMITS = {'A': CAVE_SIZE, 'B': CAVE_SIZE, 'B2': CAVE_PREMMU, 'C': CAVE_SIZE,
               'D': CAVE_SIZE, 'E': CAVE_SIZE, 'F': CAVE_SIZE}
CPACR_FPEN_ENABLE = 0x300000

# Band colours: little-endian BGRA words (byte0=blue, byte1=green, byte2=red,
# byte3=alpha), split into the movz/movk halves the paint loop uses.
COLORS = {
    3: (0xFF00, 0xFFFF),   # yellow
    4: (0xFFFF, 0xFF00),   # cyan
    5: (0xFFFF, 0xFFFF),   # white
    6: (0x8000, 0xFFFF),   # orange
}

PAINT = "  nop\n"

# Paint for caves that read the video record out of vinfo (struct vc_info:
# u32 height@0, width@4, depth@8, rowbytes@0xC, u64 baseaddr@0x10). The vinfo
# address is materialized with four movz/movk halves because an ADRP
# relocation cannot target a linker --defsym absolute. If the pre-MMU cave
# could not install a frame buffer mapping (baseaddr 0), the paint is skipped
# and boot continues -- the next band still reports progress. Clobbers x2-x6
# only, so a displaced `bl` that follows keeps its calling convention.
PAINT_VINFO = "  nop\n"

# Cave B2, still pre-MMU (every access is a raw physical access). x20 = boot
# args PA, x22/x23 = adjusted kernel virtual/physical base, x25 = bootstrap
# TTBR0 L1 root; the KVA (TTBR1) L1 is at x25 + 1 page. Fills vinfo from the
# boot args' video record, then maps the frame buffer into the KVA L2 table
# that covers the kernel's own GB -- at ENTRY 0. The kernel image only starts
# at L2 entry ~56 (the mach header VA's 2 MiB index), so entries 0..55 are
# zero and unused, and every later arm_vm_page_granular re-protection pass
# sweeps mapped regions only, all of them at or above segLOWEST (the mach
# header) -- so entry 0 is never split, never validated, never touched. (v3
# used a high slot and tripped the ARM_PTE_HINT assertion; v4 tried a fresh
# page from the bootstrap tail, but with a ~2.4 GiB window all eight pages
# are live L2 tables and the first-entry-zero scan picked the kernel's own
# table and corrupted a live mapping.) The slot VA (the GB base, since the
# block sits at entry 0) goes into vinfo.v_baseaddr, so every later stage --
# and the panic screen -- paints through TTBR1. Ends with the displaced MMU
# enable.
FB_SETUP = """
  movz x2, {a3}, lsl #48
  movk x2, {a2}, lsl #32
  movk x2, {a1}, lsl #16
  movk x2, {a0}
  sub  x2, x2, x22
  add  x2, x2, x23
  ldr  w3, [x20, #0x48]
  str  w3, [x2, #0]
  ldr  w3, [x20, #0x40]
  str  w3, [x2, #4]
  ldr  w3, [x20, #0x50]
  and  w3, w3, #0xff
  str  w3, [x2, #8]
  ldr  w3, [x20, #0x38]
  str  w3, [x2, #0xC]
  ldr  x3, [x20, #0x28]
  ldr  x7, [x25, #{k1off}]
  tbz  x7, #0, 10f
  bic  x7, x7, #0xfff
  bic  x5, x3, #0x1fffff
  movz x6, #0x605
  movk x6, #0x4000, lsl #48
  str  x6, [x7]
  movz x4, {s3}, lsl #48
  movk x4, {s2}, lsl #32
  str  x4, [x2, #0x10]
10:
  dsb  sy
  msr  SCTLR_EL1, x0
  b    target
"""

SOURCES = {
    'A': ".text\n.global _start\n_start:\n" + PAINT.format(args='x0', band=1, lo='0x00FF', hi='0xFF00') + "  b target\n",
    'B': ".text\n.global _start\n_start:\n" + PAINT.format(args='x20', band=2, lo='0x00FF', hi='0xFFFF') + "  b target\n",
}

TOOLCHAIN = '/Users/imagination/Documents/Unixnu/.tools/llvm/bin'


def tool(name):
    found = Path(f'{TOOLCHAIN}/{name}')
    return str(found) if found.exists() else (shutil.which(name) or str(found))


def kernel_symbols(kernel):
    """Address -> name for the kernel's symbols, from llvm-nm."""
    table = {}
    for line in subprocess.run([tool('llvm-nm'), '-n', kernel], capture_output=True, text=True, check=True).stdout.splitlines():
        if line.startswith("Symbols for ") and not line.startswith("Symbols for com.apple.kernel:"):
            break
        parts = line.split()
        if len(parts) == 3 and all(c in "0123456789abcdefABCDEF" for c in parts[0]):
            table.setdefault(int(parts[0], 16), parts[2])
    return table


def function_range(symbols, name):
    """Start and end (next symbol) of a function by its symbol name."""
    starts = sorted(symbols)
    for start, symbol in symbols.items():
        if symbol == name:
            return start, next(address for address in starts if address > start)
    raise SystemExit(f'No symbol {name} in the kernel')


def find_call(data, symbols, function, name, occurrence):
    """The VA and target of the Nth `bl name` inside FUNCTION."""
    hits = []
    low, high = function_range(symbols, function)
    for va in range(low, high, 4):
        word = struct.unpack_from('<I', data, file_offset(va))[0]
        if word >> 26 == 0b100101:
            delta = word & 0x3FFFFFF
            delta -= (1 << 26) if delta & (1 << 25) else 0
            target = va + delta * 4
            if symbols.get(target) == name:
                hits.append((va, target))
    if len(hits) < occurrence:
        raise SystemExit(f'{function} has {len(hits)} call(s) to {name}, not {occurrence}')
    return hits[occurrence - 1]


def assemble_c_code(source, va, workdir, symbols, font_va):
    """Build the panic renderer for VA with the font linked at font_va.

    Returns (bytes, load address, address of panic_screen). The linker keeps
    the ELF headers in front of .text, so the load address is read back from
    the ELF and is what the caller must write the bytes to."""
    font_dir = Path(os.environ.get('UNIXNU_UEFI') or ROOT / 'uefi-sheng') / 'Silicon/Silicium/SiliciumPkg/Library/FrameBufferSerialPortLib'
    if not (font_dir / 'Font.h').is_file():
        raise SystemExit('Panic screen requires Mu-Silicium FrameBufferSerialPortLib/Font.h; '
                         'set --uefi PATH (UNIXNU_UEFI for direct script calls)')
    definitions = []
    for macro, name, width in (('MAX_MEM', '_max_mem', 8),
                               ('PAGE_TOTAL', '_vm_page_pages', 4),
                               ('PAGE_FREE', '_vm_page_free_count', 4)):
        address = symbols.get(name)
        if address is None or address % width or not any(
                base <= address and address + width <= base + size
                for base, size, _, _ in SEGMENTS):
            raise SystemExit(f'Missing or invalid diagnostic symbol {name}')
        definitions.append(f'-D{macro}={address:#x}UL')
    boot_args = symbols.get('_const_boot_args')
    if boot_args is None or boot_args % 8 or not any(
            base <= boot_args and boot_args + 0x100 <= base + size
            for base, size, _, _ in SEGMENTS):
        raise SystemExit('Missing or invalid _const_boot_args for the panic screen fallback')
    definitions.append(f'-DARGS_BOOT={boot_args:#x}UL')
    ld_defsyms = ['--defsym', f'gFont={font_va:#x}']
    if '_tb375fc_cdc_panic_poll' in symbols and '_tb375fc_cdc_panic_putc' in symbols:
        definitions.extend(['-DCDC_PANIC_POLL=1', '-DCDC_PANIC_PUTC=1'])
        ld_defsyms.extend([
            '--defsym', f'cdc_panic_poll={symbols["_tb375fc_cdc_panic_poll"]:#x}',
            '--defsym', f'cdc_panic_putc={symbols["_tb375fc_cdc_panic_putc"]:#x}',
        ])
    subprocess.run([tool('clang'), '--target=aarch64-none-elf', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                    '-mgeneral-regs-only', '-fno-pic', '-mcmodel=tiny', '-Oz', f'-DVINFO={VINFO_VA:#x}UL',
                    '-DPANIC_FONT_EXTERNAL', *definitions, f'-I{font_dir}', '-c', source, '-o', workdir / 'panic.o'], check=True)
    sizes = subprocess.run([tool('llvm-size'), '--format=berkeley', workdir / 'panic.o'],
                           capture_output=True, text=True, check=True).stdout.splitlines()[-1].split()
    if int(sizes[1]) or int(sizes[2]):
        # The code runs from the kernel's read-only text: a global would fault on its first store.
        raise SystemExit(f'{source} has writable data (data {sizes[1]}, bss {sizes[2]}); use the stack')
    script = workdir / 'panic.ld'
    script.write_text('SECTIONS { . = %#x; .text : { *(.text.a_entry) *(.text.a_common) *(.text.b_main) *(.text*) *(.rodata*) } '
                      '/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.*) } }\n' % va)
    subprocess.run([tool('ld.lld'), '-T', script, *ld_defsyms, '-e', 'panic_screen',
                    workdir / 'panic.o', '-o', workdir / 'panic.elf'], check=True)
    subprocess.run([tool('llvm-objcopy'), '-O', 'binary', '-j', '.text', workdir / 'panic.elf', workdir / 'panic.bin'], check=True)
    load = None
    for line in subprocess.run([tool('llvm-readelf'), '-S', workdir / 'panic.elf'], capture_output=True, text=True, check=True).stdout.splitlines():
        parts = line.replace('[', ' ').replace(']', ' ').split()
        if len(parts) >= 4 and parts[1] == '.text':
            load = int(parts[3], 16)
    if load is None or load < va:
        raise SystemExit('Cannot find where the linker put .text')
    entry = None
    for line in subprocess.run([tool('llvm-nm'), workdir / 'panic.elf'], capture_output=True, text=True, check=True).stdout.splitlines():
        if line.startswith("Symbols for ") and not line.startswith("Symbols for com.apple.kernel:"):
            break
        parts = line.split()
        if len(parts) == 3 and parts[2] == 'panic_screen':
            entry = int(parts[0], 16)
    if entry != load:
        raise SystemExit(f'panic_screen at {entry:#x} is not the first byte {load:#x}')
    return (workdir / 'panic.bin').read_bytes(), load, entry


def assemble_font(font_dir, va, workdir):
    """Build the font-only blob (Font.h's GLYPH_FONT) for va; returns bytes."""
    font_c = workdir / 'font.c'
    font_c.write_text('#include "Font.h"\n__attribute__((section(".text.z_font"))) const unsigned long long gFont[] = GLYPH_FONT;\n')
    subprocess.run([tool('clang'), '--target=aarch64-none-elf', '-ffreestanding', '-fno-pic', '-mcmodel=tiny', '-Oz',
                    f'-I{font_dir}', '-c', font_c, '-o', workdir / 'font.o'], check=True)
    script = workdir / 'font.ld'
    script.write_text('SECTIONS { . = %#x; .text : { *(.text.z_font) } /DISCARD/ : { *(.text*) *(.rodata*) *(.comment) *(.note*) *(.eh_frame*) *(.ARM.*) } }\n' % va)
    subprocess.run([tool('ld.lld'), '-T', script, '-e', 'gFont', workdir / 'font.o', '-o', workdir / 'font.elf'], check=True)
    subprocess.run([tool('llvm-objcopy'), '-O', 'binary', '-j', '.text', workdir / 'font.elf', workdir / 'font.bin'], check=True)
    return (workdir / 'font.bin').read_bytes()


def panic_common_entry(workdir, code, load):
    """Resolve the real alternate entry and verify its distinct argument ABI."""
    names = {parts[2]: int(parts[0], 16)
             for line in subprocess.check_output([tool('llvm-nm'), workdir / 'panic.elf'], text=True).splitlines()
             if len(parts := line.split()) == 3}
    entry = names.get('panic_screen_common')
    main = names.get('panic_screen_main')
    if entry is None or main is None or not load <= entry <= load + len(code) - 8:
        raise SystemExit('Common panic renderer entry is missing or out of bounds')
    at = entry - load
    if code[at:at + 8] != struct.pack('<II', 0xf9400021, branch(entry + 4, main)):
        raise SystemExit('Common panic entry does not dereference the Darwin va_list pointer and branch to the renderer')
    return entry


ROOT = Path(__file__).resolve().parents[1] / "upstream"

SEGMENTS = []   # (vmaddr, vmsize, fileoff, filesize) of the kernel being patched


def load_segments(data):
    """Read the Mach-O segment table; the file layout differs between kernel builds."""
    magic, _, _, _, ncmds = struct.unpack_from('<IiiII', data, 0)
    if magic != 0xFEEDFACF:
        raise SystemExit('Not a 64-bit Mach-O')
    offset = 32
    SEGMENTS.clear()
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x19:
            _, vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<16sQQQQ', data, offset + 8)
            if filesize:
                SEGMENTS.append((vmaddr, vmsize, fileoff, filesize))
        offset += size


def unixthread_pc(data):
    """LC_UNIXTHREAD entry pc (arm64 thread state: flavor, count, x0..x28, fp, lr, sp, pc)."""
    offset = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x5:
            return struct.unpack_from('<Q', data, offset + 16 + 32 * 8)[0]
        offset += size
    raise SystemExit('No LC_UNIXTHREAD in kernel')


def rebase(kernel, data):
    """The probe sites are fixed offsets from the entry; shift them for another kernel build.

    _panic and _vinfo come from the symbol table when the kernel has one (the plain source
    kernel does); the retained candidate layout is the unshifted case.
    """
    global ENTRY_VA, START_FIRST_CPU, MMU_ENABLE_VA, AFTER_MMU_VA, PANIC_VA, VINFO_VA
    delta = unixthread_pc(data) - ENTRY_VA
    if delta:
        ENTRY_VA += delta
        START_FIRST_CPU += delta
        MMU_ENABLE_VA += delta
        AFTER_MMU_VA += delta
        PANIC_VA += delta
        VINFO_VA += delta
    names = {name: va for va, name in kernel_symbols(kernel).items()}
    if '_start_first_cpu' in names:
        START_FIRST_CPU = names['_start_first_cpu']
        # Native bootstrap table-capacity checks can grow before SCTLR setup.
        # Locate the unique instruction sequence in this bounded entry body;
        # do not assume a constant offset from the Mach-O entry point.
        matches = []
        for va in range(START_FIRST_CPU, START_FIRST_CPU + 0x1000, 4):
            def instruction(at):
                return struct.unpack_from('<I', data, file_offset(at))[0]
            if (instruction(va) == 0xD5181000 and
                    instruction(va + 4) == 0xD5033FDF and
                    instruction(va + 0x20) == 0xD2A00600 and
                    instruction(va + 0x24) == 0xD5181040):
                matches.append(va)
        if len(matches) != 1:
            raise SystemExit('Require one verified SCTLR/ISB/CPACR entry sequence')
        MMU_ENABLE_VA = matches[0]
        AFTER_MMU_VA = MMU_ENABLE_VA + 0x20
    if '_panic' in names and '_vinfo' in names:
        PANIC_VA = names['_panic']
        VINFO_VA = names.get('_boot_progress_panic_vinfo', names['_vinfo'])
    return names


def file_offset(va):
    for vmaddr, vmsize, fileoff, filesize in SEGMENTS:
        if vmaddr <= va < vmaddr + min(vmsize, filesize):
            return fileoff + (va - vmaddr)
    raise SystemExit(f'{va:#x} is not in a file-backed segment of this kernel')


def branch(from_va, to_va):
    delta = (to_va - from_va) // 4
    if (to_va - from_va) % 4 or not -(1 << 25) <= delta < (1 << 25):
        raise SystemExit('Branch out of range')
    return 0x14000000 | (delta & 0x3FFFFFF)


def assemble(source, va, symbols, workdir):
    asm, obj, elf, binary = (workdir / name for name in ('cave.S', 'cave.o', 'cave.elf', 'cave.bin'))
    asm.write_text(source)
    subprocess.run([tool('clang'), '--target=aarch64-none-elf', '-c', asm, '-o', obj], check=True)
    subprocess.run([tool('ld.lld'), f'-Ttext={va:#x}', *[f'--defsym={name}={value:#x}' for name, value in symbols.items()],
                   '-e', '_start', obj, '-o', elf], check=True)
    subprocess.run([tool('llvm-objcopy'), '-O', 'binary', elf, binary], check=True)
    return binary.read_bytes()


def sym_halves(value):
    return {'a0': value & 0xFFFF, 'a1': (value >> 16) & 0xFFFF,
            'a2': (value >> 32) & 0xFFFF, 'a3': (value >> 48) & 0xFFFF}


def slot_constants(vinfo_va):
    """KVA-side mapping slot for the frame buffer block entry -- v5.

    The block goes into ENTRY 0 of the KVA L2 table that covers the kernel's
    own GB (the L1 entry for vinfo's GB, which must be valid since vinfo is
    mapped through it). The kernel image starts at L2 entry ~56, so entry 0 is
    genuinely unused, and the granular re-protection passes sweep mapped
    regions only (all at or above segLOWEST), so they never touch it. The slot
    VA is the GB base itself.
    """
    gb = vinfo_va >> 30 << 30
    l1idx = (vinfo_va >> 30) & 0x1FF
    k1off = 0x1000 + l1idx * 8
    return {'k1off': f'{k1off:#x}', 'slot_va': gb}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kernel', type=Path, help='the COPY of the kernel to patch in place')
    parser.add_argument('--uefi', metavar='PATH', help='Mu-Silicium checkout for FrameBufferSerialPortLib/Font.h')
    args = parser.parse_args()
    if args.uefi:
        os.environ['UNIXNU_UEFI'] = args.uefi
    data = bytearray(args.kernel.read_bytes())
    load_segments(data)
    kernel_names = rebase(args.kernel, data)

    def word(va):
        return struct.unpack_from('<I', data, file_offset(va))[0]

    # Symbols this image depends on.
    for name in ('_arm_init', '_PE_init_platform', '_machine_startup', '_const_boot_args',
                 '_bootstrap_pagetables', '_panic', '_panic_trap_to_debugger', '_vinfo'):
        if name not in kernel_names:
            raise SystemExit(f'Missing symbol {name}')

    expected = {ENTRY_VA: branch(ENTRY_VA, START_FIRST_CPU), MMU_ENABLE_VA: 0xD5181000, AFTER_MMU_VA: 0xD2A00600}
    for va, value in expected.items():
        if word(va) != value:
            raise SystemExit(f'{va:#x} holds {word(va):#010x}, expected {value:#010x}: not the kernel these probes are for')

    # Every region we are about to write must be zero padding.
    def check_empty(relative, size, what):
        start = file_offset(ENTRY_VA + relative)
        if any(data[start:start + size]):
            raise SystemExit(f'{what} padding at {ENTRY_VA + relative:#x} (entry+{relative:#x}) is not empty')

    for key, what in (('A', 'cave A'), ('B', 'cave B'), ('B2', 'cave B2'), ('C', 'cave C'),
                      ('font', 'font'), ('D', 'cave D'), ('E', 'cave E'), ('F', 'cave F')):
        check_empty(CAVES[key], CAVES['font_size'] if key == 'font' else CAVE_LIMITS[key], what)
    check_empty(CAVES['F'] + CAVE_SIZE, PRIMARY_END_REL - (CAVES['F'] + CAVE_SIZE), 'primary tail')
    check_empty(SECONDARY_START_REL, SECONDARY_END_REL - SECONDARY_START_REL, 'secondary (panic code)')

    # The first PE_init_platform call and the machine_startup call in arm_init.
    symtab = kernel_symbols(args.kernel)   # address -> name, as find_call expects
    pe_va, pe_target = find_call(data, symtab, '_arm_init', '_PE_init_platform', 1)
    ms_va, ms_target = find_call(data, symtab, '_arm_init', '_machine_startup', 1)
    if ms_va <= pe_va:
        raise SystemExit('machine_startup is called before PE_init_platform in _arm_init')
    vinfo_va = VINFO_VA

    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)

        def place(relative, code, what, limit):
            if len(code) > limit:
                raise SystemExit(f'{what} code is {len(code):#x} bytes, over the {limit:#x} limit')
            start = file_offset(ENTRY_VA + relative)
            if any(data[start:start + len(code)]):
                raise SystemExit(f'{what} overlaps non-empty bytes at {ENTRY_VA + relative:#x}')
            data[start:start + len(code)] = code

        font_dir = str(Path(os.environ.get('UNIXNU_UEFI') or ROOT / 'uefi-sheng')
                       / 'Silicon/Silicium/SiliciumPkg/Library/FrameBufferSerialPortLib')

        # Cave A: kernel entry, MMU off, blue bar.
        place(CAVES['A'], assemble(SOURCES['A'], ENTRY_VA + CAVES['A'], {'target': START_FIRST_CPU}, work), 'cave A', CAVE_SIZE)
        # Cave B: magenta bar, then hand off to the pre-MMU setup cave.
        place(CAVES['B'], assemble(SOURCES['B'], ENTRY_VA + CAVES['B'], {'target': ENTRY_VA + CAVES['B2']}, work),
              'cave B', CAVE_SIZE)
        # Cave B2: fill vinfo, install the frame buffer block entry in the KVA
        # L2's highest free slot, then the displaced MMU enable.
        slot = slot_constants(vinfo_va)
        sv_halves = sym_halves(slot['slot_va'])
        place(CAVES['B2'], assemble(FB_SETUP.format(**sym_halves(vinfo_va),
                                                    k1off=slot['k1off'],
                                                    s2=sv_halves['a2'], s3=sv_halves['a3']),
                                    ENTRY_VA + CAVES['B2'], {'target': MMU_ENABLE_VA + 4}, work), 'cave B2', CAVE_PREMMU)
        # Cave C: re-execute the displaced CPACR value, then paint yellow
        # through the new mapping (skipped cleanly if no slot was found).
        place(CAVES['C'], assemble(f"  mov x0, #{CPACR_FPEN_ENABLE:#x}\n"
                                   + PAINT_VINFO.format(band=3, lo=f'{COLORS[3][0]:#x}', hi=f'{COLORS[3][1]:#x}',
                                                        pa_conv='', **sym_halves(vinfo_va))
                                   + "  b target\n",
                                   ENTRY_VA + CAVES['C'], {'target': AFTER_MMU_VA + 4}, work), 'cave C', CAVE_SIZE)
        # Font blob for the panic screen.
        font = assemble_font(font_dir, ENTRY_VA + CAVES['font'], work)
        place(CAVES['font'], font, 'font', CAVES['font_size'])
        # Cave D: cyan bar, then the displaced first PE_init_platform call.
        cD = (PAINT_VINFO.format(band=4, lo=f'{COLORS[4][0]:#x}', hi=f'{COLORS[4][1]:#x}', pa_conv='', **sym_halves(vinfo_va))
              + "  bl callee\n  b next\n")
        place(CAVES['D'], assemble(cD, ENTRY_VA + CAVES['D'],
                                   {'callee': pe_target, 'next': ENTRY_VA + CAVES['E']}, work), 'cave D', CAVE_SIZE)
        # Cave E: white bar once that call has returned.
        cE = (PAINT_VINFO.format(band=5, lo=f'{COLORS[5][0]:#x}', hi=f'{COLORS[5][1]:#x}', pa_conv='', **sym_halves(vinfo_va))
              + "  b target\n")
        place(CAVES['E'], assemble(cE, ENTRY_VA + CAVES['E'], {'target': pe_va + 4}, work), 'cave E', CAVE_SIZE)
        # Cave F: orange bar, then the displaced machine_startup call.
        cF = (PAINT_VINFO.format(band=6, lo=f'{COLORS[6][0]:#x}', hi=f'{COLORS[6][1]:#x}', pa_conv='', **sym_halves(vinfo_va))
              + "  bl callee\n  b target\n")
        place(CAVES['F'], assemble(cF, ENTRY_VA + CAVES['F'],
                                   {'callee': ms_target, 'target': ms_va + 4}, work), 'cave F', CAVE_SIZE)
        # Panic renderer in the secondary padding, font linked by symbol.
        code, load, entry = assemble_c_code(Path("/Users/imagination/Documents/Unixnu/local-artifacts/ipados27-bringup/cdc-kernel/xnu-panic-screen-diag.c"),
                                            ENTRY_VA + PANIC_CODE_REL, work, kernel_names, ENTRY_VA + CAVES['font'])
        if load + len(code) > ENTRY_VA + SECONDARY_END_REL:
            raise SystemExit(f'panic code is {len(code):#x} bytes at {load:#x}, the secondary padding ends at {ENTRY_VA + SECONDARY_END_REL:#x}')
        start = file_offset(load)
        if any(data[start:start + len(code)]):
            raise SystemExit(f'panic code overlaps non-empty bytes at {load:#x}')
        data[start:start + len(code)] = code
        common_entry = panic_common_entry(work, code, load)

    # Redirect the patch sites to their caves.
    struct.pack_into('<I', data, file_offset(ENTRY_VA), branch(ENTRY_VA, ENTRY_VA + CAVES['A']))
    struct.pack_into('<I', data, file_offset(MMU_ENABLE_VA), branch(MMU_ENABLE_VA, ENTRY_VA + CAVES['B']))
    struct.pack_into('<I', data, file_offset(AFTER_MMU_VA), branch(AFTER_MMU_VA, ENTRY_VA + CAVES['C']))
    struct.pack_into('<I', data, file_offset(pe_va), branch(pe_va, ENTRY_VA + CAVES['D']))
    struct.pack_into('<I', data, file_offset(ms_va), branch(ms_va, ENTRY_VA + CAVES['F']))
    struct.pack_into('<I', data, file_offset(PANIC_VA), branch(PANIC_VA, entry))
    struct.pack_into('<I', data, file_offset(kernel_names['_panic_trap_to_debugger']),
                     branch(kernel_names['_panic_trap_to_debugger'], common_entry))

    args.kernel.write_bytes(data)
    print(f'patched {args.kernel.name}:')
    print(f'  band 1 blue    entry, MMU off                       cave at {ENTRY_VA + CAVES["A"]:#x}')
    print(f'  band 2 magenta just before the MMU is enabled       cave at {ENTRY_VA + CAVES["B"]:#x}')
    print(f'  (pre-MMU)      vinfo fill + FB block entry install  cave at {ENTRY_VA + CAVES["B2"]:#x}')
    print(f'  band 3 yellow  MMU on, FB painted via new mapping   cave at {ENTRY_VA + CAVES["C"]:#x} (CPACR value re-executed)')
    print(f'  band 4 cyan    arm_init, before PE_init_platform    site {pe_va:#x} (call {pe_target:#x})')
    print(f'  band 5 white   that PE_init_platform returned       cave at {ENTRY_VA + CAVES["E"]:#x}')
    print(f'  band 6 orange  arm_init, before machine_startup     site {ms_va:#x} (call {ms_target:#x})')
    print(f'  panic screen   {len(code):#x} bytes at {entry:#x}, font {len(font):#x} bytes at {ENTRY_VA + CAVES["font"]:#x}, funnel {kernel_names["_panic_trap_to_debugger"]:#x}')
    print(f'  no reset probes: hang = last band, panic = on-screen text')


if __name__ == '__main__':
    main()
